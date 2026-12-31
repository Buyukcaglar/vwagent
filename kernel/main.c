/*
 * vwagent.skprx: kernel half of the vwagent remote test agent.
 *
 * Boot-safe by design: module_start only initialises two mutexes. Nothing is hooked until the SceShell
 * plugin asks for button or touch injection; the screen capture only reads memory when asked.
 * With the A/B loader (loader/), this module is loaded by the loader from a slot directory.
 *
 * Syscalls (library vwagent_user, see common/vwagent.h):
 *   vwaKFbInfo / vwaKFbRead / vwaKFbReadEx - read the framebuffer that is on screen, whichever process owns it
 *   vwaKSetButtons           - OR buttons into every SceCtrl read for a while (hooks SceCtrl's
 *                              user-facing read functions on first use)
 *   vwaKTouch / vwaKTouchSweep - synthetic touch through the touch driver's Remote Play callback
 *   vwaKInfo                 - identity, firmware, touch state
 */
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/kernel/suspend.h>
#include <psp2kern/kernel/processmgr.h>
#include <psp2kern/appmgr.h>
SceUID ksceKernelSysrootGetShellPid(void);   /* SceSysrootForDriver (sysroot.h would redefine ENTER_SYSCALL) */
#include <psp2kern/display.h>
#include <psp2kern/ctrl.h>
#include <taihen.h>
#include <stddef.h>
#include "../common/vwagent.h"
#include "../common/gesture.h"
#include "../common/touchrec.h"

#define ENTER_SYSCALL(state) do { \
    asm volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(state)); \
    asm volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state << 16) : "memory"); \
  } while (0)
#define EXIT_SYSCALL(state) do { asm volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state) : "memory"); } while (0)

#define KERNEL_PID_ 0x10005
static SceKernelFastMutex fb_mtx, ctrl_mtx;
static unsigned char bounce[64 * 1024], bounce2[64 * 1024];   /* base rows, SceShell's rows (TOP) */
/* last capture errors: [0] direct copy probe, [1] map, [2] row copy, [3] copy to caller */
static int last_err[4];

static uint32_t clock_low(void) { return ksceKernelGetSystemTimeLow(); }

/* firmware, looked up on first use (not in module_start) */
static unsigned int fw_version, fw_known;
static unsigned int fw_get(void) {
  if (!fw_known) {
    SceKernelFwInfo fi;
    __builtin_memset(&fi, 0, sizeof(fi));
    fi.size = sizeof(fi);
    if (ksceKernelGetSystemSwVersion(&fi) >= 0) fw_version = fi.version;
    fw_known = 1;
  }
  return fw_version;
}

/* SceTouch's module NID, looked up on first use; touch injection is validated for one build only */
static unsigned int scetouch_nid, scetouch_known;
static unsigned int scetouch_nid_get(void) {
  if (!scetouch_known) {
    tai_module_info_t mi;
    __builtin_memset(&mi, 0, sizeof(mi));
    mi.size = sizeof(mi);
    if (taiGetModuleInfoForKernel(KERNEL_PID, "SceTouch", &mi) >= 0) scetouch_nid = mi.module_nid;
    scetouch_known = 1;
  }
  return scetouch_nid;
}

/* ---------------- framebuffer ---------------- */
/* Returns the index (0 app layer, 1 SceShell's) of the framebuffer found, or -1. */
static int get_fb_layer(SceDisplayFrameBufInfo *fi, int *head_out, unsigned int layer) {
  int head = ksceDisplayGetPrimaryHead();
  int first = layer == VWA_FB_LAYER_SHELL ? 1 : 0, last = layer == VWA_FB_LAYER_APP ? 0 : 1;
  for (int index = first; index <= last; index++) {
    __builtin_memset(fi, 0, sizeof(*fi));
    fi->size = sizeof(*fi);
    if (ksceDisplayGetProcFrameBufInternal(-1, head, index, fi) >= 0 && fi->framebuf.base) {
      *head_out = head;
      return index;
    }
  }
  return -1;
}

static int get_fb(SceDisplayFrameBufInfo *fi, int *head_out) { return get_fb_layer(fi, head_out, VWA_FB_LAYER_AUTO) < 0 ? -1 : 0; }

static void fill_info(VwaFbInfo *o, const SceDisplayFrameBufInfo *fi, int head) {
  __builtin_memset(o, 0, sizeof(*o));
  o->size = sizeof(*o);
  o->pid = fi->pid;
  o->width = fi->framebuf.width;
  o->height = fi->framebuf.height;
  o->pitch = fi->framebuf.pitch;
  o->pixelformat = fi->framebuf.pixelformat;
  o->vblankcount = fi->vblankcount;
  o->head = head;
  o->base = (unsigned int)fi->framebuf.base;
}

int vwaKApiVersion(void) { return VWA_KERNEL_API; }

int vwaKFbDiag(VwaFbDiag *ud) {
  unsigned int state;
  ENTER_SYSCALL(state);
  VwaFbDiag d;
  int ret = ksceKernelCopyFromUser(&d, ud, sizeof(d));
  if (ret >= 0 && (d.size != sizeof(d) || d.npids > VWA_FBDIAG_PIDS)) ret = VWA_KERR_ARGS;
  if (ret >= 0) {
    d.head = ksceDisplayGetPrimaryHead();
    d.shell_pid = ksceKernelSysrootGetShellPid();
    int req[2 + VWA_FBDIAG_PIDS], nreq = 0;
    req[nreq++] = -1;
    req[nreq++] = d.shell_pid;
    for (unsigned int i = 0; i < d.npids; i++) {
      SceKernelProcessInfo pi;
      __builtin_memset(&pi, 0, sizeof(pi));
      pi.size = sizeof(pi);
      d.proc_ret[i] = ksceKernelGetProcessInfo(d.pids[i], &pi);
      d.ppid[i] = d.proc_ret[i] >= 0 ? pi.ppid : 0;
      int st = 0;
      d.pstatus_ret[i] = ksceKernelGetProcessStatus(d.pids[i], &st);
      d.pstatus[i] = d.pstatus_ret[i] >= 0 ? st : 0;
      req[nreq++] = d.pids[i];
    }
    d.nent = 0;
    for (int r = 0; r < nreq; r++)
      for (unsigned int index = 0; index < 2; index++) {
        SceDisplayFrameBufInfo fi;
        __builtin_memset(&fi, 0, sizeof(fi));
        fi.size = sizeof(fi);
        VwaFbDiagEnt *e = &d.ent[d.nent++];
        e->req_pid = req[r];
        e->index = index;
        e->ret = ksceDisplayGetProcFrameBufInternal(req[r], d.head, index, &fi);
        e->pid = fi.pid;
        e->base = (unsigned int)fi.framebuf.base;
        e->width = fi.framebuf.width;
        e->height = fi.framebuf.height;
        e->pitch = fi.framebuf.pitch;
        e->pixelformat = fi.framebuf.pixelformat;
        e->vblankcount = fi.vblankcount;
      }
    ret = ksceKernelCopyToUser(ud, &d, sizeof(d));
  }
  EXIT_SYSCALL(state);
  return ret;
}

int vwaKKillProcess(int pid) {
  unsigned int state;
  ENTER_SYSCALL(state);
  int ret;
  SceKernelProcessInfo pi;
  __builtin_memset(&pi, 0, sizeof(pi));
  pi.size = sizeof(pi);
  if (pid <= 0 || pid == KERNEL_PID || pid == ksceKernelSysrootGetShellPid()) ret = VWA_KERR_ARGS;
  else if ((ret = ksceKernelGetProcessInfo(pid, &pi)) >= 0) ret = ksceAppMgrKillProcess(pid);
  EXIT_SYSCALL(state);
  return ret;
}

int vwaKFbInfo(VwaFbInfo *uinfo) {
  unsigned int state;
  ENTER_SYSCALL(state);
  SceDisplayFrameBufInfo fi;
  int head = 0, ret = get_fb(&fi, &head);
  if (ret == 0) {
    unsigned int usize = 0;
    ret = ksceKernelCopyFromUser(&usize, uinfo, 4);
    if (ret >= 0) {
      VwaFbInfo o;
      fill_info(&o, &fi, head);
      /* API 6 callers pass the smaller struct: copy only what they asked for */
      unsigned int n = usize && usize < sizeof(o) ? usize : sizeof(o);
      ret = ksceKernelCopyToUser(uinfo, &o, n);
    }
  } else ret = VWA_KERR_NOFB;
  EXIT_SYSCALL(state);
  return ret;
}

/* Region copy shared by vwaKFbRead and vwaKFbReadEx. Called with fb_mtx held. All bounds are checked before
 * anything is copied; returns bytes or <0. */
/* One layer's rows: a direct copy from the owner's process, or (when that fails) a kernel mapping of the strip. */
typedef struct { const SceDisplayFrameBufInfo *fi; SceUID map_uid; const unsigned char *mapped; unsigned int y0; } FbSrc;

static int src_open(FbSrc *s, const SceDisplayFrameBufInfo *fi, unsigned int y0, unsigned int rows, unsigned int x0, int note) {
  s->fi = fi; s->map_uid = -1; s->mapped = NULL; s->y0 = y0;
  if (fi->pid == KERNEL_PID_) return 0;
  unsigned int pitch = fi->framebuf.pitch;
  const unsigned char *base = (const unsigned char *)fi->framebuf.base;
  unsigned char probe[4];
  int r = ksceKernelCopyFromUserProc(fi->pid, probe, base + ((size_t)y0 * pitch + x0) * 4, 4);
  if (r >= 0) return 0;
  void *page = NULL;
  SceSize ksize = 0;
  SceUInt32 koff = 0;
  s->map_uid = ksceKernelProcUserMap(fi->pid, "vwa_fbmap", 1 /* read */, base + (size_t)y0 * pitch * 4,
                                     (size_t)rows * pitch * 4, &page, &ksize, &koff);
  if (note) { last_err[0] = r; last_err[1] = s->map_uid < 0 ? s->map_uid : 0; }
  if (s->map_uid < 0) return s->map_uid;
  s->mapped = (const unsigned char *)page + koff;
  return 0;
}

static int src_row(const FbSrc *s, unsigned int y, unsigned int x0, unsigned int row_bytes, unsigned char *out) {
  unsigned int pitch = s->fi->framebuf.pitch;
  if (s->mapped) { __builtin_memcpy(out, s->mapped + ((size_t)(y - s->y0) * pitch + x0) * 4, row_bytes); return 0; }
  const unsigned char *src = (const unsigned char *)s->fi->framebuf.base + ((size_t)y * pitch + x0) * 4;
  if (s->fi->pid == KERNEL_PID_) { __builtin_memcpy(out, src, row_bytes); return 0; }
  return ksceKernelCopyFromUserProc(s->fi->pid, out, src, row_bytes);
}

static void src_close(FbSrc *s) {
  if (s->map_uid >= 0) ksceKernelFreeMemBlock(s->map_uid);
  s->map_uid = -1;
}

/* SceShell's layer (straight alpha, A8B8G8R8) over the base, in place; returns the pixels it touched. */
static unsigned int blend_over(uint32_t *dst, const uint32_t *top, unsigned int n) {
  unsigned int touched = 0;
  for (unsigned int i = 0; i < n; i++) {
    uint32_t t = top[i], a = t >> 24;
    if (!a) continue;
    touched++;
    if (a == 255) { dst[i] = t; continue; }
    uint32_t d = dst[i], o = 0xFF000000u;
    for (int sh = 0; sh < 24; sh += 8) o |= ((((t >> sh) & 255) * a + ((d >> sh) & 255) * (255 - a) + 127) / 255) << sh;
    dst[i] = o;
  }
  return touched;
}

/* Copy a region of fi (with ovl, when given, blended over it) to the caller. *ovl_pixels counts blended pixels. */
static int fb_copy(const SceDisplayFrameBufInfo *fi, const SceDisplayFrameBufInfo *ovl, unsigned int y0, unsigned int rows,
                   unsigned int x0, unsigned int cols, void *dst, unsigned int dst_size, unsigned int *ovl_pixels) {
  unsigned int w = fi->framebuf.width, h = fi->framebuf.height, pitch = fi->framebuf.pitch;
  if (!w || !h || w > 4096 || h > 4096 || pitch < w || pitch > 4096) return VWA_KERR_GEOMETRY;
  if (ovl && (ovl->framebuf.width != w || ovl->framebuf.height != h || ovl->framebuf.pitch < w || ovl->framebuf.pitch > 4096 ||
              ovl->framebuf.pixelformat != fi->framebuf.pixelformat))
    return VWA_KERR_GEOMETRY;
  if (!cols) { x0 = 0; cols = w; }
  if (x0 >= w || cols > w - x0 || y0 >= h || !rows || rows > h - y0) return VWA_KERR_GEOMETRY;
  unsigned int row_bytes = cols * 4;
  if (row_bytes > sizeof(bounce) || (unsigned long long)rows * row_bytes > dst_size) return VWA_KERR_GEOMETRY;
  unsigned int per = sizeof(bounce) / row_bytes, done = 0;
  FbSrc a, b;
  int ret = src_open(&a, fi, y0, rows, x0, 1);
  if (ret < 0) return ret;
  b.map_uid = -1;
  if (ovl && (ret = src_open(&b, ovl, y0, rows, x0, 0)) < 0) { src_close(&a); return ret; }
  while (done < rows) {
    unsigned int n = rows - done < per ? rows - done : per;
    for (unsigned int i = 0; i < n; i++) {
      int r = src_row(&a, y0 + done + i, x0, row_bytes, bounce + i * row_bytes);
      if (r >= 0 && ovl) r = src_row(&b, y0 + done + i, x0, row_bytes, bounce2 + i * row_bytes);
      if (r < 0) { last_err[2] = r; ret = r; goto out; }
    }
    if (ovl) *ovl_pixels += blend_over((uint32_t *)bounce, (const uint32_t *)bounce2, n * cols);
    int r = ksceKernelCopyToUser((unsigned char *)dst + (size_t)done * row_bytes, bounce, n * row_bytes);
    if (r < 0) { last_err[3] = r; ret = r; goto out; }
    done += n;
  }
  ret = (int)(rows * row_bytes);
out:
  src_close(&a);
  src_close(&b);
  return ret;
}

int vwaKFbRead(unsigned int y0_rows, unsigned int expect_width, void *dst, unsigned int dst_size) {
  unsigned int y0 = y0_rows & 0xFFFF, rows = y0_rows >> 16;
  unsigned int state;
  ENTER_SYSCALL(state);
  int ret;
  SceDisplayFrameBufInfo fi;
  int head;
  ksceKernelLockFastMutex(&fb_mtx);
  if (get_fb(&fi, &head) < 0) ret = VWA_KERR_NOFB;
  else if (fi.framebuf.width != expect_width) ret = VWA_KERR_CHANGED;
  else {
    unsigned int h = fi.framebuf.height;
    if (y0 < h && rows > h - y0) rows = h - y0;
    if (expect_width && (unsigned long long)rows * expect_width * 4 > dst_size) rows = dst_size / (expect_width * 4);
    unsigned int px = 0;
    ret = fb_copy(&fi, NULL, y0, rows, 0, 0, dst, dst_size, &px);
  }
  ksceKernelUnlockFastMutex(&fb_mtx);
  EXIT_SYSCALL(state);
  return ret;
}

int vwaKFbReadEx(const VwaFbReq *ureq, void *dst, unsigned int dst_size, VwaFbInfo *uused) {
  unsigned int state;
  ENTER_SYSCALL(state);
  int ret;
  VwaFbReq req;
  SceDisplayFrameBufInfo fi;
  int head = 0;
  __builtin_memset(&req, 0, sizeof(req));
  if (ksceKernelCopyFromUser(&req, ureq, sizeof(req)) < 0 || req.size != sizeof(req) || req.layer > VWA_FB_LAYER_TOP) {
    ret = VWA_KERR_ARGS;
    goto out_nolock;
  }
  ksceKernelLockFastMutex(&fb_mtx);
  /* TOP: the framebuffer AUTO picks (the pre-API-10 choice, unchanged), and only when that is the app's layer
   * SceShell's layer over it. At home and on the lock screen this makes exactly the calls of AUTO. (Builds that
   * queried the layers differently there powered the console off three times right after an A/B update,
   * 2026-12-07; never reproduced otherwise, cause not found.) */
  SceDisplayFrameBufInfo ofi;
  int have_ovl = 0, ohead = 0;
  unsigned int opx = 0;
  int got = get_fb_layer(&fi, &head, req.layer == VWA_FB_LAYER_TOP ? VWA_FB_LAYER_AUTO : req.layer);
  if (req.layer == VWA_FB_LAYER_TOP && got == 0)
    have_ovl = get_fb_layer(&ofi, &ohead, VWA_FB_LAYER_SHELL) == 1 && ofi.pid != fi.pid;
  if (got < 0) ret = VWA_KERR_NOFB;
  else if ((req.flags & VWA_FB_EXPECT) &&
           (fi.pid != req.expect_pid || fi.framebuf.width != req.expect_w || fi.framebuf.height != req.expect_h ||
            fi.framebuf.pitch != req.expect_pitch || fi.framebuf.pixelformat != req.expect_fmt))
    ret = VWA_KERR_CHANGED;
  else ret = fb_copy(&fi, have_ovl ? &ofi : NULL, req.y0, req.rows, req.x0, req.cols, dst, dst_size, &opx);
  if (uused && ret != VWA_KERR_NOFB) {
    VwaFbInfo o;
    fill_info(&o, &fi, head);
    if (have_ovl) { o.ovl_pid = ofi.pid; o.ovl_vblank = ofi.vblankcount; o.ovl_pixels = opx; }
    if (ksceKernelCopyToUser(uused, &o, sizeof(o)) < 0 && ret >= 0) ret = VWA_KERR_ARGS;
  }
  ksceKernelUnlockFastMutex(&fb_mtx);
out_nolock:
  EXIT_SYSCALL(state);
  return ret;
}

/* ---------------- button injection ----------------
 * Same publication scheme as the touch gesture (common/gesture.h): x0 holds the button mask, total_us the
 * duration. A read past the end expires it (compare-and-swap on the generation), and vwaKTouchSweep expires
 * it on the 64-bit clock, so a hold can never come back when the 32-bit clock wraps. */
static VwaGestureState btn;

typedef struct { unsigned int nid; int negative; } CtrlFn;
static const CtrlFn CTRL_FNS[] = {
  {0xA9C3CED6, 0}, /* sceCtrlPeekBufferPositive */
  {0x15F81E8C, 0}, /* sceCtrlPeekBufferPositive2 */
  {0xA59454D3, 0}, /* sceCtrlPeekBufferPositiveExt */
  {0x860BF292, 0}, /* sceCtrlPeekBufferPositiveExt2 */
  {0x67E7AB83, 0}, /* sceCtrlReadBufferPositive */
  {0xC4226A3E, 0}, /* sceCtrlReadBufferPositive2 */
  {0xE2D99296, 0}, /* sceCtrlReadBufferPositiveExt */
  {0xA7178860, 0}, /* sceCtrlReadBufferPositiveExt2 */
  {0x104ED1A7, 1}, /* sceCtrlPeekBufferNegative */
  {0x15F96FB0, 1}, /* sceCtrlReadBufferNegative */
};
#define N_CTRL (sizeof(CTRL_FNS) / sizeof(CTRL_FNS[0]))
static tai_hook_ref_t ctrl_ref[N_CTRL];
static SceUID ctrl_hook[N_CTRL];
static int ctrl_installed, ctrl_ok;

static unsigned int buttons_now(void) {
  VwaGesture g;
  if (!vg_snapshot(&btn, &g)) return 0;
  uint32_t el = ksceKernelGetSystemTimeLow() - g.start_low;   /* clock after the snapshot */
  if (el >= g.total_us) { vg_expire(&btn, g.gen, &btn.cb_expired); return 0; }
  return (unsigned int)g.x0;
}

static int inject(int port, SceCtrlData *pad, int ret, int negative) {
  if (ret <= 0 || (port != 0 && port != 1) || !vg_active(&btn)) return ret;
  unsigned int b = buttons_now();
  if (!b) return ret;
  for (int i = 0; i < ret && i < 64; i++) {
    unsigned int *field = (unsigned int *)((char *)&pad[i] + offsetof(SceCtrlData, buttons)), v;
    if (ksceKernelCopyFromUser(&v, field, 4) < 0) break;
    v = negative ? (v & ~b) : (v | b);
    ksceKernelCopyToUser(field, &v, 4);
  }
  return ret;
}

#define CTRL_HOOK(i)                                                                \
  static int ctrl_hk##i(int port, SceCtrlData *pad, int count) {                    \
    while (!ctrl_ref[i]) ksceKernelDelayThread(100);                                \
    int ret = TAI_CONTINUE(int, ctrl_ref[i], port, pad, count);                     \
    return inject(port, pad, ret, CTRL_FNS[i].negative);                            \
  }
CTRL_HOOK(0) CTRL_HOOK(1) CTRL_HOOK(2) CTRL_HOOK(3) CTRL_HOOK(4)
CTRL_HOOK(5) CTRL_HOOK(6) CTRL_HOOK(7) CTRL_HOOK(8) CTRL_HOOK(9)
static void *const CTRL_HKS[N_CTRL] = {ctrl_hk0, ctrl_hk1, ctrl_hk2, ctrl_hk3, ctrl_hk4,
                                       ctrl_hk5, ctrl_hk6, ctrl_hk7, ctrl_hk8, ctrl_hk9};

static void install_ctrl_hooks(void) {
  if (ctrl_installed) return;
  ctrl_installed = 1;
  for (unsigned int i = 0; i < N_CTRL; i++) {
    ctrl_hook[i] = taiHookFunctionExportForKernel(KERNEL_PID, &ctrl_ref[i], "SceCtrl", TAI_ANY_LIBRARY,
                                                  CTRL_FNS[i].nid, CTRL_HKS[i]);
    if (ctrl_hook[i] >= 0) ctrl_ok |= 1 << i;
  }
}

int vwaKSetButtons(unsigned int buttons, unsigned int ms) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&ctrl_mtx);
  install_ctrl_hooks();
  if (!buttons || !ms) vg_cancel(&btn);
  else {
    VwaGesture g;
    __builtin_memset(&g, 0, sizeof(g));
    g.x0 = (int32_t)buttons;
    g.total_us = (ms > 60000 ? 60000 : ms) * 1000;
    g.start_wide = (uint64_t)ksceKernelGetSystemTimeWide();
    g.start_low = ksceKernelGetSystemTimeLow();
    vg_publish(&btn, &g);
    /* (API 10) count an injected press as user activity, like a real one and like vwaKTouch: an app that sees no
     * activity is suspended by the system after a few minutes (seen 2026-12-07), so a test driven only by
     * injected input lost its app. The plugin's DISABLE_AUTO_SUSPEND ticks from SceShell did not prevent it. */
    ksceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
  }
  int ret = ctrl_ok;
  ksceKernelUnlockFastMutex(&ctrl_mtx);
  EXIT_SYSCALL(state);
  return ret;
}

int vwaKCtrlStatus(unsigned int *out7) {
  unsigned int state;
  ENTER_SYSCALL(state);
  VwaGesture g;
  unsigned int injected = vg_snapshot(&btn, &g) ? (unsigned int)g.x0 : 0;
  unsigned int o[7] = {(unsigned int)ctrl_ok, (unsigned int)N_CTRL, injected, (unsigned int)last_err[0],
                       (unsigned int)last_err[1], (unsigned int)last_err[2], (unsigned int)last_err[3]};
  int ret = ksceKernelCopyToUser(out7, o, sizeof(o));
  EXIT_SYSCALL(state);
  return ret;
}

/* ---------------- touch injection ----------------
 * One synthetic finger on one panel: moves from (x0,y0) to (x1,y1) over move_ms, stays at the end
 * for hold_ms, then lifts (the real panel data shows again). Panel coordinates (front 1920x1088).
 * The gesture lives in `gst` (common/gesture.h): published by vwaKTouch, read without waiting by the
 * driver callback and the user-level hooks, expired by whichever reader sees it end first. */
typedef struct {            /* user layout of SceTouchData (psp2/touch.h) */
  unsigned long long timeStamp;
  unsigned int status, reportNum;
  struct { unsigned char id, force; short x, y; unsigned char reserved[8]; unsigned short info; } report[8];
} TouchData;

static VwaGestureState gst;
static unsigned int t_id;          /* writer only */

/* All take (port, SceTouchData *data, nBufs 1..64[, region]) and copy ret * 144 bytes to data:
 * verified in SceTouch's code (disassembly of the module on the test console, fw 3.65 reporting 3.74). SceShell (lock screen, home screen)
 * reads through the Region variants. */
static const unsigned int TOUCH_NIDS[] = {
  0xFF082DF0, /* sceTouchPeek */          0x169A1D58, /* sceTouchRead */
  0x3AD3D0A1, /* sceTouchPeek2 */         0x39401BEA, /* sceTouchRead2 */
  0x04440622, /* sceTouchPeekRegion */    0x93B5635B, /* sceTouchReadRegion */
  0x2CF6D7E2, /* sceTouchPeekRegionExt */ 0x9F0ACAF9, /* sceTouchReadRegionExt */
};
#define N_TOUCH (sizeof(TOUCH_NIDS) / sizeof(TOUCH_NIDS[0]))
static tai_hook_ref_t touch_ref[N_TOUCH];
static int touch_installed, touch_ok;
static volatile unsigned int t_calls[8], t_data, t_written, t_ts_seen, t_now_seen, t_fallback;
static volatile int t_last_ret;

/* ---- driver-level injection (preferred) ----
 * SceTouch's sampling loop calls the Remote Play ("ctrlp") callback for each panel, cb(0, front) then
 * cb(1, back), with the freshly built kernel sample (SceTouchData layout, panel units) before it is
 * stored and processed (SceTouch VWA_SCETOUCH_NID_VALIDATED). A finger written there is a real touch to the whole system:
 * the shell's activity / wake handling sees it too. The user-level rewrite below is not enough for the
 * lock screen, which ignores samples it was not woken by.
 * The callback cannot be unset (NULL is refused); it stays for the life of the module (= boot).
 * It is the Remote Play slot: while it is ours, Remote Play's own touch forwarding is not supported. */
#define NID_SCETOUCHFORDRIVER          0xA4A7DAFC
#define NID_KSCETOUCHSETCTRLPCALLBACK  0x628D9324
int module_get_export_func(SceUID pid, const char *modname, unsigned int libnid, unsigned int funcnid,
                           unsigned int *func);
static volatile int ctrlp_ok;      /* 0 not tried, 1 registered, <0 error */
static volatile unsigned int ctrlp_calls, ctrlp_written;

static void ctrlp_cb(int port, TouchData *d) {   /* runs in the touch driver: no waiting, no user memory */
  ctrlp_calls++;
  if (!d || !vg_active(&gst)) return;
  VwaGesture g;
  int x, y;
  if (!vg_sample(&gst, port, clock_low, 0, &g, &x, &y, NULL)) return;
  d->reportNum = 1;
  d->report[0].id = (unsigned char)g.id;
  d->report[0].force = 0;
  d->report[0].x = x;
  d->report[0].y = y;
  for (int i = 0; i < 8; i++) d->report[0].reserved[i] = 0;
  d->report[0].info = 0;
  ctrlp_written++;
}

static void ctrlp_install(void) {
  unsigned int f = 0;
  int r = module_get_export_func(KERNEL_PID, "SceTouch", NID_SCETOUCHFORDRIVER, NID_KSCETOUCHSETCTRLPCALLBACK, &f);
  if (r >= 0 && f) {
    int (*set_cb)(void *) = (int (*)(void *))f;
    r = set_cb((void *)ctrlp_cb);
    ctrlp_ok = r >= 0 ? 1 : (r < 0 ? r : -1);
  } else ctrlp_ok = r < 0 ? r : -1;
}

static int touch_inject_do(unsigned int port, TouchData *data, unsigned int nbufs, int ret) {
  t_last_ret = ret;
  if (ret > 0) t_data++;
  if (ctrlp_ok == 1) return ret;                  /* injected at the driver already */
  if (ret <= 0 || !data || !vg_active(&gst)) return ret;
  VwaGesture g;
  int x, y;
  if (!vg_snapshot(&gst, &g)) return ret;
  uint32_t now = ksceKernelGetSystemTimeLow();       /* after the snapshot, see vg_sample */
  /* +1 s grace: the reader's sample history still holds the gesture for a while after it ends */
  if (now - g.start_low >= g.total_us + 1000000) { vg_expire(&gst, g.gen, &gst.cb_expired); return ret; }
  if (g.port != (int)port) return ret;
  struct { unsigned char id, force; short x, y; unsigned char reserved[8]; unsigned short info; } rep;
  __builtin_memset(&rep, 0, sizeof(rep));
  rep.id = (unsigned char)g.id;
  rep.force = 0;                             /* the front panel reports 0 (recorded real touch) */
  unsigned int one = 1;
  int n = ret < (int)nbufs ? ret : (int)nbufs;
  if (n > 32) n = 32;                        /* SceShell reads 16; keeps the stack array small */
  /* Sample timestamps are not on ksceKernelGetSystemTimeLow's clock (seen ~7.7 s apart), so each
   * sample is placed relative to the newest one, which is taken as "now". */
  unsigned int ts[32], newest = 0;
  for (int i = 0; i < n; i++) {
    unsigned long long t = 0;
    ksceKernelCopyFromUser(&t, &data[i].timeStamp, 8);
    ts[i] = (unsigned int)t;
    if (i == 0 || (int)(ts[i] - newest) > 0) newest = ts[i];
  }
  t_ts_seen = newest;
  t_now_seen = now;
  for (int i = 0; i < n; i++) {
    int fb = 0;
    if (!vg_history_pos(&g, now, newest - ts[i], &x, &y, &fb)) continue;
    if (fb) t_fallback++;
    rep.x = x;
    rep.y = y;
    ksceKernelCopyToUser(&data[i].reportNum, &one, 4);
    ksceKernelCopyToUser(&data[i].report[0], &rep, sizeof(rep));
    t_written++;
  }
  return ret;
}

/* Touch recorder: what the reader actually got (after injection), for calls where a finger is down
 * in the newest sample or an injected gesture is running. Compare a real gesture with an injected one. */
#define REC_MAX VWA_TOUCHREC_MAX
typedef struct {
  unsigned int now, n, injecting, reserved;
  unsigned int ts[16];
  unsigned char first[144], last[144];
} RecEnt;                                         /* 368 bytes */
static RecEnt rec[REC_MAX];
static VwaTouchRecState rec_st;                   /* the rules are in common/touchrec.h */

static void touch_record(unsigned int port, TouchData *data, unsigned int nbufs, int ret) {
  if (port != 0 || ret <= 0 || !data || !tr_enter(&rec_st, REC_MAX)) return;
  int n = ret < (int)nbufs ? ret : (int)nbufs;
  if (n > 64) n = 64;
  unsigned int num = 0, injecting = vg_active(&gst) ? 1 : 0;
  ksceKernelCopyFromUser(&num, &data[n - 1].reportNum, 4);
  if (!num && !injecting) goto out;
  int k = tr_claim(&rec_st, REC_MAX);
  if (k < 0) goto out;
  RecEnt *e = &rec[k];
  e->now = ksceKernelGetSystemTimeLow();
  e->n = n;
  e->injecting = injecting;
  for (int i = 0; i < 16; i++) {
    unsigned long long t = 0;
    if (i < n) ksceKernelCopyFromUser(&t, &data[i].timeStamp, 8);
    e->ts[i] = (unsigned int)t;
  }
  ksceKernelCopyFromUser(e->first, &data[0], 144);
  ksceKernelCopyFromUser(e->last, &data[n - 1], 144);
out:
  tr_leave(&rec_st);
}

/* Wait until no hook is writing an entry (a few copies: microseconds). ctrl_mtx held. 0, or VWA_KERR_BUSY after 100 ms. */
static int rec_wait_quiet(void) {
  for (int i = 0; !tr_quiet(&rec_st); i++) {
    if (i >= 1000) return VWA_KERR_BUSY;
    ksceKernelDelayThread(100);
  }
  return 0;
}

static int touch_inject(unsigned int port, TouchData *data, unsigned int nbufs, int ret) {
  ret = touch_inject_do(port, data, nbufs, ret);
  touch_record(port, data, nbufs, ret);
  return ret;
}

int vwaKTouchRec(unsigned int arm) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&ctrl_mtx);
  tr_stop(&rec_st);
  int n = rec_wait_quiet();
  if (n >= 0) {
    if (arm) tr_start(&rec_st);
    n = arm ? 0 : (int)tr_count(&rec_st, REC_MAX);
  }
  ksceKernelUnlockFastMutex(&ctrl_mtx);
  EXIT_SYSCALL(state);
  return n;
}

int vwaKTouchRecGet(void *dst, unsigned int size) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&ctrl_mtx);              /* no restart while the entries are copied */
  unsigned int bytes = tr_count(&rec_st, REC_MAX) * sizeof(RecEnt);
  int ret = rec_wait_quiet();                      /* after the count: those entries are complete */
  if (bytes > size) bytes = size - size % sizeof(RecEnt);
  if (ret >= 0 && bytes) ret = ksceKernelCopyToUser(dst, rec, bytes);
  ksceKernelUnlockFastMutex(&ctrl_mtx);
  EXIT_SYSCALL(state);
  return ret < 0 ? ret : (int)(bytes / sizeof(RecEnt));
}

#define TOUCH_HOOK(i)                                                                       \
  static int touch_hk##i(unsigned int port, TouchData *data, unsigned int n, int region) {  \
    while (!touch_ref[i]) ksceKernelDelayThread(100);                                       \
    t_calls[i]++;                                                                           \
    int ret = TAI_CONTINUE(int, touch_ref[i], port, data, n, region);                       \
    return touch_inject(port, data, n, ret);                                                \
  }
TOUCH_HOOK(0) TOUCH_HOOK(1) TOUCH_HOOK(2) TOUCH_HOOK(3)
TOUCH_HOOK(4) TOUCH_HOOK(5) TOUCH_HOOK(6) TOUCH_HOOK(7)
static void *const TOUCH_HKS[N_TOUCH] = {touch_hk0, touch_hk1, touch_hk2, touch_hk3,
                                         touch_hk4, touch_hk5, touch_hk6, touch_hk7};

int vwaKTouch(unsigned int port_hold, unsigned int xy0, unsigned int xy1, unsigned int move_ms) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&ctrl_mtx);
  int ret;
  if (port_hold == 0xFFFFFFFF) {                 /* all ones: lift now */
    vg_cancel(&gst);
    ret = touch_ok;
    goto out;
  }
  if (!VWA_TOUCH_VALIDATED(scetouch_nid_get()) && !(port_hold & VWA_TOUCH_ALLOW_UNVALIDATED)) { ret = VWA_KERR_UNVALIDATED; goto out; }
  if (!touch_installed) {
    touch_installed = 1;
    ctrlp_install();
    for (unsigned int i = 0; i < N_TOUCH; i++) {
      SceUID h = taiHookFunctionExportForKernel(KERNEL_PID, &touch_ref[i], "SceTouch", TAI_ANY_LIBRARY,
                                                TOUCH_NIDS[i], TOUCH_HKS[i]);
      if (h >= 0) touch_ok |= 1 << i;
    }
  }
  unsigned int port = port_hold & 0xFF;
  unsigned int hold_ms = (port_hold >> 8) & 0x3FFFFF;
  unsigned int pre_ms = move_ms >> 16;
  move_ms &= 0xFFFF;
  if (port > 1) { ret = VWA_KERR_ARGS; goto out; }
  if (move_ms > 10000) move_ms = 10000;
  if (pre_ms > 5000) pre_ms = 5000;
  if (hold_ms > 60000) hold_ms = 60000;
  VwaGesture g;
  __builtin_memset(&g, 0, sizeof(g));
  g.port = (int32_t)port;
  g.x0 = (short)(xy0 & 0xFFFF); g.y0 = (short)(xy0 >> 16);
  g.x1 = (short)(xy1 & 0xFFFF); g.y1 = (short)(xy1 >> 16);
  g.pre_us = pre_ms * 1000;
  g.move_us = move_ms * 1000;
  g.total_us = (pre_ms + move_ms + hold_ms) * 1000 + 1;
  t_id = t_id % 127 + 1;                      /* 1..127; the first gesture after boot gets 1 */
  g.id = t_id;
  g.start_wide = (uint64_t)ksceKernelGetSystemTimeWide();
  g.start_low = ksceKernelGetSystemTimeLow();
  vg_publish(&gst, &g);
  /* a real touch reports user activity to the power manager (resets dimming / idle state);
   * without it SceShell's lock screen does not react to the gesture */
  ksceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
  ret = touch_ok;
out:
  ksceKernelUnlockFastMutex(&ctrl_mtx);
  EXIT_SYSCALL(state);
  return ret;
}

int vwaKTouchSweep(void) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&ctrl_mtx);   /* the writer's lock: nothing is published during the sweep */
  uint64_t now = (uint64_t)ksceKernelGetSystemTimeWide();
  int r = vg_sweep(&gst, now, 1000000);
  r |= vg_sweep(&btn, now, 0) << 1;
  ksceKernelUnlockFastMutex(&ctrl_mtx);
  EXIT_SYSCALL(state);
  return r;
}

int vwaKTouchStatus(unsigned int *out15) {
  unsigned int state;
  ENTER_SYSCALL(state);
  unsigned int o[15];
  o[0] = (unsigned int)touch_ok;
  for (int i = 0; i < 8; i++) o[1 + i] = t_calls[i];
  o[9] = t_data;
  o[10] = t_written;
  o[11] = (unsigned int)t_last_ret;
  o[12] = ctrlp_ok == 1 ? 1 : 0;
  o[13] = ctrlp_calls;
  o[14] = ctrlp_written;
  int ret = ksceKernelCopyToUser(out15, o, sizeof(o));
  EXIT_SYSCALL(state);
  return ret;
}

int vwaKInfo(VwaKInfo *uout) {
  unsigned int state;
  ENTER_SYSCALL(state);
  VwaKInfo o;
  __builtin_memset(&o, 0, sizeof(o));
  o.size = sizeof(o);
  o.api = VWA_KERNEL_API;
  const char *v = VWA_VERSION_STR, *b = VWA_BUILD_ID;
  for (unsigned int i = 0; v[i] && i < sizeof(o.version) - 1; i++) o.version[i] = v[i];
  for (unsigned int i = 0; b[i] && i < sizeof(o.build) - 1; i++) o.build[i] = b[i];
  o.fw = fw_get();
  o.scetouch_nid = scetouch_nid_get();
  o.fw_validated = VWA_TOUCH_VALIDATED(o.scetouch_nid) ? 1 : 0;
  o.touch_cb = ctrlp_ok;
  o.touch_gen = vg_active(&gst);
  o.touch_sweeps = gst.sweeps;
  o.touch_cb_expired = gst.cb_expired;
  int ret = ksceKernelCopyToUser(uout, &o, sizeof(o));
  EXIT_SYSCALL(state);
  return ret < 0 ? ret : 0;
}

int _start(SceSize args, void *argp) __attribute__((weak, alias("module_start")));
int module_start(SceSize args, void *argp) {
  ksceKernelInitializeFastMutex(&fb_mtx, "vwa_fb", 0, NULL);
  ksceKernelInitializeFastMutex(&ctrl_mtx, "vwa_ctrl", 0, NULL);
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
  return SCE_KERNEL_STOP_CANCEL;   /* the plugin imports our syscalls and the touch callback cannot be unset */
}

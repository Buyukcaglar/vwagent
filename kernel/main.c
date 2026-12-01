/*
 * vwagent.skprx: kernel half of the vwagent remote test agent.
 *
 * Boot-safe by design: module_start only initialises a mutex. Nothing is hooked until the SceShell
 * plugin asks for button injection; the screen capture only reads memory when asked.
 *
 * Syscalls (library vwagent_user, see common/vwagent.h):
 *   vwaKFbInfo / vwaKFbRead  - read the framebuffer that is on screen, whichever process owns it
 *   vwaKSetButtons           - OR buttons into every SceCtrl read for a while (hooks SceCtrl's
 *                              user-facing read functions on first use)
 */
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/kernel/suspend.h>
#include <psp2kern/display.h>
#include <psp2kern/ctrl.h>
#include <taihen.h>
#include <stddef.h>
#include "../common/vwagent.h"

#define ENTER_SYSCALL(state) do { \
    asm volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(state)); \
    asm volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state << 16) : "memory"); \
  } while (0)
#define EXIT_SYSCALL(state) do { asm volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state) : "memory"); } while (0)

#define KERNEL_PID_ 0x10005
static SceKernelFastMutex fb_mtx, ctrl_mtx;
static unsigned char bounce[64 * 1024];
/* last capture errors: [0] direct copy probe, [1] map, [2] row copy, [3] copy to caller */
static int last_err[4];

/* ---------------- framebuffer ---------------- */
static int get_fb(SceDisplayFrameBufInfo *fi, int *head_out) {
  int head = ksceDisplayGetPrimaryHead();
  for (int index = 0; index < 2; index++) {
    __builtin_memset(fi, 0, sizeof(*fi));
    fi->size = sizeof(*fi);
    if (ksceDisplayGetProcFrameBufInternal(-1, head, index, fi) >= 0 && fi->framebuf.base) {
      *head_out = head;
      return 0;
    }
  }
  return -1;
}

int vwaKApiVersion(void) { return VWA_KERNEL_API; }

int vwaKFbInfo(VwaFbInfo *uinfo) {
  unsigned int state;
  ENTER_SYSCALL(state);
  SceDisplayFrameBufInfo fi;
  int head = 0, ret = get_fb(&fi, &head);
  if (ret == 0) {
    VwaFbInfo o = {0};
    o.size = sizeof(o);
    o.pid = fi.pid;
    o.width = fi.framebuf.width;
    o.height = fi.framebuf.height;
    o.pitch = fi.framebuf.pitch;
    o.pixelformat = fi.framebuf.pixelformat;
    o.vblankcount = fi.vblankcount;
    o.head = head;
    ret = ksceKernelCopyToUser(uinfo, &o, sizeof(o));
  }
  EXIT_SYSCALL(state);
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
  if (get_fb(&fi, &head) < 0) { ret = -1; goto out; }
  unsigned int w = fi.framebuf.width, h = fi.framebuf.height, pitch = fi.framebuf.pitch;
  if (w != expect_width || w == 0 || w * 4 > sizeof(bounce) || pitch < w) { ret = -2; goto out; }
  if (y0 >= h) { ret = 0; goto out; }
  if (rows > h - y0) rows = h - y0;
  unsigned int row_bytes = w * 4;
  if (rows * row_bytes > dst_size) rows = dst_size / row_bytes;
  unsigned int per = sizeof(bounce) / row_bytes, done = 0;
  /* Fallback when a direct copy fails: map the strip of the owner's framebuffer into the kernel. */
  SceUID map_uid = -1;
  const unsigned char *mapped = NULL;
  if (fi.pid != KERNEL_PID_) {
    unsigned char probe[4];
    int r = ksceKernelCopyFromUserProc(fi.pid, probe, (const unsigned char *)fi.framebuf.base + (size_t)y0 * pitch * 4, 4);
    if (r < 0) {
      void *page = NULL;
      SceSize ksize = 0;
      SceUInt32 koff = 0;
      map_uid = ksceKernelProcUserMap(fi.pid, "vwa_fbmap", 1 /* read */,
                                      (const unsigned char *)fi.framebuf.base + (size_t)y0 * pitch * 4,
                                      (size_t)rows * pitch * 4, &page, &ksize, &koff);
      if (map_uid < 0) { last_err[0] = r; last_err[1] = map_uid; ret = map_uid; goto out; }
      mapped = (const unsigned char *)page + koff;
      last_err[0] = r; last_err[1] = 0;
    }
  }
  while (done < rows) {
    unsigned int n = rows - done < per ? rows - done : per;
    for (unsigned int i = 0; i < n; i++) {
      const unsigned char *src = (const unsigned char *)fi.framebuf.base + (size_t)(y0 + done + i) * pitch * 4;
      int r = 0;
      if (mapped) __builtin_memcpy(bounce + i * row_bytes, mapped + (size_t)(done + i) * pitch * 4, row_bytes);
      else if (fi.pid == KERNEL_PID_) __builtin_memcpy(bounce + i * row_bytes, src, row_bytes);
      else r = ksceKernelCopyFromUserProc(fi.pid, bounce + i * row_bytes, src, row_bytes);
      if (r < 0) { last_err[2] = r; ret = r; goto unmap; }
    }
    int r = ksceKernelCopyToUser((unsigned char *)dst + (size_t)done * row_bytes, bounce, n * row_bytes);
    if (r < 0) { last_err[3] = r; ret = r; goto unmap; }
    done += n;
  }
  ret = (int)(rows * row_bytes);
unmap:
  if (map_uid >= 0) ksceKernelFreeMemBlock(map_uid);
out:
  ksceKernelUnlockFastMutex(&fb_mtx);
  EXIT_SYSCALL(state);
  return ret;
}

/* ---------------- button injection ---------------- */
static volatile unsigned int inj_buttons, inj_until;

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

static int inject(int port, SceCtrlData *pad, int ret, int negative) {
  unsigned int b = inj_buttons;
  if (ret <= 0 || !b || (port != 0 && port != 1)) return ret;
  if ((int)(ksceKernelGetSystemTimeLow() - inj_until) >= 0) { inj_buttons = 0; return ret; }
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
  inj_until = ksceKernelGetSystemTimeLow() + (ms > 60000 ? 60000 : ms) * 1000;
  inj_buttons = buttons;
  int ret = ctrl_ok;
  ksceKernelUnlockFastMutex(&ctrl_mtx);
  EXIT_SYSCALL(state);
  return ret;
}

int vwaKCtrlStatus(unsigned int *out3) {
  unsigned int state;
  ENTER_SYSCALL(state);
  unsigned int o[7] = {(unsigned int)ctrl_ok, (unsigned int)N_CTRL, inj_buttons, (unsigned int)last_err[0],
                       (unsigned int)last_err[1], (unsigned int)last_err[2], (unsigned int)last_err[3]};
  int ret = ksceKernelCopyToUser(out3, o, sizeof(o));
  EXIT_SYSCALL(state);
  return ret;
}

/* ---------------- touch injection ----------------
 * One synthetic finger on one panel: moves from (x0,y0) to (x1,y1) over move_ms, stays at the end
 * for hold_ms, then lifts (the real panel data shows again). Panel coordinates (front 1920x1088). */
typedef struct {            /* user layout of SceTouchData (psp2/touch.h) */
  unsigned long long timeStamp;
  unsigned int status, reportNum;
  struct { unsigned char id, force; short x, y; unsigned char reserved[8]; unsigned short info; } report[8];
} TouchData;

static volatile int t_active, t_port;
static volatile int t_x0, t_y0, t_x1, t_y1;
static volatile unsigned int t_start, t_pre_us, t_move_us, t_total_us;
static volatile unsigned char t_id;

/* All take (port, SceTouchData *data, nBufs 1..64[, region]) and copy ret * 144 bytes to data:
 * verified in SceTouch's code (disassembly of the fw dump, device/results/dump/SceTouch_seg0.bin).
 * SceShell (lock screen, home screen) reads through the Region variants. */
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

/* Finger position at time el (us since the gesture started); 0 if the finger is not down then. */
static int touch_pos(unsigned int el, int *x, int *y) {
  if ((int)el < 0 || el >= t_total_us) return 0;
  *x = t_x0; *y = t_y0;
  if (el < t_pre_us) return 1;                /* resting on the start point (a real finger does) */
  el -= t_pre_us;
  *x = t_x1; *y = t_y1;
  if (el < t_move_us) {
    *x = t_x0 + (int)((long long)(t_x1 - t_x0) * el / t_move_us);
    *y = t_y0 + (int)((long long)(t_y1 - t_y0) * el / t_move_us);
  }
  return 1;
}

/* The caller gets a history of samples (SceShell reads 16 per call, at ~30 Hz, so most samples are
 * ones it has seen before). Each sample is rewritten from its own timestamp: the finger appears at
 * the sample where the gesture starts and moves through later samples, as a real one would.
 * (0.2.1-0.2.3 wrote the current position into every sample: the whole history jumped at once, and
 * the lock screen's peel ignored it.) */
/* ---- driver-level injection (preferred) ----
 * SceTouch's sampling loop calls the Remote Play ("ctrlp") callback for each panel, cb(0, front) then
 * cb(1, back), with the freshly built kernel sample (SceTouchData layout, panel units) before it is
 * stored and processed (fw 3.74 SceTouch, sub_179c). A finger written there is a real touch to the
 * whole system: the shell's activity / wake handling sees it too. The user-level rewrite below is
 * not enough for the lock screen, which ignores samples it was not woken by.
 * The callback cannot be unset (NULL is refused); it stays for the life of the module (= boot). */
#define NID_SCETOUCHFORDRIVER          0xA4A7DAFC
#define NID_KSCETOUCHSETCTRLPCALLBACK  0x628D9324
int module_get_export_func(SceUID pid, const char *modname, unsigned int libnid, unsigned int funcnid,
                           unsigned int *func);
static volatile int ctrlp_ok;
static volatile unsigned int ctrlp_calls, ctrlp_written;
static int touch_pos(unsigned int el, int *x, int *y);

static void ctrlp_cb(int port, TouchData *d) {   /* runs in the touch driver: no waiting, no user memory */
  ctrlp_calls++;
  if (!t_active || port != t_port || !d) return;
  int x, y;
  if (!touch_pos(ksceKernelGetSystemTimeLow() - t_start, &x, &y)) return;
  d->reportNum = 1;
  d->report[0].id = t_id;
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
    ctrlp_ok = set_cb((void *)ctrlp_cb) >= 0;
  }
}

static int touch_inject_do(unsigned int port, TouchData *data, unsigned int nbufs, int ret) {
  t_last_ret = ret;
  if (ret > 0) t_data++;
  if (ctrlp_ok) return ret;                       /* injected at the driver already */
  if (ret <= 0 || !t_active || (int)port != t_port || !data) return ret;
  unsigned int now = ksceKernelGetSystemTimeLow();
  if (now - t_start >= t_total_us + 1000000) { t_active = 0; return ret; }   /* +1 s: history ages out */
  struct { unsigned char id, force; short x, y; unsigned char reserved[8]; unsigned short info; } rep;
  __builtin_memset(&rep, 0, sizeof(rep));
  rep.id = t_id;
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
    int x, y, down;
    unsigned int age = newest - ts[i];
    if (age > 2000000) {                     /* nonsense timestamp: the old way */
      t_fallback++;
      down = touch_pos(now - t_start, &x, &y);
    } else {
      down = touch_pos(now - age - t_start, &x, &y);
    }
    if (!down) continue;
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
#define REC_MAX 64
typedef struct {
  unsigned int now, n, injecting, reserved;
  unsigned int ts[16];
  unsigned char first[144], last[144];
} RecEnt;                                         /* 368 bytes */
static RecEnt rec[REC_MAX];
static volatile int rec_armed, rec_n;

static void touch_record(unsigned int port, TouchData *data, unsigned int nbufs, int ret) {
  if (!rec_armed || port != 0 || ret <= 0 || !data || rec_n >= REC_MAX) return;
  int n = ret < (int)nbufs ? ret : (int)nbufs;
  if (n > 64) n = 64;
  unsigned int num = 0;
  ksceKernelCopyFromUser(&num, &data[n - 1].reportNum, 4);
  if (!num && !t_active) return;
  int k = __atomic_fetch_add(&rec_n, 1, __ATOMIC_SEQ_CST);
  if (k >= REC_MAX) return;
  RecEnt *e = &rec[k];
  e->now = ksceKernelGetSystemTimeLow();
  e->n = n;
  e->injecting = t_active;
  for (int i = 0; i < 16; i++) {
    unsigned long long t = 0;
    if (i < n) ksceKernelCopyFromUser(&t, &data[i].timeStamp, 8);
    e->ts[i] = (unsigned int)t;
  }
  ksceKernelCopyFromUser(e->first, &data[0], 144);
  ksceKernelCopyFromUser(e->last, &data[n - 1], 144);
}

static int touch_inject(unsigned int port, TouchData *data, unsigned int nbufs, int ret) {
  ret = touch_inject_do(port, data, nbufs, ret);
  touch_record(port, data, nbufs, ret);
  return ret;
}

int vwaKTouchRec(unsigned int arm) {
  unsigned int state;
  ENTER_SYSCALL(state);
  if (arm) { rec_armed = 0; rec_n = 0; rec_armed = 1; }
  else rec_armed = 0;
  int n = rec_n > REC_MAX ? REC_MAX : rec_n;
  EXIT_SYSCALL(state);
  return n;
}

int vwaKTouchRecGet(void *dst, unsigned int size) {
  unsigned int state;
  ENTER_SYSCALL(state);
  int n = rec_n > REC_MAX ? REC_MAX : rec_n;
  unsigned int bytes = n * sizeof(RecEnt);
  if (bytes > size) bytes = size - size % sizeof(RecEnt);
  int ret = ksceKernelCopyToUser(dst, rec, bytes);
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
  if (!touch_installed) {
    touch_installed = 1;
    ctrlp_install();
    for (unsigned int i = 0; i < N_TOUCH; i++) {
      SceUID h = taiHookFunctionExportForKernel(KERNEL_PID, &touch_ref[i], "SceTouch", TAI_ANY_LIBRARY,
                                                TOUCH_NIDS[i], TOUCH_HKS[i]);
      if (h >= 0) touch_ok |= 1 << i;
    }
  }
  unsigned int hold_ms = port_hold >> 8;
  unsigned int pre_ms = move_ms >> 16;
  move_ms &= 0xFFFF;
  if (move_ms > 10000) move_ms = 10000;
  if (pre_ms > 5000) pre_ms = 5000;
  if (hold_ms > 60000) hold_ms = 60000;
  t_active = 0;
  t_port = port_hold & 0xFF;
  t_x0 = (short)(xy0 & 0xFFFF); t_y0 = (short)(xy0 >> 16);
  t_x1 = (short)(xy1 & 0xFFFF); t_y1 = (short)(xy1 >> 16);
  t_pre_us = pre_ms * 1000;
  t_move_us = move_ms * 1000;
  t_total_us = (pre_ms + move_ms + hold_ms) * 1000 + 1;
  t_id = t_id % 127 + 1;                      /* 1..127; the first gesture after boot gets 1 */
  t_start = ksceKernelGetSystemTimeLow();
  t_active = port_hold != 0xFFFFFFFF;   /* all ones: lift now */
  /* a real touch reports user activity to the power manager (resets dimming / idle state);
   * without it SceShell's lock screen does not react to the gesture */
  if (t_active) ksceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
  int ret = touch_ok;
  ksceKernelUnlockFastMutex(&ctrl_mtx);
  EXIT_SYSCALL(state);
  return ret;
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
  o[12] = (unsigned int)ctrlp_ok;
  o[13] = ctrlp_calls;
  o[14] = ctrlp_written;
  int ret = ksceKernelCopyToUser(out15, o, sizeof(o));
  EXIT_SYSCALL(state);
  return ret;
}

int _start(SceSize args, void *argp) __attribute__((weak, alias("module_start")));
int module_start(SceSize args, void *argp) {
  ksceKernelInitializeFastMutex(&fb_mtx, "vwa_fb", 0, NULL);
  ksceKernelInitializeFastMutex(&ctrl_mtx, "vwa_ctrl", 0, NULL);
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
  return SCE_KERNEL_STOP_CANCEL;   /* the plugin imports our syscalls; stay until reboot */
}

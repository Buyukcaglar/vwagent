/* vwagent: interface between the kernel module (vwagent.skprx) and the SceShell plugin (vwagent.suprx). */
#ifndef VWAGENT_H
#define VWAGENT_H

#define VWA_VERSION_STR "0.4.1"
#define VWA_KERNEL_API  11
#ifndef VWA_BUILD_ID
#define VWA_BUILD_ID "unknown"   /* build.sh passes the source commit (+"-dirty") */
#endif

/* The fw-specific part (touch: SceTouch's driver callback and sample layout) was checked against one
 * SceTouch build, identified by its module NID. The firmware version is not used: HENkaku's version
 * spoofing changes what ksceKernelGetSystemSwVersion reports (the test console is 3.65 reporting 3.74). */
#define VWA_SCETOUCH_NID_VALIDATED 0xCAC035DEu    /* SceTouch of fw 3.65: module info in its code segment, test console 2026-12-06 */
#define VWA_TOUCH_VALIDATED(scetouch_nid) ((scetouch_nid) == VWA_SCETOUCH_NID_VALIDATED)

/* Kernel error codes (negative, outside the SCE facility ranges the plugin passes through). */
#define VWA_KERR_NOFB        ((int)0x80F70001)   /* no framebuffer on the primary head */
#define VWA_KERR_GEOMETRY    ((int)0x80F70002)   /* width/height/pitch/request out of range */
#define VWA_KERR_CHANGED     ((int)0x80F70003)   /* VWA_FB_EXPECT: owner/geometry differs from the expectation */
#define VWA_KERR_UNVALIDATED ((int)0x80F70004)   /* fw-specific feature on an unvalidated SceTouch build */
#define VWA_KERR_ARGS        ((int)0x80F70005)
#define VWA_KERR_BUSY        ((int)0x80F70006)   /* touch recorder: a hook did not finish its entry in time */

typedef struct VwaFbInfo {
  unsigned int size;     /* sizeof(VwaFbInfo), set by the caller */
  int pid;               /* process that owns the displayed framebuffer */
  unsigned int width, height, pitch, pixelformat;
  unsigned int vblankcount;
  unsigned int head;
  unsigned int base;     /* (API 7) user address of the buffer: changes when the owner flips buffers */
  int ovl_pid;           /* (API 11) VWA_FB_LAYER_TOP: SceShell's layer blended over this one (0: none) */
  unsigned int ovl_vblank;
  unsigned int ovl_pixels;   /* pixels of the rows read where SceShell's layer is not fully transparent */
} VwaFbInfo;

/* (API 7) region read with an owner/geometry expectation, see vwaKFbReadEx */
typedef struct VwaFbReq {
  unsigned int size;     /* sizeof(VwaFbReq) */
  unsigned int y0, rows; /* rows [y0, y0+rows) */
  unsigned int x0, cols; /* columns [x0, x0+cols); cols 0 = the whole row */
  unsigned int flags;    /* VWA_FB_EXPECT */
  int expect_pid;
  unsigned int expect_w, expect_h, expect_pitch, expect_fmt;
  unsigned int layer;    /* (API 10) VWA_FB_LAYER_*: which display layer(s) to read */
} VwaFbReq;
#define VWA_FB_EXPECT 1
/* SceDisplay layers of the primary head (ksceDisplayGetProcFrameBufInternal(-1, head, index)): index 0 is the app's
 * framebuffer, index 1 SceShell's. SceShell draws its dialogs (crash dialog, notifications, quick menu) in its own
 * layer while an app is in front; the display shows both. Seen 2026-12-07: with an app in front and no dialog,
 * SceShell's layer is fully transparent (alpha 0); a crash dialog is alpha 255 over a wash of alpha 77; at home
 * there is no app layer and SceShell's is opaque.
 * AUTO: the pre-API-10 choice (index 0, else index 1). APP, SHELL: that layer alone. TOP (API 11): what the display
 * shows: the app's layer with SceShell's blended over it by its alpha (straight alpha, A8B8G8R8); SceShell's alone
 * when there is no app layer. The expectation (VWA_FB_EXPECT) applies to the base layer. */
#define VWA_FB_LAYER_AUTO  0
#define VWA_FB_LAYER_APP   1
#define VWA_FB_LAYER_SHELL 2
#define VWA_FB_LAYER_TOP   3

/* (API 7) identity of the kernel module and the platform it runs on */
typedef struct VwaKInfo {
  unsigned int size;
  unsigned int api;
  char version[16];
  char build[32];
  unsigned int fw;              /* ksceKernelGetSystemSwVersion().version (reported, may be spoofed), 0 if unknown */
  unsigned int fw_validated;    /* touch validated: VWA_TOUCH_VALIDATED(scetouch_nid) (name kept for API 7) */
  unsigned int scetouch_nid;    /* module NID of SceTouch, 0 if unknown */
  int touch_cb;                 /* driver callback: 0 not tried yet, 1 registered, <0 error */
  unsigned int touch_gen;       /* generation of the current gesture, 0 none */
  unsigned int touch_sweeps;    /* gestures expired by vwaKTouchSweep */
  unsigned int touch_cb_expired;/* gestures expired inside the driver callback */
} VwaKInfo;

/* (API 8) Display/process diagnostics for "which framebuffer is on screen" (vwaKFbDiag). The agent names the
 * framebuffer that SceDisplay reports as configured for the primary head (pid -1, index 0 then 1). On
 * 2026-12-06 that was SceShell's, frozen, and AppMgr listed no app, while a game was on screen after an earlier
 * crash of the same game. This reports every view of the display state so the next occurrence shows which view
 * is wrong. */
#define VWA_FBDIAG_PIDS 4
#define VWA_FBDIAG_ENTS (2 * (2 + VWA_FBDIAG_PIDS))   /* (-1, shell, pids[]) x index 0/1 */
typedef struct VwaFbDiagEnt {
  int req_pid;                  /* -1: the framebuffer configured for the head and index; otherwise that process's */
  unsigned int index;
  int ret;                      /* ksceDisplayGetProcFrameBufInternal */
  int pid;                      /* owner it reports */
  unsigned int base, width, height, pitch, pixelformat, vblankcount;
} VwaFbDiagEnt;
typedef struct VwaFbDiag {
  unsigned int size;            /* sizeof(VwaFbDiag), set by the caller */
  unsigned int npids;           /* in: entries of pids[] to look at */
  int pids[VWA_FBDIAG_PIDS];    /* in: processes to look at (e.g. apps AppMgr listed earlier) */
  int head;
  int shell_pid;                /* ksceKernelSysrootGetShellPid */
  int proc_ret[VWA_FBDIAG_PIDS];/* ksceKernelGetProcessInfo(pids[i]): >= 0 the process exists */
  int ppid[VWA_FBDIAG_PIDS];
  unsigned int nent;
  VwaFbDiagEnt ent[VWA_FBDIAG_ENTS];
  /* (API 9) ksceKernelGetProcessStatus(pids[i]): the return code and the status bits (0 if it failed). An app the
   * system auto-suspends (no input for ~2 min) keeps its process, frozen, while AppMgr stops listing it. */
  int pstatus_ret[VWA_FBDIAG_PIDS];
  int pstatus[VWA_FBDIAG_PIDS];
} VwaFbDiag;

/* Syscalls exported by vwagent.skprx (library vwagent_user). All return <0 on error. */
int vwaKApiVersion(void);
/* Describe the framebuffer currently on screen. */
int vwaKFbInfo(VwaFbInfo *info);
/* Copy rows [y0, y0+rows) of the on-screen framebuffer, tightly packed (width*4 bytes per row),
 * into dst. Returns bytes written. Fails if the current width differs from expect_width. */
int vwaKFbRead(unsigned int y0_rows, unsigned int expect_width, void *dst, unsigned int dst_size);
/* (syscalls get only 4 register arguments: y0 is the low 16 bits of y0_rows, rows the high 16) */
#define VWA_Y0_ROWS(y0, rows) (((y0) & 0xFFFF) | ((rows) << 16))
/* (API 7) Copy the region of req (cols*4 bytes per row, tightly packed) into dst. With VWA_FB_EXPECT the
 * read fails with VWA_KERR_CHANGED, copying nothing, unless the framebuffer on screen has the expected owner
 * pid, width, height, pitch and format. `used` (may be NULL) receives the framebuffer that was read
 * (including base and vblankcount, which tell whether the owner flipped buffers between two reads).
 * Returns the bytes written; a short count never happens (the request is rejected instead). */
int vwaKFbReadEx(const VwaFbReq *req, void *dst, unsigned int dst_size, VwaFbInfo *used);
/* Hold `buttons` (SCE_CTRL_* mask) for every process reading the pad, for `ms` milliseconds.
 * buttons == 0 releases at once. Installs the SceCtrl hooks on first use. */
int vwaKSetButtons(unsigned int buttons, unsigned int ms);
/* Diagnostics, 7 words: ctrl hooks installed (bitmask), number of ctrl hooks, injected mask,
 * last capture errors (direct copy probe, user map, row copy, copy to caller). */
int vwaKCtrlStatus(unsigned int *out7);
/* Synthetic touch on panel (port_hold & 0xFF: 0 front, 1 back): move from xy0 to xy1 (x | y << 16,
 * panel units, front is 1920x1088) over move_ms (low 16 bits of move_pre), after resting pre_ms
 * (move_pre >> 16) on xy0, stay hold_ms ((port_hold >> 8) & 0xFFFF), then lift.
 * port_hold == 0xFFFFFFFF lifts at once. Bit 30 (VWA_TOUCH_ALLOW_UNVALIDATED) allows the driver
 * callback with a SceTouch other than VWA_SCETOUCH_NID_VALIDATED (otherwise VWA_KERR_UNVALIDATED).
 * Installs the SceTouch hooks on first use; returns their mask (>0), or <0. */
int vwaKTouch(unsigned int port_hold, unsigned int xy0, unsigned int xy1, unsigned int move_pre);
#define VWA_TOUCH_ALLOW_UNVALIDATED (1u << 30)
/* (API 7) Expire the current gesture if it is over (64-bit clock; the driver callback also expires it on
 * the 32-bit clock). Called every 2 s by the plugin so a gesture can never come back after the 32-bit
 * microsecond clock wraps (~71 min), even if no touch sample was taken in between.
 * Returns 1 if a gesture was expired, 0 otherwise. */
int vwaKTouchSweep(void);
/* Touch diagnostics, 15 words: hooks installed (bitmask), calls per hook [8], calls that returned
 * data (ret > 0), reports written at user level, last ret seen, driver callback registered (1/0),
 * driver callback calls, samples injected by the driver callback. */
int vwaKTouchStatus(unsigned int *out15);
/* Touch recorder (front panel): arm != 0 clears and starts it, 0 stops it; returns entries so far
 * or VWA_KERR_BUSY (then it is stopped and nothing was cleared).
 * Records calls where a finger is down in the newest sample or a gesture is being injected. */
int vwaKTouchRec(unsigned int arm);
#define VWA_TOUCHREC_ENTRY 368   /* u32 now, n, injecting, 0; u32 ts[16]; first sample[144], newest[144] */
#define VWA_TOUCHREC_MAX   64
/* Copies the complete entries to dst; returns how many, or an error (< 0). */
int vwaKTouchRecGet(void *dst, unsigned int size);
/* (API 7) Kernel module identity, firmware and touch state. */
int vwaKInfo(VwaKInfo *out);
/* (API 8) Fill d (d->size, d->npids and d->pids set by the caller). Reads only. */
int vwaKFbDiag(VwaFbDiag *d);
/* (API 9) End an app process that AppMgr no longer lists (an auto-suspended app: sceAppMgrDestroy* cannot reach
 * it). Refuses the kernel, SceShell and processes that do not exist. ksceAppMgrKillProcess. */
int vwaKKillProcess(int pid);

#endif

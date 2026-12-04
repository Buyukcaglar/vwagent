/* vwagent: interface between the kernel module (vwagent.skprx) and the SceShell plugin (vwagent.suprx). */
#ifndef VWAGENT_H
#define VWAGENT_H

#define VWA_VERSION_STR "0.3.0"
#define VWA_KERNEL_API  6

typedef struct VwaFbInfo {
  unsigned int size;     /* sizeof(VwaFbInfo), set by the caller */
  int pid;               /* process that owns the displayed framebuffer */
  unsigned int width, height, pitch, pixelformat;
  unsigned int vblankcount;
  unsigned int head;
} VwaFbInfo;

/* Syscalls exported by vwagent.skprx (library vwagent_user). All return <0 on error. */
int vwaKApiVersion(void);
/* Describe the framebuffer currently on screen. */
int vwaKFbInfo(VwaFbInfo *info);
/* Copy rows [y0, y0+rows) of the on-screen framebuffer, tightly packed (width*4 bytes per row),
 * into dst. Returns bytes written. Fails if the current width differs from expect_width. */
int vwaKFbRead(unsigned int y0_rows, unsigned int expect_width, void *dst, unsigned int dst_size);
/* (syscalls get only 4 register arguments: y0 is the low 16 bits of y0_rows, rows the high 16) */
#define VWA_Y0_ROWS(y0, rows) (((y0) & 0xFFFF) | ((rows) << 16))
/* Hold `buttons` (SCE_CTRL_* mask) for every process reading the pad, for `ms` milliseconds.
 * buttons == 0 releases at once. Installs the SceCtrl hooks on first use. */
int vwaKSetButtons(unsigned int buttons, unsigned int ms);
/* Diagnostics, 7 words: ctrl hooks installed (bitmask), number of ctrl hooks, injected mask,
 * last capture errors (direct copy probe, user map, row copy, copy to caller). */
int vwaKCtrlStatus(unsigned int *out7);
/* Synthetic touch on panel (port_hold & 0xFF: 0 front, 1 back): move from xy0 to xy1 (x | y << 16,
 * panel units, front is 1920x1088) over move_ms (low 16 bits of move_pre), after resting pre_ms
 * (move_pre >> 16) on xy0, stay hold_ms (port_hold >> 8), then lift.
 * port_hold == 0xFFFFFFFF lifts at once. Installs the SceTouch hooks on first use; returns their mask. */
int vwaKTouch(unsigned int port_hold, unsigned int xy0, unsigned int xy1, unsigned int move_pre);
/* Touch diagnostics, 15 words: hooks installed (bitmask), calls per hook [8], calls that returned
 * data (ret > 0), reports written at user level, last ret seen, driver callback registered (1/0),
 * driver callback calls, samples injected by the driver callback. */
int vwaKTouchStatus(unsigned int *out15);
/* Touch recorder (front panel): arm != 0 clears and starts it, 0 stops it; returns entries so far.
 * Records calls where a finger is down in the newest sample or a gesture is being injected. */
int vwaKTouchRec(unsigned int arm);
#define VWA_TOUCHREC_ENTRY 368   /* u32 now, n, injecting, 0; u32 ts[16]; first sample[144], newest[144] */
#define VWA_TOUCHREC_MAX   64
/* Copies the entries to dst; returns how many. */
int vwaKTouchRecGet(void *dst, unsigned int size);

#endif

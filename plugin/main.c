/*
 * vwagent.suprx: remote test agent, loaded into SceShell (*main in ur0:tai/config.txt).
 *
 * Servers: FTP on 1338, commands on 1339 (see README.md).
 *
 * Start-up safety (a SceShell plugin that crashes at start can make the console unusable):
 *   - module_start only creates a thread; everything happens 3 s later on that thread.
 *   - Stays dormant (no servers) if:
 *       * L and R are held while the LiveArea comes up,
 *       * ux0:data/vwagent/disabled exists ("disable" command, or create it by hand),
 *       * 3 starts in a row did not stay up 60 s (counter ux0:data/vwagent/starts; delete it
 *         or set it to 0 to retry).
 */
#include "util.h"
#include "agent.h"
#include "../common/vwagent.h"
#include <psp2/ctrl.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

/* Power policy (0.3.0). Several clients share the console, so there is no global "screen on" switch any
 * more (0.2.x clients read the mode, set 2 and restored what they had read; interleaved sessions left it
 * at 2 = screen never off, or 0 = the console suspends and drops off the network).
 *   - Base mode 1 (default, every boot): auto-suspend is cancelled, the screen still dims and turns off,
 *     the network stays up. Base mode 0 only with "keepawake 0 force", never saved: back to 1 at boot.
 *   - Screen-on leases ("screen hold SECONDS"): the screen stays on until the latest lease expires.
 *     Leases only extend, nobody can cancel another client's. Legacy "keepawake 2" takes a 600 s lease,
 *     and any command while a lease runs extends it to at least 120 s from then. */
static volatile int keepawake_mode = 1;
static volatile unsigned long long screen_until;   /* now_us() deadline of the screen-on lease, 0 = none */
static volatile unsigned long long last_activity;
static int kernel_ok;

#define LEGACY_HOLD_S   600
#define ACTIVITY_HOLD_S 120
#define MAX_HOLD_S      3600

/* 0.2.1 called scePowerRequestDisplayOn() + a DEFAULT power tick here on every client command; the
 * console crashed twice in the first minute after boot with that build (SceShell starting PKGj on
 * its own, then a hard power-off). Waking the display is only done by "screen on" / "screen hold". */
void agent_touch(void) {
  unsigned long long t = now_us();
  last_activity = t;
  if (screen_until > t && screen_until < t + ACTIVITY_HOLD_S * 1000000ULL)
    screen_until = t + ACTIVITY_HOLD_S * 1000000ULL;
}
int agent_keepawake(void) { return keepawake_mode; }
int agent_set_keepawake(int mode, int force) {
  if (mode == 2) { agent_screen_hold(LEGACY_HOLD_S); return 0; }
  if (mode == 1) { if (keepawake_mode != 1) alog("keepawake -> 1"); keepawake_mode = 1; return 0; }
  if (mode == 0 && force) { alog("keepawake -> 0 (forced, until reboot)"); keepawake_mode = 0; return 0; }
  return -1;
}
int agent_screen_hold(int seconds) {
  if (seconds < 0) seconds = 0;
  if (seconds > MAX_HOLD_S) seconds = MAX_HOLD_S;
  unsigned long long t = now_us(), until = t + (unsigned long long)seconds * 1000000ULL;
  if (until > screen_until) screen_until = until;
  if (seconds > 0) {
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
    scePowerRequestDisplayOn();
  }
  return agent_screen_hold_left();
}
int agent_screen_hold_left(void) {
  unsigned long long t = now_us(), u = screen_until;
  return u > t ? (int)((u - t + 999999) / 1000000) : 0;
}
int agent_kernel_ok(void) { return kernel_ok; }

static int keepawake_thread(SceSize args, void *argp) {
  for (;;) {
    int held = screen_until > now_us();
    if (keepawake_mode >= 1 || held) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
    if (held) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
    sceKernelDelayThread(2 * 1000 * 1000);
  }
  return 0;
}

static int main_thread(SceSize args, void *argp) {
  sceKernelDelayThread(3 * 1000 * 1000);
  log_init();
  alog("---- boot ----");
  alog("vwagent %s starting in pid 0x%x", VWA_VERSION_STR, sceKernelGetProcessId());

  SceCtrlData pad;
  memset(&pad, 0, sizeof(pad));
  sceCtrlPeekBufferPositive(0, &pad, 1);
  if ((pad.buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) == (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) {
    alog("dormant: L+R held at start");
    return sceKernelExitDeleteThread(0);
  }
  if (flag_exists("disabled")) {
    alog("dormant: %s/disabled exists", VWA_DIR);
    return sceKernelExitDeleteThread(0);
  }
  int starts = flag_read_int("starts", 0);
  if (starts >= 3) {
    alog("dormant: %d starts in a row did not last 60 s; set %s/starts to 0 to retry", starts, VWA_DIR);
    return sceKernelExitDeleteThread(0);
  }
  flag_write_int("starts", starts + 1);

  int kv = vwaKApiVersion();
  kernel_ok = kv == VWA_KERNEL_API;
  alog("kernel module api %d (%s)", kv, kernel_ok ? "ok" : "MISMATCH: screenshot/input off");
  keepawake_mode = 1;                       /* 0.2.x saved the mode here; it is no longer read */
  if (flag_exists("keepawake")) flag_remove("keepawake");
  spawn("vwa_awake", keepawake_thread, NULL, 0x1000);   /* first: before anything that can wait */

  net_start();
  spawn("vwa_ftp", ftp_server, NULL, 0x2000);
  spawn("vwa_cmd", cmd_server, NULL, 0x2000);

  sceKernelDelayThread(60 * 1000 * 1000);
  flag_write_int("starts", 0);
  alog("healthy after 60 s");
  return sceKernelExitDeleteThread(0);
}

int _start(SceSize args, void *argp) __attribute__((weak, alias("module_start")));
int module_start(SceSize args, void *argp) {
  SceUID t = sceKernelCreateThread("vwa_main", main_thread, 0x10000100, 0x4000, 0, 0, NULL);
  if (t >= 0) sceKernelStartThread(t, 0, NULL);
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
  return SCE_KERNEL_STOP_SUCCESS;
}

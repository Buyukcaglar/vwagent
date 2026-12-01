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

static volatile int keepawake_mode = 1;
static volatile unsigned long long last_activity;
static int kernel_ok;

/* Any client activity: make sure the display is on (the shell does not start apps and the framebuffer
 * does not update while it is off) and restart the idle timers. At most once a second. */
/* 0.2.1 called scePowerRequestDisplayOn() + a DEFAULT power tick here on every client command; the
 * console crashed twice in the first minute after boot with that build (SceShell starting PKGj on
 * its own, then a hard power-off). Waking the display is now only done by the explicit "screen on"
 * command. */
void agent_touch(void) { last_activity = now_us(); }
int agent_keepawake(void) { return keepawake_mode; }
void agent_set_keepawake(int mode) {
  if (mode < 0 || mode > 2) return;
  keepawake_mode = mode;
  flag_write_int("keepawake", mode);
  alog("keepawake -> %d", mode);
}
int agent_kernel_ok(void) { return kernel_ok; }

static int keepawake_thread(SceSize args, void *argp) {
  for (;;) {
    int m = keepawake_mode;
    if (m >= 1) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
    if (m >= 2) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
    sceKernelDelayThread(4 * 1000 * 1000);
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
  keepawake_mode = flag_read_int("keepawake", 1);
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

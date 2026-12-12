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
 *       * 3 starts in a row did not become healthy (counter ux0:data/vwagent/starts; delete it
 *         or set it to 0 to retry). Healthy = network initialised, both listeners up, all threads
 *         started, and 60 s without a crash.
 *   - Access-control recovery (README "Access control"): L + R + Triangle held at start, or a file
 *     ux0:data/vwagent/auth_reset, moves the credential store aside: the agent starts in legacy mode
 *     (open, as 0.3.0). Both need someone at the console.
 *   - The kernel module and the A/B loader are linked weakly: without them the servers still start,
 *     with screenshots and input off.
 *   - module_stop refuses: the worker threads run for the life of SceShell and cannot be joined safely.
 */
#include "util.h"
#include "agent.h"
#include "../common/vwaldr.h"
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/rng.h>
#include <psp2/power.h>
#include <psp2/net/netctl.h>
#include <taihen.h>

Lease g_lease;
Keepawake g_keep = {1};
ReqTab g_rt;
Owner g_own;
AuthStore g_auth;
AuthStore g_auth_scratch;
Health g_health;
Stats g_stats;
VwaKInfo g_kinfo;
char g_boot_id[17];
int g_allow_unvalidated;
int g_auth_state;
static int kernel_ok;

int agent_kernel_ok(void) { return kernel_ok; }
uint64_t agent_now(void) { return now_us(); }

/* 0.2.1 called scePowerRequestDisplayOn() + a DEFAULT power tick here on every client command; the
 * console crashed twice in the first minute after boot with that build. Waking the display is only done
 * by "screen on" / "screen hold". */
void agent_touch(void) { lease_activity(&g_lease, now_us()); }

int agent_random_hex(char *out, int nbytes) {
  uint8_t b[32];
  if (nbytes > (int)sizeof(b)) return -1;
  if (sceKernelGetRandomNumber(b, nbytes) < 0) return -1;
  hex_encode(b, nbytes, out);
  memset(b, 0, sizeof(b));
  return 0;
}

void stats_add(uint64_t *field, uint64_t v) {
  vwa_lock(&g_stats.m);
  *field += v;
  vwa_unlock(&g_stats.m);
}

uint64_t thread_clocks(SceUID thid) {
  SceKernelThreadInfo ti;
  memset(&ti, 0, sizeof(ti));
  ti.size = sizeof(ti);
  if (thid < 0 || sceKernelGetThreadInfo(thid, &ti) < 0) return 0;
  return (uint64_t)ti.runClocks;
}

/* ---- credential store ---- */
static char auth_text[4096];
static void auth_load(void) {
  file_recover_new(AUTH_FILE);
  int n = file_read_all(AUTH_FILE, auth_text, sizeof(auth_text));
  if (n == -1) {
    /* "No store" means legacy only if the agent's directory on ux0: is there and readable (log_init made it
     * at start). Without it (memory card missing, ux0 not mounted, card error) a store may well exist and
     * simply cannot be seen: fail closed to observe-only instead of granting every scope. Mutations, pairing
     * and maintenance then need the card back and a reboot (or the console: L+R+Triangle). */
    SceUID d = sceIoDopen(VWA_DIR);
    if (d >= 0) {
      sceIoDclose(d);
      g_auth_state = 0;
      alog("access: legacy (no credential store): every client has every scope");
      return;
    }
    g_auth.anon = SC_OBSERVE;
    g_auth_state = -2;
    alog("access: %s not readable (0x%08x; memory card missing?): failing closed to observe-only", VWA_DIR, d);
    return;
  }
  if (n < 0 || auth_parse(&g_auth, auth_text, n) < 0) {
    /* fail closed: a store exists but cannot be used. Recovery needs the console (README). */
    g_auth.anon = 0;
    g_auth_state = -1;
    alog("access: credential store unreadable or malformed (%d): failing closed; recover with L+R+Triangle", n);
    return;
  }
  g_auth_state = 1;
  char sc[40];
  scopes_str(g_auth.anon, sc, sizeof(sc));
  alog("access: %d credentials, unauthenticated scopes: %s", auth_count(&g_auth, 0), sc);
}

int auth_store_commit(const char *text, int len) {
  /* 0777 like every other directory the agent makes: on the Vita the owner bits (0700) are the system class,
   * which a user process cannot request, and the mkdir failed (hardware, 2026-12-06: pairing gave E_SAVE
   * 0x80010002 because ux0:data/vwagent/auth was never created). Access is enforced by the FTP path policy. */
  int m = sceIoMkdir(AUTH_DIR, 0777);
  if (m < 0 && m != (int)0x80010011) return m;   /* 0x80010011: already exists */
  int r = file_write_safe(AUTH_FILE, text, len);
  if (r < 0) return r;
  if (auth_parse(&g_auth, text, len) < 0) return -10;
  g_auth_state = 1;
  return 0;
}

static void auth_reset(const char *why) {
  char moved[96];
  SceIoStat st;
  for (int i = 1; i < 100; i++) {
    snprintf(moved, sizeof(moved), VWA_DIR "/auth.reset%d", i);
    if (sceIoGetstat(moved, &st) < 0) break;
  }
  int r = sceIoRename(AUTH_DIR, moved);
  alog("access: reset by %s: %s moved to %s (0x%08x); legacy mode until a new store is made", why, AUTH_DIR, moved, r);
}

/* ---- keep-awake and housekeeping ---- */
/* Wi-Fi watch (2026-12-12). After a reboot left alone, the console goes dark a few seconds into boot, before
 * this thread exists: screen off and Wi-Fi down, unreachable until someone presses PS. Its threads and clock
 * keep running (awake_ticks matched uptime over a 13-minute "sleep"), so it is not a system suspend. When
 * Wi-Fi has been down for NET_WAKE_AFTER_US, ask for the display (what the PS press does), at most every
 * NET_WAKE_EVERY_US, and log it. A tick that comes TICK_GAP_US late is logged too: that would mean a real
 * suspend, which this cannot undo. */
#define NET_WAKE_AFTER_US (4ull * 1000 * 1000)
#define NET_WAKE_EVERY_US (30ull * 1000 * 1000)
#define TICK_GAP_US (10ull * 1000 * 1000)
/* For the first BOOT_HOLD_US of uptime the screen is held on too, so the shell does not start that
 * standby while nobody has touched the console yet. The urge comes only in the first moments after boot:
 * with a 300 s hold, Wi-Fi stayed up for good afterwards. When the hold ends, or SCREEN_OFF_AFTER_US after
 * a wake has brought Wi-Fi back, the agent turns the display off itself (as "screen off" does, which keeps
 * the network): a screen left on through long tests burns in. Not while a client holds the screen. */
#define BOOT_HOLD_US (90ull * 1000 * 1000)
#define SCREEN_OFF_AFTER_US (30ull * 1000 * 1000)
static uint64_t woke_at;   /* when net_watch last turned the display on; 0 = not pending */

static void display_off(const char *why, uint64_t now) {
  if (lease_active(&g_lease, now)) { alog("awake: %s, screen held by a client: display stays on", why); return; }
  alog("awake: %s: display off -> 0x%08x", why, scePowerRequestDisplayOff());
}

/* SceNetCtl is not imported: SceShell need not have it loaded when taiHEN loads this plugin (a hard
 * import kept the 787972f build from loading at all, and a weak stub does not fit the module layout).
 * sceNetCtlInetGetState is looked up at run time through taiHEN instead (SceLibNetCtl, library
 * SceNetCtl 0xC6083AE1, NID 0x6D26AC68 in vita-headers db/360). */
static int (*p_inet_get_state)(int *state);
static int netctl_resolved(void) {
  if (!p_inet_get_state) {
    uintptr_t f = 0;
    if (taiGetModuleExportFunc("SceLibNetCtl", 0xC6083AE1, 0x6D26AC68, &f) >= 0 && f) p_inet_get_state = (int (*)(int *))f;
  }
  return p_inet_get_state != NULL;
}

static void net_watch(uint64_t now) {
  static uint64_t down_since, last_wake;
  static int last = -1000, unresolved_logged;
  if (!netctl_resolved()) {
    if (!unresolved_logged) { unresolved_logged = 1; alog("net: SceNetCtl not found yet, Wi-Fi watch waits"); }
    g_stats.net_state = -1;
    return;
  }
  int st = 0, r = p_inet_get_state(&st);
  if (r < 0) st = r;
  g_stats.net_state = st;
  if (st == SCE_NETCTL_STATE_CONNECTED && woke_at && now - down_since >= SCREEN_OFF_AFTER_US) {
    woke_at = 0;
    display_off("Wi-Fi back after a wake", now);
  }
  if (st != last) {
    alog("net: state %d -> %d", last, st);
    if (last == SCE_NETCTL_STATE_CONNECTED) __atomic_add_fetch(&g_stats.net_drops, 1, __ATOMIC_RELAXED);
    last = st;
    down_since = now;
  }
  if (st == SCE_NETCTL_STATE_CONNECTED || __atomic_load_n(&g_keep.mode, __ATOMIC_RELAXED) < 1) return;
  if (now - down_since < NET_WAKE_AFTER_US || (last_wake && now - last_wake < NET_WAKE_EVERY_US)) return;
  last_wake = woke_at = now;
  sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
  int w = scePowerRequestDisplayOn();
  __atomic_add_fetch(&g_stats.net_wakes, 1, __ATOMIC_RELAXED);
  alog("net: down %llu s (state %d): display on -> 0x%08x", (now - down_since) / 1000000, st, w);
}

static int keepawake_thread(SceSize args, void *argp) {
  uint64_t prev = 0;
  int boot_hold = 1;
  alog("awake: boot hold %llu s, display on -> 0x%08x", BOOT_HOLD_US / 1000000,
       (sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF), scePowerRequestDisplayOn()));
  for (;;) {
    uint64_t now = now_us();
    if (boot_hold && now >= BOOT_HOLD_US) { boot_hold = 0; display_off("boot hold over", now); }
    if (boot_hold) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
    if (prev && now - prev > TICK_GAP_US) {
      __atomic_add_fetch(&g_stats.tick_gaps, 1, __ATOMIC_RELAXED);
      alog("awake: tick %llu ms late (suspended?)", (now - prev) / 1000 - 2000);
    }
    prev = now;
    net_watch(now);
    int held = lease_active(&g_lease, now);
    if (__atomic_load_n(&g_keep.mode, __ATOMIC_RELAXED) >= 1 || held) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
    if (held) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
    /* Expire finished gestures/holds on the 64-bit clock (common/gesture.h): one can never come back when
     * the kernel's 32-bit microsecond clock wraps, even if no touch sample was taken meanwhile. */
    if (kernel_ok && vwaKTouchSweep() > 0) __atomic_add_fetch(&g_stats.touch_sweeps, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_stats.awake_ticks, 1, __ATOMIC_RELAXED);
    sceKernelDelayThread(2 * 1000 * 1000);
  }
  return 0;
}

static int main_thread(SceSize args, void *argp) {
  sceKernelDelayThread(3 * 1000 * 1000);
  log_init();
  alog("---- boot ----");
  alog("vwagent %s (%s) starting in pid 0x%x", VWA_VERSION_STR, VWA_BUILD_ID, sceKernelGetProcessId());
  g_stats.thid_main = sceKernelGetThreadId();
  vwa_mutex_init(&g_stats.m, "vwa_stats");

  SceCtrlData pad;
  memset(&pad, 0, sizeof(pad));
  sceCtrlPeekBufferPositive(0, &pad, 1);
  unsigned int lr = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER;
  if ((pad.buttons & (lr | SCE_CTRL_TRIANGLE)) == (lr | SCE_CTRL_TRIANGLE)) auth_reset("L+R+Triangle at start");
  else if ((pad.buttons & lr) == lr) {
    alog("dormant: L+R held at start");
    return sceKernelExitDeleteThread(0);
  }
  if (flag_exists("auth_reset")) { auth_reset("ux0:data/vwagent/auth_reset"); flag_remove("auth_reset"); }
  if (flag_exists("disabled")) {
    alog("dormant: %s/disabled exists", VWA_DIR);
    return sceKernelExitDeleteThread(0);
  }
  int starts = flag_read_int("starts", 0);
  if (starts >= 3) {
    alog("dormant: %d starts in a row did not become healthy; set %s/starts to 0 to retry", starts, VWA_DIR);
    return sceKernelExitDeleteThread(0);
  }
  flag_write_int("starts", starts + 1);

  int kv = vwaKApiVersion();            /* weak import: an error code without the kernel module */
  kernel_ok = kv == VWA_KERNEL_API;
  memset(&g_kinfo, 0, sizeof(g_kinfo));
  g_kinfo.size = sizeof(g_kinfo);
  if (kernel_ok && vwaKInfo(&g_kinfo) < 0) memset(&g_kinfo, 0, sizeof(g_kinfo));
  alog("kernel module api %d (%s), build %s, fw 0x%08x (reported), SceTouch NID 0x%08x (%s)", kv,
       kernel_ok ? "ok" : "MISMATCH or missing: screenshot/input off", kernel_ok ? g_kinfo.build : "-", g_kinfo.fw,
       g_kinfo.scetouch_nid, g_kinfo.fw_validated ? "validated" : "NOT validated: touch off");
  g_allow_unvalidated = flag_exists("allow_unvalidated");
  if (g_allow_unvalidated) alog("allow_unvalidated present: touch injection allowed with this SceTouch build");
  VwaLdrInfo li;
  memset(&li, 0, sizeof(li));
  li.size = sizeof(li);
  if (vwaLdrInfo(&li) >= 0 && li.version)
    alog("loader v%u: booted slot %c (active %c, pending %c, reason %d, load 0x%08x, sync %d)", li.version,
         li.booted ? li.booted : '-', li.active, li.pending, li.reason, li.load_ret, li.sync_ret);

  if (agent_random_hex(g_boot_id, 8) < 0) snprintf(g_boot_id, sizeof(g_boot_id), "%016llx", now_us());
  g_keep.mode = 1;                      /* never saved: back to 1 at every boot */
  if (flag_exists("keepawake")) flag_remove("keepawake");   /* 0.2.x saved the mode here */
  lease_init(&g_lease);
  rt_init(&g_rt);
  own_init(&g_own);
  auth_init(&g_auth);
  auth_init(&g_auth_scratch);   /* once: auth_init creates kernel objects */
  auth_load();
  __atomic_store_n(&g_health.ready, 1, __ATOMIC_RELEASE);

  int ok = 1;
  g_stats.thid_awake = spawn("vwa_awake", keepawake_thread, NULL, 0x1000);   /* first: before anything that can wait */
  if (g_stats.thid_awake < 0) { ok = 0; alog("spawn vwa_awake 0x%08x", g_stats.thid_awake); }
  g_health.net_ret = net_start();
  g_stats.thid_ftp = spawn("vwa_ftp", ftp_server, NULL, 0x2000);
  if (g_stats.thid_ftp < 0) { ok = 0; alog("spawn vwa_ftp 0x%08x", g_stats.thid_ftp); }
  g_stats.thid_cmd = spawn("vwa_cmd", cmd_server, NULL, 0x2000);
  if (g_stats.thid_cmd < 0) { ok = 0; alog("spawn vwa_cmd 0x%08x", g_stats.thid_cmd); }
  g_health.threads_ok = ok;

  sceKernelDelayThread(60 * 1000 * 1000);
  int logged = 0;
  for (;;) {
    int healthy = g_health.threads_ok && g_health.net_ret >= 0 && g_health.ftp_listening && g_health.cmd_listening;
    if (healthy) break;
    if (!logged) {
      alog("not healthy yet: threads %d net 0x%08x ftp %d (0x%08x) cmd %d (0x%08x); the start counter stays at %d",
           g_health.threads_ok, g_health.net_ret, g_health.ftp_listening, g_health.ftp_listen_err, g_health.cmd_listening,
           g_health.cmd_listen_err, starts + 1);
      logged = 1;
    }
    if (!g_health.threads_ok) return sceKernelExitDeleteThread(0);   /* cannot get better */
    sceKernelDelayThread(5 * 1000 * 1000);
  }
  flag_write_int("starts", 0);
  g_health.healthy = 1;
  alog("healthy (listeners up, 60 s without a crash)");
  return sceKernelExitDeleteThread(0);
}

int _start(SceSize args, void *argp) __attribute__((weak, alias("module_start")));
int module_start(SceSize args, void *argp) {
  SceUID t = sceKernelCreateThread("vwa_main", main_thread, 0x10000100, 0x4000, 0, 0, NULL);
  if (t >= 0) sceKernelStartThread(t, 0, NULL);
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
  /* The server and session threads run this module's code until SceShell exits; they block in accept/recv
   * and cannot be stopped and joined safely. Unloading would leave them running freed code, so refuse. */
  return SCE_KERNEL_STOP_CANCEL;
}

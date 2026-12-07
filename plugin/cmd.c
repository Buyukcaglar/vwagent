/*
 * Command server: one text command per line, one reply line per command.
 *   success: "OK <text or JSON>"      failure: "ERR <message>" (new errors: "ERR E_<CODE> <text>")
 *   binary:  "OK <nbytes> <JSON>" followed by exactly nbytes of payload (screenshot, capture, touchrec get);
 *            "capture" then sends one more line: "END {json}" or "END ERR <code> ..." (see README)
 * Request ids, scopes, ownership and deduplication are applied by dispatch.c before a handler runs.
 * See README.md for the command list.
 */
#include "util.h"
#include "agent.h"
#include "../common/vwaldr.h"
#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/devctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/power.h>
#include <psp2/kernel/rng.h>

_Static_assert(SCE_CTRL_CROSS == 0x4000 && SCE_CTRL_PSBUTTON == 0x10000 && SCE_CTRL_POWER == 0x40000000 &&
               SCE_CTRL_L1 == 0x400 && SCE_CTRL_VOLDOWN == 0x200000, "proto.c button table matches psp2/ctrl.h");

#define MAX_SESSIONS 6   /* several host sessions share the console; each costs a 24 KiB stack in SceShell */
static volatile int sessions;
int cmd_sessions(void) { return sessions; }

/* ---------------- helpers ---------------- */
static int sess_send(Sess *s, const void *buf, int len) { return send_all(s->sock, buf, (unsigned)len) < 0 ? -1 : len; }

/* "OK <json>" from a JBuf; an overflowing reply is an explicit error, never a truncated JSON */
static void reply_json(Sess *s, JBuf *j) {
  if (j->overflow) { sess_reply(s, "ERR E_INTERNAL reply too large"); return; }
  if (j->len < SESS_REPLY - 8) { sess_reply(s, "OK %s", j->p); return; }
  /* long replies are sent directly (never recorded: only short mutation replies are) */
  str_copy(s->reply, "OK (long reply)", sizeof(s->reply));
  s->replied = 1;
  if (sess_send_raw(s, "OK ", 3) < 0) return;
  if (sess_send_raw(s, j->p, j->len) < 0) return;
  sess_send_raw(s, "\n", 1);
}

/* App processes AppMgr listed recently (newest first) and their titles. AppMgr stops listing an app that crashed
 * (until its dialog is dismissed) or that the system auto-suspended (no input for ~2 min; the process stays,
 * frozen), so the pids it listed before are the only handle on such a process. A spinlock: sections are short. */
typedef struct { int pid; char tid[16]; } SeenApp;
static SeenApp g_seen[VWA_FBDIAG_PIDS];
static volatile char g_seen_lock;

static void seen_lock(void) { while (__atomic_test_and_set(&g_seen_lock, __ATOMIC_ACQUIRE)) sceKernelDelayThread(50); }
static void seen_unlock(void) { __atomic_clear(&g_seen_lock, __ATOMIC_RELEASE); }

static void seen_app(int pid, const char *tid) {
  if (pid <= 0) return;
  seen_lock();
  int i = 0;
  while (i < VWA_FBDIAG_PIDS - 1 && g_seen[i].pid != pid) i++;
  for (; i > 0; i--) g_seen[i] = g_seen[i - 1];
  g_seen[0].pid = pid;
  str_copy(g_seen[0].tid, tid, sizeof(g_seen[0].tid));
  seen_unlock();
}

static int seen_snapshot(SeenApp *out) {
  int n = 0;
  seen_lock();
  for (int i = 0; i < VWA_FBDIAG_PIDS; i++) if (g_seen[i].pid > 0) out[n++] = g_seen[i];
  seen_unlock();
  return n;
}

static void titleid_of_pid(SceUID pid, char *out, int cap);

/* Apps whose process still exists although AppMgr no longer lists them, other than the one holding the app layer
 * (that one crashed and waits on its dialog): auto-suspended apps. sceAppMgrDestroy* cannot reach them and their
 * files stay open. only_tid: just that title (NULL: all). Needs kernel API 9 (process status) for the list to be
 * trusted; returns the count, or 0 without it. */
typedef struct { int pid, status; char tid[16]; } HiddenApp;
static int hidden_apps(const char *only_tid, HiddenApp *out) {
  if (!agent_kernel_ok() || g_kinfo.api < 9) return 0;
  SeenApp seen[VWA_FBDIAG_PIDS];
  int ns = seen_snapshot(seen);
  SceInt32 ids[16];
  int cnt = sceAppMgrGetRunningAppIdListForShell(ids, 16);
  VwaFbDiag d;
  memset(&d, 0, sizeof(d));
  d.size = sizeof(d);
  SeenApp cand[VWA_FBDIAG_PIDS];
  for (int k = 0; k < ns; k++) {
    int listed = 0;
    for (int i = 0; i < cnt && i < 16; i++) if (sceAppMgrGetProcessIdByAppIdForShell(ids[i]) == seen[k].pid) listed = 1;
    if (listed || (only_tid && strcmp(seen[k].tid, only_tid))) continue;
    cand[d.npids] = seen[k];
    d.pids[d.npids++] = seen[k].pid;
  }
  if (!d.npids || vwaKFbDiag(&d) < 0) return 0;
  int layer = 0, n = 0;
  for (unsigned int i = 0; i < d.nent && i < VWA_FBDIAG_ENTS; i++)
    if (d.ent[i].req_pid == -1 && d.ent[i].index == 0 && d.ent[i].ret >= 0 && d.ent[i].base) layer = d.ent[i].pid;
  for (unsigned int i = 0; i < d.npids; i++) {
    if (d.proc_ret[i] < 0 || d.pids[i] == layer || d.pids[i] == d.shell_pid) continue;
    out[n].pid = d.pids[i];
    out[n].status = d.pstatus[i];
    str_copy(out[n].tid, cand[i].tid, sizeof(out[n].tid));
    n++;
  }
  return n;
}

static void titleid_of_pid(SceUID pid, char *out, int cap) {
  char name[32] = {0};
  if (pid == sceKernelGetProcessId()) { str_copy(out, "main", cap); return; }
  if (pid > 0 && sceAppMgrGetNameById(pid, name) >= 0 && name[0]) str_copy(out, name, cap);
  else snprintf(out, cap, "pid:0x%x", pid);
}

static int fb_info(VwaFbInfo *fi) {
  if (!agent_kernel_ok()) return -1;
  memset(fi, 0, sizeof(*fi));
  fi->size = sizeof(*fi);
  return vwaKFbInfo(fi);
}

static int touch_enabled(void) { return agent_kernel_ok() && (g_kinfo.fw_validated || g_allow_unvalidated); }

static void caps_json(JBuf *j) {
  int k = agent_kernel_ok(), fwv = g_kinfo.fw_validated;
  VwaLdrInfo li;
  memset(&li, 0, sizeof(li));
  li.size = sizeof(li);
  int ldr = vwaLdrInfo(&li) >= 0 && li.version;
  jb_add(j, "{\"capture\":{\"v\":2,\"enabled\":%s,\"roi\":true,\"step\":true,\"consistency\":\"owner+geometry\",\"validated\":%s},",
         k ? "true" : "false", fwv ? "true" : "false");
  jb_add(j, "\"input\":{\"buttons\":%s,\"validated\":%s},", k ? "true" : "false", fwv ? "true" : "false");
  jb_add(j, "\"touch\":{\"enabled\":%s,\"validated\":%s,\"override\":%s,\"driver_cb\":%d,\"remote_play\":\"unsupported\"},",
         touch_enabled() ? "true" : "false", fwv ? "true" : "false", g_allow_unvalidated ? "true" : "false", g_kinfo.touch_cb);
  jb_add(j, "\"tracing\":{\"touchrec\":%s,\"io_trace\":false},", k ? "true" : "false");
  jb_add(j, "\"maintenance\":{\"ftp_hash\":\"sha256\",\"ftp_publish\":true,\"ftp_resume\":true,\"loader\":%s,\"update\":\"%s\"},",
         ldr ? "true" : "false", ldr ? "ab-loader" : "files-only");
  jb_add(j, "\"ids\":{\"entries\":%d,\"clients\":%d},\"ownership\":true,\"measure\":true,\"auth\":\"hmac-sha256\"}",
         RT_ENTRIES, RT_CLIENTS);
}

static void kernel_json(JBuf *j) {
  jb_add(j, "{\"api\":%d,\"ok\":%s,\"build\":", agent_kernel_ok() ? (int)g_kinfo.api : 0, agent_kernel_ok() ? "true" : "false");
  jb_str(j, agent_kernel_ok() ? g_kinfo.build : "");
  jb_add(j, ",\"fw\":\"0x%08x\",\"fw_validated\":%s,\"scetouch_nid\":\"0x%08x\"}", g_kinfo.fw,
         g_kinfo.fw_validated ? "true" : "false", g_kinfo.scetouch_nid);
}

static void loader_json(JBuf *j) {
  VwaLdrInfo li;
  memset(&li, 0, sizeof(li));
  li.size = sizeof(li);
  if (vwaLdrInfo(&li) < 0 || !li.version) { jb_add(j, "null"); return; }
  jb_add(j, "{\"version\":%u,\"booted\":\"%c\",\"active\":\"%c\",\"pending\":\"%c\",\"failed\":\"%c\",\"tries\":%u,"
            "\"seq\":%u,\"record\":%s,\"reason\":\"%s\",\"load\":\"0x%08x\",\"sync\":%d,\"write\":%d}",
         li.version, li.booted ? li.booted : '-', li.active, li.pending, li.failed, li.tries, li.seq,
         li.rec_valid ? "true" : "false", ldr_reason_str(li.reason), li.load_ret, li.sync_ret, li.write_ret);
}

static void health_json(JBuf *j) {
  jb_add(j, "{\"healthy\":%s,\"threads\":%s,\"net\":\"0x%08x\",\"ftp\":%s,\"cmd\":%s}", g_health.healthy ? "true" : "false",
         g_health.threads_ok ? "true" : "false", g_health.net_ret, g_health.ftp_listening ? "true" : "false",
         g_health.cmd_listening ? "true" : "false");
}

/* ---------------- handlers ---------------- */
static void h_hello(Sess *s, char *arg) {
  char sc[40], ss[40];
  if (agent_random_hex(s->snonce, 16) < 0) { sess_reply(s, "ERR E_INTERNAL no random source"); return; }
  char j_buf[2048];
  JBuf j;
  jb_init(&j, j_buf, sizeof(j_buf));
  scopes_str(auth_anon(&g_auth), sc, sizeof(sc));
  scopes_str(s->scopes, ss, sizeof(ss));
  jb_add(&j, "{\"agent\":\"vwagent\",\"version\":\"%s\",\"proto\":2,\"build\":", VWA_VERSION_STR);
  jb_str(&j, VWA_BUILD_ID);
  jb_add(&j, ",\"boot_id\":\"%s\",\"uptime_ms\":%llu,\"nonce\":\"%s\",", g_boot_id, now_us() / 1000, s->snonce);
  jb_add(&j, "\"auth\":{\"anon\":\"%s\",\"session\":\"%s\",\"authed\":%s,\"store\":\"%s\"},", sc, ss, s->authed ? "true" : "false",
         g_auth_state == 1 ? "loaded" : g_auth_state == -2 ? "no-card-observe" : g_auth_state < 0 ? "failed-closed" : "legacy");
  jb_add(&j, "\"kernel\":");
  kernel_json(&j);
  jb_add(&j, ",\"loader\":");
  loader_json(&j);
  jb_add(&j, ",\"health\":");
  health_json(&j);
  jb_add(&j, ",\"caps\":");
  caps_json(&j);
  jb_add(&j, "}");
  reply_json(s, &j);
}

static void h_auth(Sess *s, char *arg) {
  char id[AUTH_ID + 2], cn[72], mac[72], proof[65];
  const char *p = arg;
  if (tok_next(&p, id, sizeof(id)) <= 0 || tok_next(&p, cn, sizeof(cn)) <= 0 || tok_next(&p, mac, sizeof(mac)) <= 0 ||
      tok_next(&p, proof, 2) != 0) {
    sess_reply(s, "ERR usage: auth ID CLIENT_NONCE HMAC (after hello)");
    return;
  }
  uint32_t sc = 0;
  if (!s->snonce[0] || auth_verify(&g_auth, id, "cmd", s->snonce, cn, mac, &sc, proof) < 0) {
    s->snonce[0] = 0;               /* one try per challenge */
    sceKernelDelayThread(300 * 1000);
    alog("auth: failed for '%s'", id);
    sess_reply(s, "ERR E_AUTH authentication failed (send hello for a new challenge)");
    return;
  }
  s->snonce[0] = 0;
  s->scopes = sc;
  s->authed = 1;
  str_copy(s->key_id, id, sizeof(s->key_id));
  char ss[40];
  scopes_str(sc, ss, sizeof(ss));
  sess_reply(s, "OK {\"id\":\"%s\",\"scopes\":\"%s\",\"proof\":\"%s\"}", id, ss, proof);
}

static void h_ping(Sess *s, char *arg) { sess_reply(s, "OK pong %s kernel=%d", VWA_VERSION_STR, agent_kernel_ok()); }

static void h_help(Sess *s, char *arg) {
  char b[480];
  JBuf j;
  jb_init(&j, b, sizeof(b));
  for (int i = 0; i < CMD_COUNT; i++) jb_add(&j, "%s%s", i ? " " : "", CMD_SPECS[i].name);
  sess_reply(s, "OK %s", b);
}

static void h_quit(Sess *s, char *arg) { sess_reply(s, "OK bye"); s->quit = 1; }

static void h_state(Sess *s, char *arg) {
  static const int CAP = 3072;
  char jb_mem[3072];
  JBuf j;
  jb_init(&j, jb_mem, CAP);
  uint64_t now = now_us();
  jb_add(&j, "{\"version\":\"%s\",\"build\":", VWA_VERSION_STR);
  jb_str(&j, VWA_BUILD_ID);
  jb_add(&j, ",\"boot_id\":\"%s\",\"kernel\":%d,\"uptime_ms\":%llu,", g_boot_id, agent_kernel_ok() ? (int)g_kinfo.api : 0, now / 1000);
  jb_add(&j, "\"battery\":%d,\"charging\":%d,\"battery_temp\":%d,\"keepawake\":%d,\"screen_hold_s\":%u,",
         scePowerGetBatteryLifePercent(), scePowerIsBatteryCharging() ? 1 : 0, scePowerGetBatteryTemp(),
         __atomic_load_n(&g_keep.mode, __ATOMIC_RELAXED), (unsigned)lease_left_s(&g_lease, now));
  VwaFbInfo fi;
  char tid[32];
  int have_fb = fb_info(&fi) >= 0, fg_listed = 0;
  if (have_fb) {
    titleid_of_pid(fi.pid, tid, sizeof(tid));
    jb_add(&j, "\"foreground\":");
    jb_str(&j, tid);
    jb_add(&j, ",\"fb\":{\"pid\":%d,\"w\":%u,\"h\":%u,\"pitch\":%u,\"format\":%u,\"vblank\":%u,\"base\":\"0x%08x\"},",
           fi.pid, fi.width, fi.height, fi.pitch, fi.pixelformat, fi.vblankcount, fi.base);
  } else jb_add(&j, "\"foreground\":null,\"fb\":null,");
  jb_add(&j, "\"apps\":[");
  SceInt32 ids[16];
  int cnt = sceAppMgrGetRunningAppIdListForShell(ids, 16);
  for (int i = 0; i < cnt && i < 16; i++) {
    SceUID pid = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
    if (have_fb && pid == fi.pid) fg_listed = 1;
    titleid_of_pid(pid, tid, sizeof(tid));
    seen_app(pid, tid);
    jb_add(&j, "%s{\"titleid\":", i ? "," : "");
    jb_str(&j, tid);
    jb_add(&j, ",\"pid\":%d,\"appid\":%d}", pid, ids[i]);
  }
  jb_add(&j, "],\"apps_ret\":%d,", cnt < 0 ? cnt : 0);
  /* foreground_state: "home" SceShell's own framebuffer; "app" an app AppMgr lists; "crashed" the app layer is
   * held by a process AppMgr no longer lists. Seen on the console (VWCRASH01, 2026-12-07): after a crash AppMgr
   * drops the app at once, but its process and its last frame stay until the crash dialog (drawn by SceShell on
   * top, not in the capture) is dismissed; injected buttons do not reach that dialog, a touch on its OK does.
   * "suspended" (API 9): SceShell is on screen but an app AppMgr no longer lists still has its process: the system
   * suspended it after ~2 min without input (seen 2026-12-07: frozen black screen, `close` could not end it, its
   * files stayed open). Listed in "suspended"; `close` ends it. */
  HiddenApp hid[VWA_FBDIAG_PIDS];
  int nhid = hidden_apps(NULL, hid);
  int home = have_fb && fi.pid == sceKernelGetProcessId();
  jb_add(&j, "\"foreground_state\":\"%s\",",
         !have_fb ? "unknown" : home ? (nhid ? "suspended" : "home") : fg_listed ? "app" : "crashed");
  if (agent_kernel_ok() && g_kinfo.api >= 9) {
    jb_add(&j, "\"suspended\":[");
    for (int i = 0; i < nhid; i++) {
      jb_add(&j, "%s{\"titleid\":", i ? "," : "");
      jb_str(&j, hid[i].tid);
      jb_add(&j, ",\"pid\":%d,\"status\":\"0x%08x\"}", hid[i].pid, (unsigned)hid[i].status);
    }
    jb_add(&j, "],");
  }
  struct { unsigned long long max, free; unsigned int cluster; void *unk; } df;
  memset(&df, 0, sizeof(df));
  if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &df, sizeof(df)) >= 0)
    jb_add(&j, "\"ux0\":{\"free\":%llu,\"total\":%llu,\"cluster\":%u},", df.free, df.max, df.cluster);
  jb_add(&j, "\"ftp_sessions\":%d,\"cmd_sessions\":%d,\"measure\":%s,\"health\":", ftp_sessions(), cmd_sessions(),
         log_measuring() ? "true" : "false");
  health_json(&j);
  jb_add(&j, ",\"owner\":");
  own_status(&g_own, now, &j);
  jb_add(&j, "}");
  reply_json(s, &j);
}

static void h_stats(Sess *s, char *arg) {
  char b[1536];
  JBuf j;
  jb_init(&j, b, sizeof(b));
  LogStats ls;
  log_stats(&ls);
  vwa_lock(&g_stats.m);
  uint64_t cbi = g_stats.cmd_bytes_in, cbo = g_stats.cmd_bytes_out, fbi = g_stats.ftp_bytes_in, fbo = g_stats.ftp_bytes_out;
  uint64_t ccs = g_stats.clocks_cmd_sessions, cfs = g_stats.clocks_ftp_sessions;
  vwa_unlock(&g_stats.m);
  jb_add(&j, "{\"uptime_ms\":%llu,\"boot_id\":\"%s\",\"measure\":%s,", now_us() / 1000, g_boot_id, log_measuring() ? "true" : "false");
  jb_add(&j, "\"cmd\":{\"sessions_total\":%u,\"refused\":%u,\"open\":%d,\"lines\":%u,\"bytes_in\":%llu,\"bytes_out\":%llu},",
         g_stats.cmd_sessions_total, g_stats.cmd_refused_sessions, cmd_sessions(), g_stats.cmd_lines, cbi, cbo);
  jb_add(&j, "\"ftp\":{\"sessions_total\":%u,\"refused\":%u,\"open\":%d,\"commands\":%u,\"bytes_in\":%llu,\"bytes_out\":%llu},",
         g_stats.ftp_sessions_total, g_stats.ftp_refused_sessions, ftp_sessions(), g_stats.ftp_cmds, fbi, fbo);
  jb_add(&j, "\"cpu_us\":{\"awake\":%llu,\"ftp_listener\":%llu,\"cmd_listener\":%llu,\"main\":%llu,\"cmd_sessions_done\":%llu,"
            "\"ftp_sessions_done\":%llu,\"this_session\":%llu},",
         thread_clocks(g_stats.thid_awake), thread_clocks(g_stats.thid_ftp), thread_clocks(g_stats.thid_cmd),
         thread_clocks(g_stats.thid_main), ccs, cfs, thread_clocks(sceKernelGetThreadId()));
  jb_add(&j, "\"awake_ticks\":%u,\"touch_sweeps\":%u,", g_stats.awake_ticks, g_stats.touch_sweeps);
  jb_add(&j, "\"log\":{\"written\":%u,\"deferred\":%u,\"dropped\":%u,\"file_writes\":%u,\"buffered\":%u},",
         ls.lines_written, ls.lines_deferred, ls.lines_dropped, ls.file_writes, ls.buffered_bytes);
  jb_add(&j, "\"ids\":{\"executed\":%u,\"replayed\":%u,\"in_progress\":%u,\"reuse\":%u,\"evicted\":%u,\"unknown_client\":%u,"
            "\"full\":%u,\"dropped\":%u,\"other\":%u},",
         g_rt.executed, g_rt.replayed, g_rt.in_progress, g_rt.reused, g_rt.evicted, g_rt.unknown_client, g_rt.full,
         g_rt.entries_dropped, g_rt.other);
  jb_add(&j, "\"owner\":{\"acquired\":%u,\"renewed\":%u,\"released\":%u,\"expired\":%u,\"broken\":%u,\"refused\":%u},",
         g_own.acquired, g_own.renewed, g_own.released, g_own.expired, g_own.broken, g_own.refused);
  jb_add(&j, "\"auth\":{\"ok\":%u,\"failed\":%u},\"lease\":{\"extends\":%u,\"activity\":%u}}", g_auth.ok, g_auth.failed,
         g_lease.extends, g_lease.activity_extends);
  reply_json(s, &j);
}

static void h_caps(Sess *s, char *arg) {
  char b[1024];
  JBuf j;
  jb_init(&j, b, sizeof(b));
  caps_json(&j);
  reply_json(s, &j);
}

static void h_diag(Sess *s, char *arg) {
  unsigned int d[7] = {0};
  int r = agent_kernel_ok() ? vwaKCtrlStatus(d) : -1;
  sess_reply(s, "OK {\"ret\":%d,\"ctrl_hooks\":\"0x%x\",\"ctrl_total\":%u,\"injected\":\"0x%x\",\"fb_err\":[\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\"]}",
             r, d[0], d[1], d[2], d[3], d[4], d[5], d[6]);
}

static void h_touchdiag(Sess *s, char *arg) {
  unsigned int t[15] = {0};
  int r = agent_kernel_ok() ? vwaKTouchStatus(t) : -1;
  VwaKInfo ki;
  memset(&ki, 0, sizeof(ki));
  ki.size = sizeof(ki);
  if (agent_kernel_ok()) vwaKInfo(&ki);
  sess_reply(s, "OK {\"ret\":%d,\"touch_hooks\":\"0x%x\",\"calls\":[%u,%u,%u,%u,%u,%u,%u,%u],\"with_data\":%u,\"written\":%u,"
                "\"last_ret\":%d,\"driver_cb\":%u,\"driver_calls\":%u,\"driver_written\":%u,\"gen\":%u,\"cb_expired\":%u,\"sweeps\":%u}",
             r, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], t[10], (int)t[11], t[12], t[13], t[14],
             ki.touch_gen, ki.touch_cb_expired, ki.touch_sweeps);
}

/* fbdiag [PID...]: every view of "what is on screen" (API 8 kernel). Without PIDs it looks at the app processes
 * AppMgr lists now and the ones it listed recently. */
static void h_fbdiag(Sess *s, char *arg) {
  if (!agent_kernel_ok() || g_kinfo.api < 8) { sess_reply(s, "ERR E_UNSUPPORTED fbdiag needs kernel API 8"); return; }
  VwaFbDiag d;
  memset(&d, 0, sizeof(d));
  d.size = sizeof(d);
  char tok[16], tid[32];
  const char *p = arg;
  int tl;
  while ((tl = tok_next(&p, tok, sizeof(tok))) != 0) {
    uint32_t v;
    if (tl < 0 || d.npids >= VWA_FBDIAG_PIDS || parse_uint(tok, 0x7FFFFFFF, &v) < 0 || !v) {
      sess_reply(s, "ERR usage: fbdiag [PID...] (at most %d)", VWA_FBDIAG_PIDS);
      return;
    }
    d.pids[d.npids++] = (int)v;
  }
  SceInt32 ids[16];
  int cnt = sceAppMgrGetRunningAppIdListForShell(ids, 16);
  int apps[16], napps = 0;
  for (int i = 0; i < cnt && i < 16; i++) {
    apps[napps] = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
    titleid_of_pid(apps[napps], tid, sizeof(tid));
    seen_app(apps[napps], tid);
    napps++;
  }
  if (!d.npids) {
    SeenApp seen[VWA_FBDIAG_PIDS];
    int ns = seen_snapshot(seen);
    for (int i = 0; i < ns; i++) d.pids[d.npids++] = seen[i].pid;
  }
  int r = vwaKFbDiag(&d);
  if (r < 0) { sess_reply(s, "ERR E_FBDIAG 0x%08x", r); return; }
  char jb_mem[3072];
  JBuf j;
  jb_init(&j, jb_mem, sizeof(jb_mem));
  jb_add(&j, "{\"head\":%d,\"shell_pid\":%d,\"self_pid\":%d,\"apps_ret\":%d,\"apps\":[", d.head, d.shell_pid,
         sceKernelGetProcessId(), cnt < 0 ? cnt : 0);
  for (int i = 0; i < napps; i++) jb_add(&j, "%s%d", i ? "," : "", apps[i]);
  jb_add(&j, "],\"procs\":[");
  for (unsigned int i = 0; i < d.npids; i++) {
    titleid_of_pid(d.pids[i], tid, sizeof(tid));
    jb_add(&j, "%s{\"pid\":%d,\"titleid\":", i ? "," : "", d.pids[i]);
    jb_str(&j, tid);
    jb_add(&j, ",\"ret\":\"0x%08x\",\"ppid\":%d,\"status_ret\":\"0x%08x\",\"status\":\"0x%08x\"}", (unsigned)d.proc_ret[i],
           d.ppid[i], (unsigned)d.pstatus_ret[i], (unsigned)d.pstatus[i]);
  }
  jb_add(&j, "],\"fb\":[");
  for (unsigned int i = 0; i < d.nent && i < VWA_FBDIAG_ENTS; i++) {
    const VwaFbDiagEnt *e = &d.ent[i];
    titleid_of_pid(e->pid, tid, sizeof(tid));
    jb_add(&j, "%s{\"req\":%d,\"index\":%u,\"ret\":\"0x%08x\",\"pid\":%d,\"owner\":", i ? "," : "", e->req_pid, e->index,
           (unsigned)e->ret, e->pid);
    jb_str(&j, tid);
    jb_add(&j, ",\"base\":\"0x%08x\",\"w\":%u,\"h\":%u,\"pitch\":%u,\"format\":%u,\"vblank\":%u}", e->base, e->width,
           e->height, e->pitch, e->pixelformat, e->vblankcount);
  }
  jb_add(&j, "]}");
  reply_json(s, &j);
}

/* ---- captures ----
 * Consistency (AG06): the first read fixes the owner pid, width, height, pitch and format; every later read
 * is made with VWA_FB_EXPECT, so the kernel refuses a read from another owner or geometry instead of mixing
 * them. A buffer flip of the same owner (base/vblank change) between strips is reported as "mixed" frames. */
typedef struct { int pid; unsigned int w, h, pitch, fmt, layer; } FbId;   /* layer: VWA_FB_LAYER_* (API 10) */

static int fb_read(const FbId *id, int expect, unsigned int x0, unsigned int y0, unsigned int cols, unsigned int rows,
                   void *dst, unsigned int cap, VwaFbInfo *used) {
  VwaFbReq q;
  memset(&q, 0, sizeof(q));
  q.size = sizeof(q);
  q.x0 = x0; q.y0 = y0; q.cols = cols; q.rows = rows;
  q.layer = id->layer;
  if (expect) {
    q.flags = VWA_FB_EXPECT;
    q.expect_pid = id->pid; q.expect_w = id->w; q.expect_h = id->h; q.expect_pitch = id->pitch; q.expect_fmt = id->fmt;
  }
  memset(used, 0, sizeof(*used));
  used->size = sizeof(*used);
  return vwaKFbReadEx(&q, dst, cap, used);
}

static const char *fb_err_name(int r) {
  return r == VWA_KERR_CHANGED ? "E_FB_CHANGED" : r == VWA_KERR_NOFB ? "E_NO_FB" : r == VWA_KERR_GEOMETRY ? "E_FB_GEOMETRY" : "E_FB_READ";
}

/* legacy "screenshot": a failure after the header closes the connection (the client sees a short payload),
 * never zero-filled rows */
/* Strip buffer for framebuffer reads: as many whole rows as fit in 64 KiB, fewer when SceShell's tight memory
 * partition cannot supply that (hardware 2026-12-06: a 68 KiB block was refused while another session's capture
 * held a small one, so unlock's lock-screen check failed with "out of memory"). Halves down to one row; only if
 * even that fails is the request refused. Never more rows than the request has (max_rows): a small region needs
 * only its own size. *rows receives the rows that fit; extra bytes are appended. */
static char *strip_alloc(SceUID *uid, unsigned int row_bytes, unsigned int max_rows, unsigned int extra, unsigned int *rows) {
  unsigned int n = (64 * 1024) / row_bytes;
  if (n > max_rows) n = max_rows;
  if (!n) n = 1;
  for (;;) {
    char *p = block_alloc(uid, n * row_bytes + extra);
    if (p || n == 1) { *rows = n; return p; }
    n /= 2;
  }
}


/* The geometry and owner of one display layer, without reading more than a pixel. */
static int fb_probe(unsigned int layer, VwaFbInfo *out) {
  FbId any = {0, 0, 0, 0, 0, layer};
  unsigned char px[4];
  int r = fb_read(&any, 0, 0, 0, 1, 1, px, sizeof(px), out);
  return r == 4 ? 0 : r < 0 ? r : VWA_KERR_GEOMETRY;
}

/* SceShell's layer (A8B8G8R8, straight alpha) over the app's, in place. */
static void blend_over(uint32_t *dst, const uint32_t *top, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    uint32_t t = top[i], a = t >> 24;
    if (!a) continue;
    if (a == 255) { dst[i] = t | 0xFF000000u; continue; }
    uint32_t d = dst[i], o = 0xFF000000u;
    for (int sh = 0; sh < 24; sh += 8) {
      uint32_t c = (((t >> sh) & 255) * a + ((d >> sh) & 255) * (255 - a) + 127) / 255;
      o |= c << sh;
    }
    dst[i] = o;
  }
}

typedef struct {
  FbId id, ovl_id;
  int ovl;                      /* top: SceShell's layer is read and blended */
  uint32_t x, y, w;
  char *buf, *sbuf;             /* app strip, shell strip (rows_per rows each) */
  unsigned int vb_first, vb_last, base_first, flips, strips, ovl_vb_first, ovl_vb_last, ovl_pixels;
} Cap;

/* Read n rows from row y of the region (both layers for top) into c->buf. */
static int cap_read(Cap *c, uint32_t y, uint32_t n) {
  VwaFbInfo used;
  int got = fb_read(&c->id, 1, c->x, c->y + y, c->w, n, c->buf, n * c->w * 4, &used);
  if (got != (int)(n * c->w * 4)) return got < 0 ? got : VWA_KERR_GEOMETRY;
  if (!c->strips++) { c->vb_first = used.vblankcount; c->base_first = used.base; }
  else if (used.base != c->base_first) c->flips++;
  c->vb_last = used.vblankcount;
  if (!c->ovl) return 0;
  got = fb_read(&c->ovl_id, 1, c->x, c->y + y, c->w, n, c->sbuf, n * c->w * 4, &used);
  if (got != (int)(n * c->w * 4)) return got < 0 ? got : VWA_KERR_GEOMETRY;
  if (c->strips == 1) c->ovl_vb_first = used.vblankcount;
  c->ovl_vb_last = used.vblankcount;
  const uint32_t *t = (const uint32_t *)c->sbuf;
  for (uint32_t i = 0; i < n * c->w; i++) if (t[i] >> 24) c->ovl_pixels++;
  blend_over((uint32_t *)c->buf, t, n * c->w);
  return 0;
}

/* Open a whole-screen view of what the display shows: the app's layer with SceShell's blended over it ("top"),
 * SceShell's alone when no app is in front, or (kernel API < 10) the pre-API-10 single-layer view. Fills c->id,
 * c->ovl_id/c->ovl and *fi (the base layer). Returns 0 or a kernel error. */
static int view_open(Cap *c, int want_top, VwaFbInfo *fi) {
  memset(c, 0, sizeof(*c));
  int top = want_top && agent_kernel_ok() && g_kinfo.api >= 10;
  unsigned int layer = top ? VWA_FB_LAYER_APP : VWA_FB_LAYER_AUTO;
  int r = top ? fb_probe(layer, fi) : fb_info(fi);
  if (top && r < 0) { top = 0; layer = VWA_FB_LAYER_SHELL; r = fb_probe(layer, fi); }   /* no app: SceShell alone */
  if (r < 0) return r;
  VwaFbInfo sfi;
  c->ovl = top && fb_probe(VWA_FB_LAYER_SHELL, &sfi) == 0 && sfi.pid != fi->pid && sfi.width == fi->width &&
           sfi.height == fi->height && sfi.pixelformat == fi->pixelformat;
  c->id = (FbId){fi->pid, fi->width, fi->height, fi->pitch, fi->pixelformat, layer};
  if (c->ovl) c->ovl_id = (FbId){sfi.pid, sfi.width, sfi.height, sfi.pitch, sfi.pixelformat, VWA_FB_LAYER_SHELL};
  return 0;
}

/* legacy "screenshot": what the display shows (see view_open). A failure after the header closes the connection
 * (the client sees a short payload), never zero-filled rows. */
static void h_screenshot(Sess *s, char *arg) {
  (void)arg;
  Cap c;
  VwaFbInfo fi;
  if (view_open(&c, 1, &fi) < 0) { sess_reply(s, "ERR no framebuffer (kernel module %s)", agent_kernel_ok() ? "ok" : "missing"); return; }
  if (!fi.width || !fi.height || fi.width > 4096 || fi.height > 4096) { sess_reply(s, "ERR bad framebuffer size"); return; }
  SceUID uid;
  unsigned int row = fi.width * 4, strip, nbuf = c.ovl ? 2 : 1;
  char *mem = strip_alloc(&uid, row * nbuf, fi.height, 0, &strip);
  if (!mem) { sess_reply(s, "ERR out of memory"); return; }
  c.w = fi.width;
  c.buf = mem;
  c.sbuf = mem + strip * row;
  char tid[32];
  titleid_of_pid(fi.pid, tid, sizeof(tid));
  unsigned int n0 = fi.height < strip ? fi.height : strip;
  int err = cap_read(&c, 0, n0);   /* read the first strip before promising data */
  if (err) {
    unsigned int d[7] = {0};
    vwaKCtrlStatus(d);
    sess_reply(s, "ERR framebuffer read 0x%08x %s (probe 0x%08x map 0x%08x row 0x%08x out 0x%08x)", err, fb_err_name(err), d[3], d[4], d[5], d[6]);
    block_free(uid);
    return;
  }
  if (sess_reply(s, "OK %u {\"w\":%u,\"h\":%u,\"format\":%u,\"foreground\":\"%s\",\"vblank\":%u,\"overlay_pid\":%d}", row * fi.height,
                 fi.width, fi.height, fi.pixelformat, tid, fi.vblankcount, c.ovl ? c.ovl_id.pid : 0) < 0) {
    block_free(uid); s->quit = 1; return;
  }
  for (unsigned int y = 0; y < fi.height; y += strip) {
    unsigned int n = fi.height - y < strip ? fi.height - y : strip;
    if (y && (err = cap_read(&c, y, n)) != 0) {
      alog("screenshot: strip at row %u failed 0x%08x (%s): closing the session", y, err, fb_err_name(err));
      s->quit = 1;
      break;
    }
    if (sess_send_raw(s, c.buf, n * row) < 0) { s->quit = 1; break; }
  }
  block_free(uid);
}

/* capture [X Y W H] [step N] [layer top|app|shell|auto]: region (default: whole screen), every Nth pixel and row
 * (1..16). layer (API 10): top (the default) = what the display shows: SceShell's layer (its dialogs,
 * notifications, menus; fully transparent otherwise, seen 2026-12-07) blended over the app's by its alpha, or
 * SceShell's alone at home; app, shell = that layer alone; auto = the pre-API-10 view (the app's layer if there
 * is one, else SceShell's), which misses SceShell's dialogs over an app. OK <n> {header}  + n bytes  + "END {...}" or "END ERR <code> ..." */
#define CAP_USAGE "ERR usage: capture [X Y W H] [step N] [layer auto|app|shell|top]"
static void h_capture(Sess *s, char *arg) {
  uint32_t v[4], step = 1, layer = VWA_FB_LAYER_AUTO;
  int nv = 0, top = agent_kernel_ok() && g_kinfo.api >= 10;
  if (top) layer = VWA_FB_LAYER_APP;
  char tok[16];
  const char *p = arg;
  int tl;
  while ((tl = tok_next(&p, tok, sizeof(tok))) != 0) {
    if (tl < 0) { sess_reply(s, CAP_USAGE); return; }
    if (!strcmp(tok, "step")) {
      if (tok_next(&p, tok, sizeof(tok)) <= 0 || parse_uint(tok, 16, &step) < 0 || !step) { sess_reply(s, "ERR step is 1..16"); return; }
      continue;
    }
    if (!strcmp(tok, "layer")) {
      if (tok_next(&p, tok, sizeof(tok)) <= 0) { sess_reply(s, CAP_USAGE); return; }
      top = 0;
      if (!strcmp(tok, "auto")) layer = VWA_FB_LAYER_AUTO;
      else if (!strcmp(tok, "app")) layer = VWA_FB_LAYER_APP;
      else if (!strcmp(tok, "shell")) layer = VWA_FB_LAYER_SHELL;
      else if (!strcmp(tok, "top")) { layer = VWA_FB_LAYER_APP; top = 1; }
      else { sess_reply(s, CAP_USAGE); return; }
      continue;
    }
    if (nv >= 4 || parse_uint(tok, 4096, &v[nv]) < 0) { sess_reply(s, CAP_USAGE); return; }
    nv++;
  }
  if (nv != 0 && nv != 4) { sess_reply(s, CAP_USAGE); return; }
  if ((layer != VWA_FB_LAYER_AUTO || top) && (!agent_kernel_ok() || g_kinfo.api < 10)) {
    sess_reply(s, "ERR E_UNSUPPORTED capture layers need kernel API 10");
    return;
  }
  VwaFbInfo fi, sfi;
  int fr = layer == VWA_FB_LAYER_AUTO ? fb_info(&fi) : fb_probe(layer, &fi);
  if (top && fr < 0) { top = 0; layer = VWA_FB_LAYER_SHELL; fr = fb_probe(layer, &fi); }   /* no app: SceShell alone */
  if (fr < 0) { sess_reply(s, "ERR E_NO_FB no framebuffer (kernel module %s)", agent_kernel_ok() ? "ok" : "missing"); return; }
  if (!fi.width || !fi.height || fi.width > 4096 || fi.height > 4096) { sess_reply(s, "ERR E_FB_GEOMETRY bad framebuffer size"); return; }
  int ovl = top && fb_probe(VWA_FB_LAYER_SHELL, &sfi) == 0 && sfi.pid != fi.pid && sfi.width == fi.width &&
            sfi.height == fi.height && sfi.pixelformat == fi.pixelformat;
  uint32_t x = 0, y = 0, w = fi.width, h = fi.height;
  if (nv == 4) { x = v[0]; y = v[1]; w = v[2]; h = v[3]; }
  if (!w || !h || x >= fi.width || y >= fi.height || w > fi.width - x || h > fi.height - y) {
    sess_reply(s, "ERR E_REGION region %u,%u %ux%u is outside the %ux%u framebuffer", x, y, w, h, fi.width, fi.height);
    return;
  }
  uint32_t ow = (w + step - 1) / step, oh = (h + step - 1) / step, orow = ow * 4;
  uint32_t total = orow * oh;
  /* strip buffers: whole ROI rows (step 1) or one ROI row at a time (step > 1), twice for top, + an output row */
  uint32_t rows_per = 1, nbuf = ovl ? 2 : 1;
  SceUID uid;
  char *mem = step == 1 ? strip_alloc(&uid, w * 4 * nbuf, h, orow, &rows_per) : block_alloc(&uid, w * 4 * nbuf + orow);
  if (!mem) { sess_reply(s, "ERR out of memory"); return; }
  Cap c;
  memset(&c, 0, sizeof(c));
  c.id = (FbId){fi.pid, fi.width, fi.height, fi.pitch, fi.pixelformat, layer};
  if (ovl) c.ovl_id = (FbId){sfi.pid, sfi.width, sfi.height, sfi.pitch, sfi.pixelformat, VWA_FB_LAYER_SHELL};
  c.ovl = ovl; c.x = x; c.y = y; c.w = w;
  c.buf = mem;
  c.sbuf = mem + rows_per * w * 4;
  char *obuf = mem + rows_per * w * 4 * nbuf;
  /* first read before the header: an error here is a plain ERR line */
  uint32_t n0 = step == 1 ? (h < rows_per ? h : rows_per) : 1;
  int err = cap_read(&c, 0, n0);
  if (err) {
    sess_reply(s, "ERR %s framebuffer read 0x%08x", fb_err_name(err), err);
    block_free(uid);
    return;
  }
  char tid[32];
  titleid_of_pid(fi.pid, tid, sizeof(tid));
  static const char *const lname[] = {"auto", "app", "shell"};
  if (sess_reply(s, "OK %u {\"w\":%u,\"h\":%u,\"x\":%u,\"y\":%u,\"rw\":%u,\"rh\":%u,\"step\":%u,\"ow\":%u,\"oh\":%u,\"format\":%u,"
                    "\"pid\":%d,\"pitch\":%u,\"foreground\":\"%s\",\"vblank\":%u,\"base\":\"0x%08x\",\"layer\":\"%s\","
                    "\"overlay_pid\":%d}",
                 total, fi.width, fi.height, x, y, w, h, step, ow, oh, fi.pixelformat, fi.pid, fi.pitch, tid, c.vb_first,
                 c.base_first, top ? "top" : lname[layer], ovl ? sfi.pid : 0) < 0) { block_free(uid); s->quit = 1; return; }
  uint32_t sent = 0;
  if (step == 1) {
    for (uint32_t r = 0; r < h;) {
      uint32_t n = h - r < rows_per ? h - r : rows_per;
      if (r && (err = cap_read(&c, r, n)) != 0) break;
      if (sess_send_raw(s, c.buf, n * w * 4) < 0) { s->quit = 1; block_free(uid); return; }
      sent += n * w * 4;
      r += n;
    }
  } else {
    for (uint32_t oy = 0; oy < oh; oy++) {
      if (oy && (err = cap_read(&c, oy * step, 1)) != 0) break;
      for (uint32_t ox = 0; ox < ow; ox++) memcpy(obuf + ox * 4, c.buf + ox * step * 4, 4);
      if (sess_send_raw(s, obuf, orow) < 0) { s->quit = 1; block_free(uid); return; }
      sent += orow;
    }
  }
  char t[256];
  if (err) {
    /* keep the framing: pad to the announced length, then say the capture failed */
    memset(c.buf, 0, rows_per * w * 4);
    while (sent < total) {
      uint32_t n = total - sent < rows_per * w * 4 ? total - sent : rows_per * w * 4;
      if (sess_send_raw(s, c.buf, n) < 0) { s->quit = 1; block_free(uid); return; }
      sent += n;
    }
    int n = snprintf(t, sizeof(t), "END ERR %s 0x%08x {\"strips_ok\":%u,\"vblank_first\":%u}\n", fb_err_name(err), err,
                     c.strips, c.vb_first);
    sess_send_raw(s, t, n);
  } else {
    int n = snprintf(t, sizeof(t), "END {\"ok\":true,\"strips\":%u,\"vblank_first\":%u,\"vblank_last\":%u,\"flips\":%u,\"mixed\":%s,"
                     "\"overlay_pixels\":%u,\"overlay_vblank\":[%u,%u]}\n",
                     c.strips, c.vb_first, c.vb_last, c.flips, (c.flips || c.vb_first != c.vb_last) ? "true" : "false",
                     c.ovl_pixels, c.ovl_vb_first, c.ovl_vb_last);
    sess_send_raw(s, t, n);
  }
  block_free(uid);
}

static void h_touchrec(Sess *s, char *arg) {
  /* touchrec start | stop | get   (get: binary reply, VWA_TOUCHREC_ENTRY bytes per entry) */
  if (!agent_kernel_ok()) { sess_reply(s, "ERR kernel module not available"); return; }
  if (!strcmp(arg, "start")) { if (sess_need_global(s, NULL)) sess_reply(s, "OK %d", vwaKTouchRec(1)); }
  else if (!strcmp(arg, "stop")) { if (sess_need_global(s, NULL)) sess_reply(s, "OK %d", vwaKTouchRec(0)); }
  else if (!strcmp(arg, "get")) {
    SceUID ru;
    unsigned int sz = VWA_TOUCHREC_ENTRY * VWA_TOUCHREC_MAX;
    void *rb = block_alloc(&ru, sz);
    if (!rb) { sess_reply(s, "ERR out of memory"); return; }
    int n = vwaKTouchRecGet(rb, sz);
    if (n < 0) sess_reply(s, "ERR 0x%08x", n);
    else if (sess_reply(s, "OK %u {\"n\":%d,\"entry\":%d}", n * VWA_TOUCHREC_ENTRY, n, VWA_TOUCHREC_ENTRY) >= 0)
      sess_send_raw(s, rb, n * VWA_TOUCHREC_ENTRY);
    block_free(ru);
  } else sess_reply(s, "ERR usage: touchrec start|stop|get");
}

static void h_req(Sess *s, char *arg) {
  char nonce[RT_NONCE], rep[RT_REPLY];
  uint32_t seq;
  if (rt_parse_id(arg, nonce, &seq) < 0) { sess_reply(s, "ERR usage: req NONCE.SEQ"); return; }
  int st = rt_status(&g_rt, nonce, seq, sess_principal(s), rep, sizeof(rep));
  char b[480];
  JBuf j;
  jb_init(&j, b, sizeof(b));
  jb_add(&j, "{\"id\":\"%s.%u\",\"state\":\"%s\",\"boot_id\":\"%s\"", nonce, (unsigned)seq, rt_status_str(st), g_boot_id);
  if (st == RT_S_DONE) { jb_add(&j, ",\"reply\":"); jb_str(&j, rep); }
  jb_add(&j, "}");
  reply_json(s, &j);
}

static void h_own(Sess *s, char *arg) {
  char sub[16], a1[40], a2[16];
  const char *p = arg;
  int n = tok_next(&p, sub, sizeof(sub));
  uint64_t now = now_us();
  char b[256];
  JBuf j;
  jb_init(&j, b, sizeof(b));
  if (n <= 0 || !strcmp(sub, "status")) { own_status(&g_own, now, &j); reply_json(s, &j); return; }
  int t1 = tok_next(&p, a1, sizeof(a1)), t2 = tok_next(&p, a2, sizeof(a2));
  uint32_t ttl = 0;
  if (t2 > 0 && parse_uint(a2, OWN_TTL_MAX, &ttl) < 0) { sess_reply(s, "ERR ttl is 1..%d seconds", OWN_TTL_MAX); return; }
  if (t1 < 0 || t2 < 0 || tok_next(&p, a2, sizeof(a2)) != 0) { sess_reply(s, "ERR usage: own [status|acquire HOLDER [TTL]|use TOKEN|renew TOKEN [TTL]|release TOKEN|break]"); return; }
  if (!strcmp(sub, "acquire")) {
    if (!sess_need_scope(s, SC_CONTROL)) return;
    char tok[OWN_TOKEN];
    if (t1 <= 0 || agent_random_hex(tok, 16) < 0) { sess_reply(s, "ERR usage: own acquire HOLDER [TTL]"); return; }
    int r = own_acquire(&g_own, now, a1, ttl, tok, &j);
    if (r == OWN_E_HELD) { sess_reply(s, "ERR E_OWNED %s", b); return; }
    if (r < 0) { sess_reply(s, "ERR holder is 1..32 characters"); return; }
    str_copy(s->own_token, tok, sizeof(s->own_token));
    alog("owner: acquired by %s", a1);
    sess_reply(s, "OK {\"token\":\"%s\",\"holder\":\"%s\",\"ttl_s\":%u}", tok, a1, (unsigned)(ttl ? ttl : OWN_TTL_DEF));
  } else if (!strcmp(sub, "use")) {
    if (t1 <= 0) { sess_reply(s, "ERR usage: own use TOKEN"); return; }
    str_copy(s->own_token, a1, sizeof(s->own_token));
    sess_reply(s, "OK %s", own_check(&g_own, now, a1, NULL) ? "bound" : "bound (not the current owner)");
  } else if (!strcmp(sub, "renew")) {
    if (!sess_need_scope(s, SC_CONTROL)) return;
    if (own_renew(&g_own, now, a1, ttl) < 0) { own_status(&g_own, now, &j); sess_reply(s, "ERR E_NOT_OWNER %s", b); return; }
    sess_reply(s, "OK renewed");
  } else if (!strcmp(sub, "release")) {
    if (!sess_need_scope(s, SC_CONTROL)) return;
    if (own_release(&g_own, now, a1) < 0) { own_status(&g_own, now, &j); sess_reply(s, "ERR E_NOT_OWNER %s", b); return; }
    s->own_token[0] = 0;
    alog("owner: released");
    sess_reply(s, "OK released");
  } else if (!strcmp(sub, "break")) {
    if (!sess_need_scope(s, SC_MAINT)) return;
    char prev[OWN_HOLDER];
    int r = own_break(&g_own, now, prev, sizeof(prev));
    if (r) alog("owner: broken by operator (was %s)", prev);
    sess_reply(s, r ? "OK broken (was %s)" : "OK nothing held%s", r ? prev : "");
  } else sess_reply(s, "ERR usage: own [status|acquire HOLDER [TTL]|use TOKEN|renew TOKEN [TTL]|release TOKEN|break]");
}

static void h_screen(Sess *s, char *arg) {
  char sub[8], num[16];
  const char *p = arg;
  int n = tok_next(&p, sub, sizeof(sub));
  if (n > 0 && !strcmp(sub, "hold")) {
    int k = tok_next(&p, num, sizeof(num));
    if (k == 0) { sess_reply(s, "OK %u", (unsigned)lease_left_s(&g_lease, now_us())); return; }
    uint32_t secs;
    if (k < 0 || parse_uint(num, 0xFFFFFFFFu, &secs) < 0 || tok_next(&p, num, sizeof(num)) != 0) { sess_reply(s, "ERR usage: screen hold [SECONDS]"); return; }
    uint32_t left = lease_hold(&g_lease, now_us(), secs > LEASE_MAX_S ? LEASE_MAX_S : secs);
    if (secs) { sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF); scePowerRequestDisplayOn(); }
    sess_reply(s, "OK %u", (unsigned)left);
    return;
  }
  int off = n > 0 && !strcmp(sub, "off");
  if (off && !sess_need_global(s, NULL)) return;
  int r = off ? scePowerRequestDisplayOff() : scePowerRequestDisplayOn();
  sess_reply(s, r < 0 ? "ERR 0x%08x" : "OK 0x%08x", r);
}

static void h_keepawake(Sess *s, char *arg) {
  char m[8], f[8];
  const char *p = arg;
  int n = tok_next(&p, m, sizeof(m));
  if (n == 0) { sess_reply(s, "OK %d", __atomic_load_n(&g_keep.mode, __ATOMIC_RELAXED)); return; }
  int fn = tok_next(&p, f, sizeof(f));
  uint32_t mode;
  if (n < 0 || parse_uint(m, 2, &mode) < 0 || fn < 0 || (fn > 0 && strcmp(f, "force")) || tok_next(&p, f, sizeof(f)) != 0) {
    sess_reply(s, "ERR usage: keepawake [1 | 0 force | 2]");
    return;
  }
  if (!sess_need_scope(s, mode == 0 ? SC_MAINT : SC_CONTROL)) return;
  if (mode == 0 && fn > 0 && !sess_need_global(s, NULL)) return;
  int r = keepawake_set(&g_keep, &g_lease, now_us(), (int)mode, fn > 0);
  if (r == -1) { sess_reply(s, "ERR keepawake 0 needs 'force' (the console would suspend and leave the network)"); return; }
  if (mode == 0) alog("keepawake -> 0 (forced, until reboot)");
  sess_reply(s, "OK %d", __atomic_load_n(&g_keep.mode, __ATOMIC_RELAXED));
}

static void h_launch(Sess *s, char *arg) {
  char tid[16], kw[8], uri[64];
  const char *p = arg;
  int n = tok_next(&p, tid, sizeof(tid)), k = tok_next(&p, kw, sizeof(kw));
  if (n <= 0 || !titleid_ok(tid) || k < 0 || (k > 0 && strcmp(kw, "keep")) || tok_next(&p, kw, sizeof(kw)) != 0) {
    sess_reply(s, "ERR usage: launch TITLEID [keep]");
    return;
  }
  if (!k) {
    int r = sceAppMgrDestroyOtherApp();
    if (r >= 0) sceKernelDelayThread(800 * 1000);
  }
  snprintf(uri, sizeof(uri), "psgm:play?titleid=%s", tid);
  int r = sceAppMgrLaunchAppByUri(0xFFFFF, uri);
  if (r < 0) r = sceAppMgrLaunchAppByUri(0x20000, uri);
  alog("launch %s -> 0x%08x", tid, r);
  if (r < 0) sess_reply(s, "ERR launch 0x%08x", r);
  else sess_reply(s, "OK launched %s", tid);
}

static void h_close(Sess *s, char *arg) {
  char tid[16], x[4];
  const char *p = arg;
  int n = tok_next(&p, tid, sizeof(tid));
  if (n < 0 || (n > 0 && !titleid_ok(tid)) || tok_next(&p, x, sizeof(x)) != 0) { sess_reply(s, "ERR usage: close [TITLEID]"); return; }
  /* AppMgr accepts the request at once; the process exits later (seen: a file of the app still in use for a few
   * seconds after "closed"). With kernel API 8, wait up to 10 s for the processes to be gone. */
  VwaFbDiag d;
  memset(&d, 0, sizeof(d));
  d.size = sizeof(d);
  SceInt32 ids[16];
  int cnt = sceAppMgrGetRunningAppIdListForShell(ids, 16);
  for (int i = 0; i < cnt && i < 16 && d.npids < VWA_FBDIAG_PIDS; i++) {
    SceUID pid = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
    char name[32] = {0};
    if (pid > 0 && (!n || (sceAppMgrGetNameById(pid, name) >= 0 && !strcmp(name, tid)))) d.pids[d.npids++] = pid;
  }
  /* An auto-suspended app (API 9) is out of AppMgr's reach: end its process directly. */
  HiddenApp hid[VWA_FBDIAG_PIDS];
  int nhid = hidden_apps(n ? tid : NULL, hid), listed = d.npids, ended = 0, r = 0;
  if (listed || !nhid) {
    r = n ? sceAppMgrDestroyAppByName(tid) : sceAppMgrDestroyOtherApp();
    alog("close %s -> 0x%08x", n ? tid : "(all)", r);
    if (r < 0 && !nhid) { sess_reply(s, "ERR close 0x%08x", r); return; }
  }
  char note[64] = "";
  for (int i = 0; i < nhid; i++) {
    int k = vwaKKillProcess(hid[i].pid);
    alog("close: suspended %s pid 0x%x (status 0x%x) kill -> 0x%08x", hid[i].tid, hid[i].pid, hid[i].status, k);
    if (k < 0) { sess_reply(s, "ERR close: suspended %s pid 0x%x kill 0x%08x", hid[i].tid, hid[i].pid, k); return; }
    if (d.npids < VWA_FBDIAG_PIDS) d.pids[d.npids++] = hid[i].pid;
    if (!ended++) snprintf(note, sizeof(note), " (ended suspended %s)", hid[i].tid);
  }
  if (!d.npids || !agent_kernel_ok() || g_kinfo.api < 8) { sess_reply(s, "OK closed%s", note); return; }
  int alive = 0;
  for (int t = 0; t < 100; t++) {
    if (vwaKFbDiag(&d) < 0) { alive = 0; break; }
    alive = 0;
    for (unsigned int i = 0; i < d.npids; i++) if (d.proc_ret[i] >= 0) alive = d.pids[i];
    if (!alive) break;
    sceKernelDelayThread(100 * 1000);
  }
  if (alive) {
    alog("close %s: pid 0x%x still exiting after 10 s", n ? tid : "(all)", alive);
    sess_reply(s, "OK closed%s (pid 0x%x still exiting after 10 s)", note, alive);
  } else sess_reply(s, "OK closed%s", note);
}

static void h_uri(Sess *s, char *arg) {
  if (!*arg || strlen(arg) > 400) { sess_reply(s, "ERR usage: uri URI"); return; }
  int r = sceAppMgrLaunchAppByUri(0xFFFFF, arg);
  if (r < 0) r = sceAppMgrLaunchAppByUri(0x20000, arg);
  alog("uri %s -> 0x%08x", arg, r);
  sess_reply(s, r < 0 ? "ERR 0x%08x" : "OK 0x%08x", r);
}

static void press(Sess *s, char *arg, int hold_only) {
  char bt[96], ms_s[16], bad[24];
  const char *p = arg;
  if (!agent_kernel_ok()) { sess_reply(s, "ERR kernel module missing"); return; }
  int n = tok_next(&p, bt, sizeof(bt)), m = tok_next(&p, ms_s, sizeof(ms_s));
  uint32_t mask, ms = 120;
  if (n <= 0) { sess_reply(s, "ERR usage: %s BUTTONS [ms]", hold_only ? "hold" : "press"); return; }
  if (parse_buttons(bt, &mask, bad, sizeof(bad)) < 0) { sess_reply(s, "ERR unknown button '%s'", bad); return; }
  if (m < 0 || (m > 0 && (parse_uint(ms_s, 60000, &ms) < 0 || !ms)) || tok_next(&p, ms_s, sizeof(ms_s)) != 0) {
    sess_reply(s, "ERR ms is 1..60000");
    return;
  }
  if (ms < 20) ms = 20;
  int r = vwaKSetButtons(mask, ms);
  if (r <= 0) { sess_reply(s, "ERR no SceCtrl hook installed (0x%08x)", r); return; }
  if (!hold_only) sceKernelDelayThread(ms * 1000 + 50 * 1000);   /* "press" returns after release */
  sess_reply(s, "OK 0x%x %ums hooks=0x%x", (unsigned)mask, (unsigned)ms, r);
}
static void h_press(Sess *s, char *arg) { press(s, arg, 0); }
static void h_hold(Sess *s, char *arg) { press(s, arg, 1); }
static void h_release(Sess *s, char *arg) {
  if (*arg) { sess_reply(s, "ERR usage: release"); return; }
  if (agent_kernel_ok()) vwaKSetButtons(0, 0);
  sess_reply(s, "OK released");
}

/* touch X Y [ms] [back]                    tap at screen pixel (X,Y), finger down for ms (default 100)
 * swipe X0 Y0 X1 Y1 [ms] [hold] [pre] [back] drag over ms (default 300), stay hold ms (default 50)
 * Screen pixels (960x544) are doubled to panel units. Replies after the finger lifts. */
static void touch(Sess *s, char *arg, int swipe) {
  if (!agent_kernel_ok()) { sess_reply(s, "ERR kernel module missing"); return; }
  uint32_t v[7] = {0};
  int n = 0, back = 0, t;
  char tok[16];
  const char *p = arg;
  const char *usage = swipe ? "ERR usage: swipe X0 Y0 X1 Y1 [ms] [hold] [pre] [back]" : "ERR usage: touch X Y [ms] [back]";
  int maxn = swipe ? 7 : 3;
  while ((t = tok_next(&p, tok, sizeof(tok))) != 0) {
    if (t < 0 || back) { sess_reply(s, "%s", usage); return; }
    if (!strcmp(tok, "back")) { back = 1; continue; }
    if (n >= maxn || parse_uint(tok, 0xFFFFFFFFu, &v[n]) < 0) { sess_reply(s, "ERR bad argument '%s'", tok); return; }
    n++;
  }
  uint32_t x0, y0, x1, y1, move, hold, pre;
  if (swipe) {
    if (n < 4) { sess_reply(s, "%s", usage); return; }
    x0 = v[0]; y0 = v[1]; x1 = v[2]; y1 = v[3];
    move = n > 4 ? v[4] : 300;
    hold = n > 5 ? v[5] : 50;
    pre = n > 6 ? v[6] : 150;     /* rest on the start point first, as a real finger does */
  } else {
    if (n < 2) { sess_reply(s, "%s", usage); return; }
    x0 = x1 = v[0]; y0 = y1 = v[1];
    move = 0;
    pre = 0;
    hold = n > 2 ? v[2] : 100;
  }
  if (x0 > 959 || x1 > 959 || y0 > 543 || y1 > 543) { sess_reply(s, "ERR coordinates are screen pixels 0..959, 0..543"); return; }
  if (move > 10000 || hold > 60000 || pre > 5000) { sess_reply(s, "ERR duration too long"); return; }
  if (!touch_enabled()) {
    sess_reply(s, "ERR E_UNVALIDATED touch injection is validated for SceTouch NID 0x%08x only (this is 0x%08x); "
                  "create ux0:data/vwagent/allow_unvalidated on the console to override",
               VWA_SCETOUCH_NID_VALIDATED, g_kinfo.scetouch_nid);
    return;
  }
  unsigned int ph = (back ? 1 : 0) | (hold << 8) | (g_allow_unvalidated ? VWA_TOUCH_ALLOW_UNVALIDATED : 0);
  int r = vwaKTouch(ph, (x0 * 2) | ((y0 * 2) << 16), (x1 * 2) | ((y1 * 2) << 16), move | (pre << 16));
  if (r == VWA_KERR_UNVALIDATED) { sess_reply(s, "ERR E_UNVALIDATED touch injection refused by the kernel module (SceTouch build not validated)"); return; }
  if (r <= 0) { sess_reply(s, "ERR no SceTouch hook installed (0x%08x)", r); return; }
  sceKernelDelayThread((pre + move + hold + 60) * 1000);   /* reply after the finger lifts */
  sess_reply(s, "OK %s (%u,%u)->(%u,%u) %u+%u+%ums hooks=0x%x", back ? "back" : "front", (unsigned)x0, (unsigned)y0,
             (unsigned)x1, (unsigned)y1, (unsigned)pre, (unsigned)move, (unsigned)hold, r);
}
static void h_touch(Sess *s, char *arg) { touch(s, arg, 0); }
static void h_swipe(Sess *s, char *arg) { touch(s, arg, 1); }

static void h_reboot(Sess *s, char *arg) {
  if (*arg) { sess_reply(s, "ERR usage: reboot"); return; }
  alog("reboot requested");
  log_flush();
  sess_reply(s, "OK rebooting");
  sceKernelDelayThread(500 * 1000);
  scePowerRequestColdReset();
}

static void h_disable(Sess *s, char *arg) {
  flag_write_int("disabled", 1);
  alog("disabled from the next boot");
  sess_reply(s, flag_exists("disabled") ? "OK disabled from the next boot (servers keep running until then)" : "ERR could not write the flag");
}
static void h_enable(Sess *s, char *arg) {
  flag_remove("disabled");
  sess_reply(s, flag_exists("disabled") ? "ERR could not remove the flag" : "OK enabled");
}

static void h_log(Sess *s, char *arg) { alog("client: %s", arg); sess_reply(s, "OK"); }

static void h_measure(Sess *s, char *arg) {
  if (!*arg || !strcmp(arg, "status")) {
    LogStats ls;
    log_stats(&ls);
    sess_reply(s, "OK {\"measure\":%s,\"deferred\":%u,\"dropped\":%u,\"buffered\":%u}", log_measuring() ? "true" : "false",
               ls.lines_deferred, ls.lines_dropped, ls.buffered_bytes);
    return;
  }
  int on = !strcmp(arg, "on");
  if (!on && strcmp(arg, "off")) { sess_reply(s, "ERR usage: measure [on|off|status]"); return; }
  if (!sess_need_scope(s, SC_CONTROL) || !sess_need_global(s, NULL)) return;
  if (on) alog("measurement mode on: log lines deferred to RAM");
  log_measure(on);
  if (!on) alog("measurement mode off");
  sess_reply(s, "OK %s", on ? "on" : "off");
}

static int parse_sums(const char *t, uint32_t *size, uint32_t *crc) {   /* "<size>:<crc hex8>" */
  char a[16], b[12];
  const char *c = strchr(t, ':');
  if (!c || c - t >= (int)sizeof(a) || strlen(c + 1) != 8) return -1;
  memcpy(a, t, c - t);
  a[c - t] = 0;
  str_copy(b, "0x", sizeof(b));
  memcpy(b + 2, c + 1, 9);
  return parse_uint(a, 0xFFFFFFFFu, size) < 0 || parse_uint(b, 0xFFFFFFFFu, crc) < 0 ? -1 : 0;
}

static void h_update(Sess *s, char *arg) {
  char sub[12], a[24], k[24], u[24];
  const char *p = arg;
  int n = tok_next(&p, sub, sizeof(sub));
  char b[512];
  JBuf j;
  jb_init(&j, b, sizeof(b));
  if (n <= 0 || !strcmp(sub, "status")) {
    jb_add(&j, "{\"version\":\"%s\",\"build\":", VWA_VERSION_STR);
    jb_str(&j, VWA_BUILD_ID);
    jb_add(&j, ",\"kernel\":");
    kernel_json(&j);
    jb_add(&j, ",\"loader\":");
    loader_json(&j);
    jb_add(&j, ",\"health\":");
    health_json(&j);
    jb_add(&j, "}");
    reply_json(s, &j);
    return;
  }
  if (!sess_need_scope(s, SC_MAINT) || !sess_need_global(s, NULL)) return;
  VwaLdrInfo li;
  memset(&li, 0, sizeof(li));
  li.size = sizeof(li);
  if (vwaLdrInfo(&li) < 0 || !li.version) { sess_reply(s, "ERR E_NO_LOADER this install has no A/B loader (install.py migrate)"); return; }
  int r;
  if (!strcmp(sub, "stage")) {
    LdrSums sums;
    memset(&sums, 0, sizeof(sums));
    if (tok_next(&p, a, sizeof(a)) != 1 || (a[0] != 'a' && a[0] != 'b') || tok_next(&p, k, sizeof(k)) <= 0 ||
        tok_next(&p, u, sizeof(u)) <= 0 || parse_sums(k, &sums.ksize, &sums.kcrc) < 0 || parse_sums(u, &sums.usize, &sums.ucrc) < 0) {
      sess_reply(s, "ERR usage: update stage a|b KSIZE:KCRC USIZE:UCRC");
      return;
    }
    sums.set = 1;
    r = vwaLdrStage((unsigned)a[0], &sums);
    alog("update: stage %c -> %d", a[0], r);
    if (r == -2) { sess_reply(s, "ERR E_VERIFY slot %c files do not match the given sizes/CRCs", a[0]); return; }
  } else if (!strcmp(sub, "commit")) { r = vwaLdrCommit(); alog("update: commit -> %d", r); }
  else if (!strcmp(sub, "rollback")) { r = vwaLdrRollback(); alog("update: rollback -> %d", r); }
  else { sess_reply(s, "ERR usage: update [status|stage a|b KS:KC US:UC|commit|rollback]"); return; }
  if (r < 0) { sess_reply(s, "ERR E_LOADER %s refused (%d)", sub, r); return; }
  memset(&li, 0, sizeof(li));
  li.size = sizeof(li);
  vwaLdrInfo(&li);
  sess_reply(s, "OK {\"done\":%s,\"active\":\"%c\",\"pending\":\"%c\",\"booted\":\"%c\",\"seq\":%u}", r ? "true" : "false",
             li.active, li.pending, li.booted ? li.booted : '-', li.seq);
}

/* Every credential store change (pair, revoke, authmode) is one auth_change: one lock, created with g_auth
 * at start, around read - modify - save, so concurrent changes cannot lose each other. g_auth only changes
 * once the new text is saved. */
static char store_text[4096];
static int store_change(int (*fn)(AuthStore *, const void *), const void *arg) {
  return auth_change(&g_auth, &g_auth_scratch, store_text, sizeof(store_text), fn, arg, auth_store_commit);
}
typedef struct { const char *id; uint32_t sc; const uint8_t *secret; const char *label; } PairArg;
static int do_pair(AuthStore *a, const void *arg) {
  const PairArg *pa = arg;
  return auth_add(a, pa->id, pa->sc, pa->secret, pa->label);
}

/* the credential store is changed by writing the new text first; g_auth only changes once it is saved */
static void h_pair(Sess *s, char *arg) {
  char id[AUTH_ID + 2], sc_s[40];
  const char *p = arg;
  uint32_t sc;
  if (tok_next(&p, id, sizeof(id)) <= 0 || !auth_id_ok(id) || tok_next(&p, sc_s, sizeof(sc_s)) <= 0 || scopes_parse(sc_s, &sc) < 0 || !sc) {
    sess_reply(s, "ERR usage: pair ID SCOPES [LABEL]  (ID: 1-15 of a-z 0-9 _ -; SCOPES: observe,control,maint or all)");
    return;
  }
  while (*p == ' ') p++;
  uint8_t secret[AUTH_SECRET];
  if (sceKernelGetRandomNumber(secret, sizeof(secret)) < 0) { sess_reply(s, "ERR E_INTERNAL no random source"); return; }
  PairArg pa = {id, sc, secret, p};
  int r = store_change(do_pair, &pa);
  if (r == -2) { sess_reply(s, "ERR E_EXISTS key id '%s' exists (revoke it first)", id); return; }
  if (r < 0) { sess_reply(s, "ERR E_SAVE could not save the credential store (%d); nothing changed", r); return; }
  char hex[2 * AUTH_SECRET + 1];
  hex_encode(secret, AUTH_SECRET, hex);
  memset(secret, 0, sizeof(secret));
  alog("access: paired '%s' (%s)", id, sc_s);
  sess_reply(s, "OK {\"id\":\"%s\",\"scopes\":\"%s\",\"secret\":\"%s\"}", id, sc_s, hex);
  memset(hex, 0, sizeof(hex));
  memset(s->reply, 0, sizeof(s->reply));
}

static void h_keys(Sess *s, char *arg) {
  char b[1500], sc[40];
  auth_list(&g_auth, b, sizeof(b));
  scopes_str(auth_anon(&g_auth), sc, sizeof(sc));
  char out[1600];
  JBuf j;
  jb_init(&j, out, sizeof(out));
  jb_add(&j, "{\"anon\":\"%s\",\"keys\":%s}", sc, b);
  reply_json(s, &j);
}

static int do_revoke(AuthStore *a, const void *id) { return auth_revoke(a, (const char *)id); }
static int do_anon(AuthStore *a, const void *sc) { return auth_set_anon(a, *(const uint32_t *)sc); }

static void h_revoke(Sess *s, char *arg) {
  if (!auth_id_ok(arg)) { sess_reply(s, "ERR usage: revoke ID"); return; }
  int r = store_change(do_revoke, arg);
  if (r == -1) sess_reply(s, "ERR E_UNKNOWN no key '%s'", arg);
  else if (r == -2) sess_reply(s, "ERR E_LOCKOUT '%s' is the last maintenance key while unauthenticated sessions lack maint", arg);
  else if (r < 0) sess_reply(s, "ERR E_SAVE could not save the credential store (%d); nothing changed", r);
  else { alog("access: revoked '%s'", arg); sess_reply(s, "OK revoked %s", arg); }
}

static void h_authmode(Sess *s, char *arg) {
  char sc[40];
  if (!*arg) {
    scopes_str(auth_anon(&g_auth), sc, sizeof(sc));
    sess_reply(s, "OK {\"anon\":\"%s\",\"store\":\"%s\",\"keys\":%d}", sc, g_auth_state == 1 ? "loaded" : g_auth_state == -2 ? "no-card-observe" : g_auth_state < 0 ? "failed-closed" : "legacy",
               auth_count(&g_auth, 0));
    return;
  }
  uint32_t anon;
  if (!strcmp(arg, "legacy")) anon = SC_ALL;
  else if (!strcmp(arg, "observe")) anon = SC_OBSERVE;
  else if (!strcmp(arg, "enforce")) anon = 0;
  else { sess_reply(s, "ERR usage: authmode [legacy|observe|enforce]"); return; }
  if (!sess_need_scope(s, SC_MAINT) || !sess_need_global(s, NULL)) return;
  if (anon != SC_ALL && !s->authed) { sess_reply(s, "ERR E_AUTH authenticate with a maint key first: it proves the key works before others are locked out"); return; }
  int r = store_change(do_anon, &anon);
  if (r == -1) { sess_reply(s, "ERR E_LOCKOUT pair a key with maint scope first"); return; }
  if (r < 0) { sess_reply(s, "ERR E_SAVE could not save the credential store (%d); nothing changed", r); return; }
  alog("access: unauthenticated scopes -> %s", arg);
  sess_reply(s, "OK %s", arg);
}

static cmd_fn const FNS[CMD_COUNT] = {
  [CMD_HELLO] = h_hello, [CMD_AUTH] = h_auth, [CMD_PING] = h_ping, [CMD_HELP] = h_help, [CMD_QUIT] = h_quit,
  [CMD_STATE] = h_state, [CMD_STATS] = h_stats, [CMD_CAPS] = h_caps, [CMD_DIAG] = h_diag, [CMD_TOUCHDIAG] = h_touchdiag,
  [CMD_SCREENSHOT] = h_screenshot, [CMD_CAPTURE] = h_capture, [CMD_TOUCHREC] = h_touchrec, [CMD_REQ] = h_req,
  [CMD_OWN] = h_own, [CMD_SCREEN] = h_screen, [CMD_KEEPAWAKE] = h_keepawake, [CMD_LAUNCH] = h_launch,
  [CMD_CLOSE] = h_close, [CMD_URI] = h_uri, [CMD_PRESS] = h_press, [CMD_HOLD] = h_hold, [CMD_RELEASE] = h_release,
  [CMD_TOUCH] = h_touch, [CMD_SWIPE] = h_swipe, [CMD_REBOOT] = h_reboot, [CMD_DISABLE] = h_disable,
  [CMD_ENABLE] = h_enable, [CMD_LOG] = h_log, [CMD_MEASURE] = h_measure, [CMD_UPDATE] = h_update, [CMD_PAIR] = h_pair,
  [CMD_KEYS] = h_keys, [CMD_REVOKE] = h_revoke, [CMD_AUTHMODE] = h_authmode, [CMD_FBDIAG] = h_fbdiag};

static DispatchCtx DCTX = {&g_rt, &g_own, &g_auth, agent_now};

static int session(SceSize args, void *argp) {
  int sock = *(int *)argp;
  SceUID uid;
  struct { Sess s; LineBuf in; char line[LINE_BUF]; } *m = block_alloc(&uid, sizeof(*m));
  if (m) {
    memset(m, 0, sizeof(*m));
    m->s.sock = sock;
    m->s.send = sess_send;
    m->s.scopes = auth_anon(&g_auth);
    sock_timeout(sock, 900);   /* idle sessions free their slot; host clients reconnect on their own */
    int one = 1;
    sceNetSetsockopt(sock, SCE_NET_IPPROTO_TCP, SCE_NET_TCP_NODELAY, &one, sizeof(one));
    for (;;) {
      int n = line_read(&m->in, net_recv_fn, &sock, m->line, sizeof(m->line));
      if (n == LINE_EOF) break;
      __atomic_add_fetch(&g_stats.cmd_lines, 1, __ATOMIC_RELAXED);
      stats_add(&g_stats.cmd_bytes_in, n > 0 ? (uint64_t)n + 1 : 1);
      agent_touch();
      uint64_t out0 = m->s.bytes_out;
      if (n < 0) dispatch_bad_line(&m->s, n);
      else if (dispatch_line(&m->s, &DCTX, m->line, FNS) < 0) { stats_add(&g_stats.cmd_bytes_out, m->s.bytes_out - out0); break; }
      stats_add(&g_stats.cmd_bytes_out, m->s.bytes_out - out0);
    }
    memset(&m->s, 0, sizeof(m->s));     /* tokens and nonces */
    block_free(uid);
  }
  sceNetSocketClose(sock);
  stats_add(&g_stats.clocks_cmd_sessions, thread_clocks(sceKernelGetThreadId()));
  __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
  return sceKernelExitDeleteThread(0);
}

int cmd_server(SceSize args, void *argp) {
  for (;;) {
    int err = 0, ls = tcp_listen(VWA_CMD_PORT, 4, &err);
    if (ls < 0) {
      g_health.cmd_listen_err = err;
      sceKernelDelayThread(2000000);
      continue;
    }
    g_health.cmd_listening = 1;
    alog("cmd: listening on %d", VWA_CMD_PORT);
    for (;;) {
      SceNetSockaddrIn a;
      unsigned int al = sizeof(a);
      int c = sceNetAccept(ls, (SceNetSockaddr *)&a, &al);
      if (c < 0) { alog("cmd: accept 0x%08x, restarting listener", c); break; }
      if (__atomic_add_fetch(&sessions, 1, __ATOMIC_SEQ_CST) > MAX_SESSIONS ||
          spawn("vwa_cmd_s", session, (void *)c, 0x6000) < 0) {
        __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&g_stats.cmd_refused_sessions, 1, __ATOMIC_RELAXED);
        send_fmt(c, "ERR too many sessions\n");
        sceNetSocketClose(c);
      } else __atomic_add_fetch(&g_stats.cmd_sessions_total, 1, __ATOMIC_RELAXED);
    }
    g_health.cmd_listening = 0;
    sceNetSocketClose(ls);
    sceKernelDelayThread(1000000);
  }
  return 0;
}

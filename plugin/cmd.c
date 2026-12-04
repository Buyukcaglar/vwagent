/*
 * Command server: one text command per line, one reply line per command.
 *   success: "OK <text or JSON>"      failure: "ERR <message>"
 *   binary:  "OK <nbytes> <JSON>" followed by exactly nbytes of payload (screenshot)
 * See README.md for the command list.
 */
#include "util.h"
#include "agent.h"
#include "../common/vwagent.h"
#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/devctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/power.h>

#define MAX_SESSIONS 6   /* several host sessions share the console; each costs a 24 KiB stack in SceShell */
static volatile int sessions;

static const struct { const char *name; unsigned int bit; } BUTTONS[] = {
  {"select", SCE_CTRL_SELECT}, {"start", SCE_CTRL_START}, {"up", SCE_CTRL_UP}, {"right", SCE_CTRL_RIGHT},
  {"down", SCE_CTRL_DOWN}, {"left", SCE_CTRL_LEFT}, {"l", SCE_CTRL_LTRIGGER}, {"r", SCE_CTRL_RTRIGGER},
  {"l2", SCE_CTRL_L2}, {"r2", SCE_CTRL_R2}, {"l1", SCE_CTRL_L1}, {"r1", SCE_CTRL_R1}, {"l3", SCE_CTRL_L3},
  {"r3", SCE_CTRL_R3}, {"triangle", SCE_CTRL_TRIANGLE}, {"circle", SCE_CTRL_CIRCLE}, {"cross", SCE_CTRL_CROSS},
  {"square", SCE_CTRL_SQUARE}, {"ps", SCE_CTRL_PSBUTTON}, {"volup", SCE_CTRL_VOLUP},
  {"voldown", SCE_CTRL_VOLDOWN}, {"power", SCE_CTRL_POWER}, {NULL, 0}};

/* "cross+up" -> mask; 0 if any name is unknown */
static unsigned int parse_buttons(const char *s, char *bad, int badcap) {
  unsigned int mask = 0;
  char tok[16];
  while (*s && *s != ' ') {
    int n = 0;
    while (*s && *s != ' ' && *s != '+' && n < (int)sizeof(tok) - 1) tok[n++] = *s++;
    tok[n] = 0;
    if (*s == '+') s++;
    if (tok[0] == '0' && tok[1] == 'x') { mask |= (unsigned int)parse_u64(tok, NULL); continue; }
    int i;
    for (i = 0; BUTTONS[i].name; i++)
      if (!strcmp(tok, BUTTONS[i].name)) break;
    if (!BUTTONS[i].name) { str_copy(bad, tok, badcap); return 0; }
    mask |= BUTTONS[i].bit;
  }
  return mask;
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

static void cmd_state(int s) {
  char j[1536];
  int n = 0;
  unsigned long long up = now_us() / 1000;
  n += snprintf(j + n, sizeof(j) - n, "{\"version\":\"%s\",\"kernel\":%d,\"uptime_ms\":%llu,", VWA_VERSION_STR,
                agent_kernel_ok() ? vwaKApiVersion() : 0, up);
  n += snprintf(j + n, sizeof(j) - n, "\"battery\":%d,\"charging\":%d,\"battery_temp\":%d,\"keepawake\":%d,\"screen_hold_s\":%d,",
                scePowerGetBatteryLifePercent(), scePowerIsBatteryCharging() ? 1 : 0, scePowerGetBatteryTemp(),
                agent_keepawake(), agent_screen_hold_left());
  VwaFbInfo fi;
  char tid[32];
  if (fb_info(&fi) >= 0) {
    titleid_of_pid(fi.pid, tid, sizeof(tid));
    n += snprintf(j + n, sizeof(j) - n,
                  "\"foreground\":\"%s\",\"fb\":{\"pid\":%d,\"w\":%u,\"h\":%u,\"pitch\":%u,\"format\":%u,\"vblank\":%u},",
                  tid, fi.pid, fi.width, fi.height, fi.pitch, fi.pixelformat, fi.vblankcount);
  } else n += snprintf(j + n, sizeof(j) - n, "\"foreground\":null,\"fb\":null,");
  n += snprintf(j + n, sizeof(j) - n, "\"apps\":[");
  SceInt32 ids[16];
  int cnt = sceAppMgrGetRunningAppIdListForShell(ids, 16);
  for (int i = 0; i < cnt && i < 16; i++) {
    SceUID pid = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
    titleid_of_pid(pid, tid, sizeof(tid));
    n += snprintf(j + n, sizeof(j) - n, "%s{\"titleid\":\"%s\",\"pid\":%d,\"appid\":%d}", i ? "," : "", tid, pid, ids[i]);
  }
  n += snprintf(j + n, sizeof(j) - n, "],");
  struct { unsigned long long max, free; unsigned int cluster; void *unk; } df;
  memset(&df, 0, sizeof(df));
  if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &df, sizeof(df)) >= 0)
    n += snprintf(j + n, sizeof(j) - n, "\"ux0\":{\"free\":%llu,\"total\":%llu},", df.free, df.max);
  n += snprintf(j + n, sizeof(j) - n, "\"ftp_sessions\":%d}", ftp_sessions());
  send_fmt(s, "OK %s\n", j);
}

static void cmd_screenshot(int s) {
  VwaFbInfo fi;
  if (fb_info(&fi) < 0) { send_fmt(s, "ERR no framebuffer (kernel module %s)\n", agent_kernel_ok() ? "ok" : "missing"); return; }
  if (!fi.width || !fi.height || fi.width > 4096 || fi.height > 4096) { send_fmt(s, "ERR bad framebuffer size\n"); return; }
  SceUID uid;
  unsigned int row = fi.width * 4, strip = (64 * 1024) / row;
  char *buf = block_alloc(&uid, strip * row);
  if (!buf) { send_fmt(s, "ERR out of memory\n"); return; }
  char tid[32];
  titleid_of_pid(fi.pid, tid, sizeof(tid));
  unsigned int total = row * fi.height;
  unsigned int n0 = fi.height < strip ? fi.height : strip;
  int got = vwaKFbRead(VWA_Y0_ROWS(0, n0), fi.width, buf, n0 * row);   /* read the first strip before promising data */
  if (got < (int)(n0 * row)) {
    unsigned int d[7] = {0};
    vwaKCtrlStatus(d);
    send_fmt(s, "ERR framebuffer read 0x%08x (probe 0x%08x map 0x%08x row 0x%08x out 0x%08x)\n", got, d[3], d[4], d[5], d[6]);
    block_free(uid);
    return;
  }
  if (send_fmt(s, "OK %u {\"w\":%u,\"h\":%u,\"format\":%u,\"foreground\":\"%s\",\"vblank\":%u}\n", total, fi.width,
               fi.height, fi.pixelformat, tid, fi.vblankcount) < 0) { block_free(uid); return; }
  for (unsigned int y = 0; y < fi.height; y += strip) {
    unsigned int n = fi.height - y < strip ? fi.height - y : strip;
    if (y) got = vwaKFbRead(VWA_Y0_ROWS(y, n), fi.width, buf, n * row);
    if (got < (int)(n * row)) memset(buf + (got > 0 ? got : 0), 0, n * row - (got > 0 ? got : 0)); /* keep the length */
    if (send_all(s, buf, n * row) < 0) break;
  }
  block_free(uid);
}

static void cmd_launch(int s, char *arg) {
  char tid[16] = {0}, uri[160];
  int keep = 0;
  int n = 0;
  while (*arg && *arg != ' ' && n < 15) tid[n++] = *arg++;
  str_upper(tid);
  while (*arg == ' ') arg++;
  if (!strncmp(arg, "keep", 4)) keep = 1;
  if (n != 9) { send_fmt(s, "ERR usage: launch TITLEID [keep]\n"); return; }
  if (!keep) {
    int r = sceAppMgrDestroyOtherApp();
    if (r >= 0) sceKernelDelayThread(800 * 1000);
  }
  snprintf(uri, sizeof(uri), "psgm:play?titleid=%s", tid);
  int r = sceAppMgrLaunchAppByUri(0xFFFFF, uri);
  if (r < 0) r = sceAppMgrLaunchAppByUri(0x20000, uri);
  alog("launch %s -> 0x%08x", tid, r);
  if (r < 0) send_fmt(s, "ERR launch 0x%08x\n", r);
  else send_fmt(s, "OK launched %s\n", tid);
}

static void cmd_close(int s, char *arg) {
  int r;
  if (*arg) {
    str_upper(arg);
    r = sceAppMgrDestroyAppByName(arg);
  } else r = sceAppMgrDestroyOtherApp();
  alog("close %s -> 0x%08x", *arg ? arg : "(all)", r);
  if (r < 0) send_fmt(s, "ERR close 0x%08x\n", r);
  else send_fmt(s, "OK closed\n");
}

static void cmd_press(int s, char *arg, int hold_only) {
  char bad[16];
  if (!agent_kernel_ok()) { send_fmt(s, "ERR kernel module missing\n"); return; }
  unsigned int mask = parse_buttons(arg, bad, sizeof(bad));
  if (!mask) { send_fmt(s, "ERR unknown button '%s'\n", bad); return; }
  while (*arg && *arg != ' ') arg++;
  unsigned int ms = *arg ? (unsigned int)parse_u64(arg, NULL) : 120;
  if (ms < 20) ms = 20;
  if (ms > 60000) ms = 60000;
  int r = vwaKSetButtons(mask, ms);
  if (r <= 0) { send_fmt(s, "ERR no SceCtrl hook installed (0x%08x)\n", r); return; }
  if (!hold_only) sceKernelDelayThread(ms * 1000 + 50 * 1000);   /* "press" returns after release */
  send_fmt(s, "OK 0x%x %ums hooks=0x%x\n", mask, ms, r);
}

/* touch X Y [ms] [back]            tap at screen pixel (X,Y), finger down for ms (default 100)
 * swipe X0 Y0 X1 Y1 [ms] [hold] [back]   drag over ms (default 300), stay hold ms (default 50)
 * Screen pixels (960x544) are doubled to panel units. Replies after the finger lifts. */
static void cmd_touch(int s, char *arg, int swipe) {
  if (!agent_kernel_ok()) { send_fmt(s, "ERR kernel module missing\n"); return; }
  unsigned int v[7] = {0};   /* swipe: X0 Y0 X1 Y1 ms hold pre */
  int n = 0, back = 0;
  const char *p = arg;
  while (*p && n < 7) {
    while (*p == ' ') p++;
    if (!*p) break;
    if (!strncmp(p, "back", 4)) { back = 1; p += 4; continue; }
    if (*p < '0' || *p > '9') { send_fmt(s, "ERR bad argument '%s'\n", p); return; }
    v[n++] = (unsigned int)parse_u64(p, &p);
  }
  while (*p == ' ') p++;
  if (!strncmp(p, "back", 4)) back = 1;
  unsigned int x0, y0, x1, y1, move, hold, pre;
  if (swipe) {
    if (n < 4) { send_fmt(s, "ERR usage: swipe X0 Y0 X1 Y1 [ms] [hold] [pre] [back]\n"); return; }
    x0 = v[0]; y0 = v[1]; x1 = v[2]; y1 = v[3];
    move = n > 4 ? v[4] : 300;
    hold = n > 5 ? v[5] : 50;
    pre = n > 6 ? v[6] : 150;     /* rest on the start point first, as a real finger does */
  } else {
    if (n < 2) { send_fmt(s, "ERR usage: touch X Y [ms] [back]\n"); return; }
    x0 = x1 = v[0]; y0 = y1 = v[1];
    move = 0;
    pre = 0;
    hold = n > 2 ? v[2] : 100;
  }
  if (x0 > 959 || x1 > 959 || y0 > 543 || y1 > 543) { send_fmt(s, "ERR coordinates are screen pixels 0..959, 0..543\n"); return; }
  if (move > 10000 || hold > 60000 || pre > 5000) { send_fmt(s, "ERR duration too long\n"); return; }
  int r = vwaKTouch((back ? 1 : 0) | (hold << 8), (x0 * 2) | ((y0 * 2) << 16), (x1 * 2) | ((y1 * 2) << 16), move | (pre << 16));
  if (r <= 0) { send_fmt(s, "ERR no SceTouch hook installed (0x%08x)\n", r); return; }
  sceKernelDelayThread((pre + move + hold + 60) * 1000);   /* reply after the finger lifts */
  send_fmt(s, "OK %s (%u,%u)->(%u,%u) %u+%u+%ums hooks=0x%x\n", back ? "back" : "front", x0, y0, x1, y1, pre, move, hold, r);
}

static int session(SceSize args, void *argp) {
  int s = *(int *)argp;
  LineReader *in;
  SceUID uid;
  in = block_alloc(&uid, sizeof(LineReader));
  if (in) {
    memset(in, 0, sizeof(*in));
    in->s = s;
    sock_timeout(s, 900);   /* idle sessions free their slot; host clients reconnect on their own */
    int one = 1;
    sceNetSetsockopt(s, SCE_NET_IPPROTO_TCP, SCE_NET_TCP_NODELAY, &one, sizeof(one));
    char line[512];
    while (read_line(in, line, sizeof(line)) >= 0) {
      char *arg = strchr(line, ' ');
      if (arg) { *arg++ = 0; while (*arg == ' ') arg++; }
      else arg = "";
      agent_touch();
      if (!strcmp(line, "ping")) send_fmt(s, "OK pong %s kernel=%d\n", VWA_VERSION_STR, agent_kernel_ok());
      else if (!strcmp(line, "state")) cmd_state(s);
      else if (!strcmp(line, "screenshot")) cmd_screenshot(s);
      else if (!strcmp(line, "launch")) cmd_launch(s, arg);
      else if (!strcmp(line, "uri")) {
        int r = sceAppMgrLaunchAppByUri(0xFFFFF, arg);
        if (r < 0) r = sceAppMgrLaunchAppByUri(0x20000, arg);
        send_fmt(s, r < 0 ? "ERR 0x%08x\n" : "OK 0x%08x\n", r);
      }
      else if (!strcmp(line, "close")) cmd_close(s, arg);
      else if (!strcmp(line, "press")) cmd_press(s, arg, 0);
      else if (!strcmp(line, "hold")) cmd_press(s, arg, 1);
      else if (!strcmp(line, "screen")) {
        if (!strncmp(arg, "hold", 4)) {
          const char *a = arg + 4;
          while (*a == ' ') a++;
          send_fmt(s, "OK %d\n", *a ? agent_screen_hold((int)parse_u64(a, NULL)) : agent_screen_hold_left());
        } else {
          int r = !strcmp(arg, "off") ? scePowerRequestDisplayOff() : scePowerRequestDisplayOn();
          send_fmt(s, r < 0 ? "ERR 0x%08x\n" : "OK 0x%08x\n", r);
        }
      }
      else if (!strcmp(line, "touch")) cmd_touch(s, arg, 0);
      else if (!strcmp(line, "swipe")) cmd_touch(s, arg, 1);
      else if (!strcmp(line, "release")) {
        if (agent_kernel_ok()) vwaKSetButtons(0, 0);
        send_fmt(s, "OK released\n");
      }
      else if (!strcmp(line, "keepawake")) {
        const char *rest = arg;
        int mode = *arg ? (int)parse_u64(arg, &rest) : -1;
        while (rest && *rest == ' ') rest++;
        if (*arg && agent_set_keepawake(mode, rest && !strncmp(rest, "force", 5)) < 0)
          send_fmt(s, "ERR keepawake 0 needs 'force' (the console would suspend and leave the network)\n");
        else send_fmt(s, "OK %d\n", agent_keepawake());
      }
      else if (!strcmp(line, "reboot")) {
        alog("reboot requested");
        send_fmt(s, "OK rebooting\n");
        sceKernelDelayThread(500 * 1000);
        scePowerRequestColdReset();
      }
      else if (!strcmp(line, "disable")) {
        flag_write_int("disabled", 1);
        alog("disabled from the next boot");
        send_fmt(s, "OK disabled from the next boot (servers keep running until then)\n");
      }
      else if (!strcmp(line, "enable")) { flag_remove("disabled"); send_fmt(s, "OK enabled\n"); }
      else if (!strcmp(line, "log")) {
        alog("client: %s", arg);
        send_fmt(s, "OK\n");
      }
      else if (!strcmp(line, "diag")) {
        unsigned int d[7] = {0};
        int r = agent_kernel_ok() ? vwaKCtrlStatus(d) : -1;
        send_fmt(s, "OK {\"ret\":%d,\"ctrl_hooks\":\"0x%x\",\"ctrl_total\":%u,\"injected\":\"0x%x\",\"fb_err\":[\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\"]}\n",
                 r, d[0], d[1], d[2], d[3], d[4], d[5], d[6]);
      }
      else if (!strcmp(line, "touchrec")) {
        /* touchrec start | stop | get   (get: binary reply, VWA_TOUCHREC_ENTRY bytes per entry) */
        if (!agent_kernel_ok()) send_fmt(s, "ERR kernel module not available\n");
        else if (!strcmp(arg, "start")) send_fmt(s, "OK %d\n", vwaKTouchRec(1));
        else if (!strcmp(arg, "stop")) send_fmt(s, "OK %d\n", vwaKTouchRec(0));
        else if (!strcmp(arg, "get")) {
          SceUID ru;
          unsigned int sz = VWA_TOUCHREC_ENTRY * VWA_TOUCHREC_MAX;
          void *rb = block_alloc(&ru, sz);
          if (!rb) send_fmt(s, "ERR out of memory\n");
          else {
            int n = vwaKTouchRecGet(rb, sz);
            if (n < 0) send_fmt(s, "ERR 0x%08x\n", n);
            else {
              send_fmt(s, "OK %u {\"n\":%d,\"entry\":%d}\n", n * VWA_TOUCHREC_ENTRY, n, VWA_TOUCHREC_ENTRY);
              send_all(s, rb, n * VWA_TOUCHREC_ENTRY);
            }
            block_free(ru);
          }
        }
        else send_fmt(s, "ERR usage: touchrec start|stop|get\n");
      }
      else if (!strcmp(line, "touchdiag")) {
        unsigned int t[15] = {0};
        int r = agent_kernel_ok() ? vwaKTouchStatus(t) : -1;
        send_fmt(s, "OK {\"ret\":%d,\"touch_hooks\":\"0x%x\",\"calls\":[%u,%u,%u,%u,%u,%u,%u,%u],\"with_data\":%u,\"written\":%u,\"last_ret\":%d,\"driver_cb\":%u,\"driver_calls\":%u,\"driver_written\":%u}\n",
                 r, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], t[10], (int)t[11], t[12], t[13], t[14]);
      }
      else if (!strcmp(line, "help"))
        send_fmt(s, "OK ping state diag touchdiag touchrec screenshot launch close uri press hold release touch swipe screen[ on|off|hold S] keepawake[ 1|0 force] reboot disable enable log quit\n");
      else if (!strcmp(line, "quit")) { send_fmt(s, "OK bye\n"); break; }
      else send_fmt(s, "ERR unknown command '%s'\n", line);
    }
    block_free(uid);
  }
  sceNetSocketClose(s);
  __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
  return sceKernelExitDeleteThread(0);
}

int cmd_server(SceSize args, void *argp) {
  for (;;) {
    int ls = tcp_listen(VWA_CMD_PORT, 4);
    if (ls < 0) { sceKernelDelayThread(2000000); continue; }
    alog("cmd: listening on %d", VWA_CMD_PORT);
    for (;;) {
      SceNetSockaddrIn a;
      unsigned int al = sizeof(a);
      int c = sceNetAccept(ls, (SceNetSockaddr *)&a, &al);
      if (c < 0) { alog("cmd: accept 0x%08x, restarting listener", c); break; }
      if (__atomic_add_fetch(&sessions, 1, __ATOMIC_SEQ_CST) > MAX_SESSIONS ||
          spawn("vwa_cmd_s", session, (void *)c, 0x6000) < 0) {
        __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
        send_fmt(c, "ERR too many sessions\n");
        sceNetSocketClose(c);
      }
    }
    sceNetSocketClose(ls);
    sceKernelDelayThread(1000000);
  }
  return 0;
}

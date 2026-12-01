/*
 * Minimal FTP server (passive mode only), path style compatible with VitaShell's server:
 * "/" lists the devices, "/ux0:/data/x" is "ux0:/data/x". LIST output uses the same
 * "perms 1 owner group size Mon dd hh:mm name" layout, so existing VitaShell-FTP tools work.
 */
#include "util.h"
#include "agent.h"
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>

#define MAX_SESSIONS 4
#define BUF_SIZE (64 * 1024)
#define PATH_MAX_ 512

static volatile int sessions;

typedef struct {
  int ctrl;
  int pasv;            /* listening data socket or -1 */
  char cwd[PATH_MAX_]; /* FTP path, always starts with '/' and never ends with '/' (except root) */
  char rnfr[PATH_MAX_];
  unsigned long long rest;
  char *buf;
  int buf_size;
  SceUID buf_uid;
  LineReader in;
} Ftp;

static const char *DEVICES[] = {"ux0:", "ur0:", "uma0:", "imc0:", "xmc0:", "grw0:", "gro0:", "os0:", "pd0:",
                                "sa0:", "tm0:", "ud0:", "vd0:", "vs0:", "uw0:", "host0:", "sd0:", NULL};
static const char *MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static int reply(Ftp *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int reply(Ftp *f, const char *fmt, ...) {
  char b[PATH_MAX_ + 64];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(b, sizeof(b) - 2, fmt, ap);
  va_end(ap);
  if (n > (int)sizeof(b) - 3) n = sizeof(b) - 3;
  b[n++] = '\r';
  b[n++] = '\n';
  return send_all(f->ctrl, b, n);
}

/* Resolve arg against cwd into a normalised FTP path ("/", "/ux0:", "/ux0:/a/b"). */
static void resolve(const Ftp *f, const char *arg, char *out) {
  char tmp[PATH_MAX_ * 2];
  if (!arg || !*arg) arg = ".";
  if (arg[0] == '/') str_copy(tmp, arg, sizeof(tmp));
  else snprintf(tmp, sizeof(tmp), "%s/%s", f->cwd, arg);
  /* split and fold "." / ".." */
  char *parts[64];
  int np = 0;
  char *p = tmp;
  while (*p && np < 64) {
    while (*p == '/') *p++ = 0;
    if (!*p) break;
    char *start = p;
    while (*p && *p != '/') p++;
    if (*p) *p++ = 0;
    if (!strcmp(start, ".")) continue;
    if (!strcmp(start, "..")) { if (np) np--; continue; }
    parts[np++] = start;
  }
  int n = 0;
  out[0] = 0;
  for (int i = 0; i < np && n < PATH_MAX_ - 2; i++)
    n += snprintf(out + n, PATH_MAX_ - n, "/%s", parts[i]);
  if (!n) str_copy(out, "/", PATH_MAX_);
}

/* FTP path -> Vita path. Returns 0 for "/" (device list). */
static int to_vita(const char *ftp, char *out) {
  if (!strcmp(ftp, "/")) return 0;
  str_copy(out, ftp + 1, PATH_MAX_);
  return 1;
}

static int data_open(Ftp *f) {
  if (f->pasv < 0) return -1;
  SceNetSockaddrIn a;
  unsigned int al = sizeof(a);
  int d = sceNetAccept(f->pasv, (SceNetSockaddr *)&a, &al);
  sceNetSocketClose(f->pasv);
  f->pasv = -1;
  if (d >= 0) sock_timeout(d, 60);
  return d;
}

static void cmd_pasv(Ftp *f) {
  if (f->pasv >= 0) sceNetSocketClose(f->pasv);
  f->pasv = -1;
  int s = sceNetSocket("vwa_pasv", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
  SceNetSockaddrIn a, me;
  memset(&a, 0, sizeof(a));
  a.sin_len = sizeof(a);
  a.sin_family = SCE_NET_AF_INET;
  unsigned int al = sizeof(me);
  if (s < 0 || sceNetBind(s, (SceNetSockaddr *)&a, sizeof(a)) < 0 || sceNetListen(s, 1) < 0 ||
      sceNetGetsockname(s, (SceNetSockaddr *)&a, &al) < 0 ||
      (al = sizeof(me), sceNetGetsockname(f->ctrl, (SceNetSockaddr *)&me, &al)) < 0) {
    if (s >= 0) sceNetSocketClose(s);
    reply(f, "425 Cannot open passive connection");
    return;
  }
  sock_timeout(s, 20);   /* accept() gives up if the client never connects */
  f->pasv = s;
  unsigned char *ip = (unsigned char *)&me.sin_addr.s_addr;
  unsigned short port = sceNetNtohs(a.sin_port);
  reply(f, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)", ip[0], ip[1], ip[2], ip[3], port >> 8, port & 0xFF);
}

static void fmt_entry(char *line, int cap, const char *name, int is_dir, unsigned long long size, const SceDateTime *t) {
  int mon = t && t->month >= 1 && t->month <= 12 ? t->month - 1 : 0;
  snprintf(line, cap, "%s 1 vita vita %llu %s %02d %02d:%02d %s\r\n", is_dir ? "drwxrwxrwx" : "-rw-rw-rw-", size,
           MONTHS[mon], t ? t->day : 1, t ? t->hour : 0, t ? t->minute : 0, name);
}

static void cmd_list(Ftp *f, const char *arg, int names_only) {
  char fp[PATH_MAX_], vp[PATH_MAX_];
  while (arg && *arg == '-') {   /* "LIST -la [path]" */
    while (*arg && *arg != ' ') arg++;
    while (*arg == ' ') arg++;
  }
  resolve(f, arg && *arg ? arg : ".", fp);
  int is_root = !to_vita(fp, vp);
  SceUID dfd = -1;
  if (!is_root && (dfd = sceIoDopen(vp)) < 0) {
    reply(f, "550 Cannot open directory (0x%08x)", dfd);
    if (f->pasv >= 0) { sceNetSocketClose(f->pasv); f->pasv = -1; }
    return;
  }
  reply(f, "150 Opening data connection for listing");
  int d = data_open(f);
  if (d < 0) {
    if (dfd >= 0) sceIoDclose(dfd);
    reply(f, "425 No data connection");
    return;
  }
  char line[PATH_MAX_ + 96];
  int ok = 1;
  if (is_root) {
    for (int i = 0; DEVICES[i] && ok; i++) {
      SceUID t = sceIoDopen(DEVICES[i]);
      if (t < 0) continue;
      sceIoDclose(t);
      if (names_only) snprintf(line, sizeof(line), "%s\r\n", DEVICES[i]);
      else fmt_entry(line, sizeof(line), DEVICES[i], 1, 0, NULL);
      ok = send_all(d, line, strlen(line)) == 0;
    }
  } else {
    SceIoDirent e;
    while (ok) {
      memset(&e, 0, sizeof(e));
      if (sceIoDread(dfd, &e) <= 0) break;
      if (names_only) snprintf(line, sizeof(line), "%s\r\n", e.d_name);
      else fmt_entry(line, sizeof(line), e.d_name, SCE_S_ISDIR(e.d_stat.st_mode), e.d_stat.st_size, &e.d_stat.st_mtime);
      ok = send_all(d, line, strlen(line)) == 0;
    }
    sceIoDclose(dfd);
  }
  sceNetSocketClose(d);
  reply(f, ok ? "226 Transfer complete" : "426 Connection closed; transfer aborted");
}

static void cmd_retr(Ftp *f, const char *arg) {
  char fp[PATH_MAX_], vp[PATH_MAX_];
  resolve(f, arg, fp);
  SceUID fd = to_vita(fp, vp) ? sceIoOpen(vp, SCE_O_RDONLY, 0) : -1;
  unsigned long long rest = f->rest;
  f->rest = 0;
  if (fd < 0) {
    reply(f, "550 Cannot open file (0x%08x)", fd);
    if (f->pasv >= 0) { sceNetSocketClose(f->pasv); f->pasv = -1; }
    return;
  }
  if (rest) sceIoLseek(fd, rest, SCE_SEEK_SET);
  reply(f, "150 Opening data connection");
  int d = data_open(f);
  if (d < 0) { sceIoClose(fd); reply(f, "425 No data connection"); return; }
  int ok = 1, n;
  while (ok && (n = sceIoRead(fd, f->buf, f->buf_size)) > 0) ok = send_all(d, f->buf, n) == 0;
  if (n < 0) ok = 0;
  sceIoClose(fd);
  sceNetSocketClose(d);
  reply(f, ok ? "226 Transfer complete" : "426 Transfer aborted");
}

static void cmd_stor(Ftp *f, const char *arg, int append) {
  char fp[PATH_MAX_], vp[PATH_MAX_];
  resolve(f, arg, fp);
  unsigned long long rest = f->rest;
  f->rest = 0;
  int flags = SCE_O_WRONLY | SCE_O_CREAT | (append ? SCE_O_APPEND : rest ? 0 : SCE_O_TRUNC);
  SceUID fd = to_vita(fp, vp) ? sceIoOpen(vp, flags, 0666) : -1;
  if (fd < 0) {
    reply(f, "550 Cannot create file (0x%08x)", fd);
    if (f->pasv >= 0) { sceNetSocketClose(f->pasv); f->pasv = -1; }
    return;
  }
  if (rest && !append) sceIoLseek(fd, rest, SCE_SEEK_SET);
  reply(f, "150 Opening data connection");
  int d = data_open(f);
  if (d < 0) { sceIoClose(fd); reply(f, "425 No data connection"); return; }
  int ok = 1;
  for (;;) {
    int got = 0, n = 0;
    /* fill the buffer before writing: fewer, larger card writes */
    while (got < f->buf_size && (n = sceNetRecv(d, f->buf + got, f->buf_size - got, 0)) > 0) got += n;
    if (got && sceIoWrite(fd, f->buf, got) != got) { ok = 0; break; }
    if (n <= 0) { if (n < 0) ok = 0; break; }
  }
  if (sceIoClose(fd) < 0) ok = 0;
  sceNetSocketClose(d);
  reply(f, ok ? "226 Transfer complete" : "451 Transfer failed");
}

static int session(SceSize args, void *argp) {
  Ftp *f = NULL;
  SceUID fuid;
  int ctrl = *(int *)argp;
  f = block_alloc(&fuid, sizeof(Ftp));
  if (!f) { alog("ftp: no memory for a session"); send_fmt(ctrl, "421 Out of memory, try again\r\n"); sceNetSocketClose(ctrl); __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST); return sceKernelExitDeleteThread(0); }
  memset(f, 0, sizeof(*f));
  f->ctrl = ctrl;
  f->pasv = -1;
  f->in.s = ctrl;
  str_copy(f->cwd, "/", sizeof(f->cwd));
  /* SceShell can be short of memory for a moment (seen while an app starts): retry, then fall back
   * to a smaller buffer, and say so instead of dropping the connection. */
  f->buf_size = BUF_SIZE;
  for (int i = 0; i < 10 && !f->buf; i++) {
    f->buf = block_alloc(&f->buf_uid, f->buf_size);
    if (!f->buf) {
      block_free(f->buf_uid);
      f->buf_uid = -1;
      if (i >= 4) f->buf_size = 16 * 1024;
      sceKernelDelayThread(200 * 1000);
    }
  }
  sock_timeout(ctrl, 600);
  if (!f->buf) {
    alog("ftp: no memory for a session buffer");
    reply(f, "421 Out of memory, try again");
  } else reply(f, "220 vwagent FTP ready");

  char line[PATH_MAX_ + 16], fp[PATH_MAX_], vp[PATH_MAX_], fp2[PATH_MAX_], vp2[PATH_MAX_];
  while (f->buf && read_line(&f->in, line, sizeof(line)) >= 0) {
    char *arg = strchr(line, ' ');
    if (arg) *arg++ = 0;
    else arg = "";
    str_upper(line);
    SceIoStat st;
    agent_touch();
    if (!strcmp(line, "USER")) reply(f, "331 Any password");
    else if (!strcmp(line, "PASS")) reply(f, "230 Logged in");
    else if (!strcmp(line, "SYST")) reply(f, "215 UNIX Type: L8");
    else if (!strcmp(line, "FEAT")) reply(f, "211-Features:\r\n SIZE\r\n MDTM\r\n REST STREAM\r\n UTF8\r\n211 End");
    else if (!strcmp(line, "OPTS") || !strcmp(line, "TYPE") || !strcmp(line, "MODE") || !strcmp(line, "STRU") ||
             !strcmp(line, "NOOP") || !strcmp(line, "ALLO")) reply(f, "200 OK");
    else if (!strcmp(line, "PWD") || !strcmp(line, "XPWD")) reply(f, "257 \"%s\" is the current directory", f->cwd);
    else if (!strcmp(line, "CWD") || !strcmp(line, "CDUP") || !strcmp(line, "XCWD")) {
      resolve(f, !strcmp(line, "CDUP") ? ".." : arg, fp);
      SceUID t = to_vita(fp, vp) ? sceIoDopen(vp) : 0;
      if (t >= 0) {
        if (t > 0) sceIoDclose(t);
        str_copy(f->cwd, fp, sizeof(f->cwd));
        reply(f, "250 Directory changed");
      } else reply(f, "550 No such directory");
    }
    else if (!strcmp(line, "PASV")) cmd_pasv(f);
    else if (!strcmp(line, "EPSV")) reply(f, "500 Use PASV");
    else if (!strcmp(line, "PORT") || !strcmp(line, "EPRT")) reply(f, "502 Active mode not supported, use PASV");
    else if (!strcmp(line, "LIST")) cmd_list(f, arg, 0);
    else if (!strcmp(line, "NLST")) cmd_list(f, arg, 1);
    else if (!strcmp(line, "RETR")) cmd_retr(f, arg);
    else if (!strcmp(line, "STOR")) cmd_stor(f, arg, 0);
    else if (!strcmp(line, "APPE")) cmd_stor(f, arg, 1);
    else if (!strcmp(line, "REST")) { f->rest = parse_u64(arg, NULL); reply(f, "350 Restarting at %llu", f->rest); }
    else if (!strcmp(line, "SIZE") || !strcmp(line, "MDTM")) {
      resolve(f, arg, fp);
      if (!to_vita(fp, vp) || sceIoGetstat(vp, &st) < 0) reply(f, "550 No such file");
      else if (line[0] == 'S') reply(f, "213 %llu", (unsigned long long)st.st_size);
      else reply(f, "213 %04d%02d%02d%02d%02d%02d", st.st_mtime.year, st.st_mtime.month, st.st_mtime.day,
                 st.st_mtime.hour, st.st_mtime.minute, st.st_mtime.second);
    }
    else if (!strcmp(line, "DELE")) {
      resolve(f, arg, fp);
      int r = to_vita(fp, vp) ? sceIoRemove(vp) : -1;
      if (r >= 0) reply(f, "250 Deleted");
      else reply(f, "550 Cannot delete (0x%08x)", r);
    }
    else if (!strcmp(line, "MKD") || !strcmp(line, "XMKD")) {
      resolve(f, arg, fp);
      int r = to_vita(fp, vp) ? sceIoMkdir(vp, 0777) : -1;
      if (r >= 0) reply(f, "257 \"%s\" created", fp);
      else reply(f, "550 Cannot create directory (0x%08x)", r);
    }
    else if (!strcmp(line, "RMD") || !strcmp(line, "XRMD")) {
      resolve(f, arg, fp);
      int r = to_vita(fp, vp) ? sceIoRmdir(vp) : -1;
      if (r >= 0) reply(f, "250 Removed");
      else reply(f, "550 Cannot remove directory (0x%08x)", r);
    }
    else if (!strcmp(line, "RNFR")) {
      resolve(f, arg, f->rnfr);
      reply(f, "350 Ready for RNTO");
    }
    else if (!strcmp(line, "RNTO")) {
      resolve(f, arg, fp2);
      int r = f->rnfr[0] && to_vita(f->rnfr, vp) && to_vita(fp2, vp2) ? sceIoRename(vp, vp2) : -1;
      f->rnfr[0] = 0;
      if (r >= 0) reply(f, "250 Renamed");
      else reply(f, "550 Cannot rename (0x%08x)", r);
    }
    else if (!strcmp(line, "QUIT")) { reply(f, "221 Bye"); break; }
    else reply(f, "502 Command not implemented");
  }
  if (f->pasv >= 0) sceNetSocketClose(f->pasv);
  sceNetSocketClose(ctrl);
  block_free(f->buf_uid);
  block_free(fuid);
  __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
  return sceKernelExitDeleteThread(0);
}

int ftp_sessions(void) { return sessions; }

int ftp_server(SceSize args, void *argp) {
  for (;;) {
    int ls = tcp_listen(VWA_FTP_PORT, 4);
    if (ls < 0) { sceKernelDelayThread(2000000); continue; }
    alog("ftp: listening on %d", VWA_FTP_PORT);
    for (;;) {
      SceNetSockaddrIn a;
      unsigned int al = sizeof(a);
      int c = sceNetAccept(ls, (SceNetSockaddr *)&a, &al);
      if (c < 0) { alog("ftp: accept 0x%08x, restarting listener", c); break; }
      if (__atomic_add_fetch(&sessions, 1, __ATOMIC_SEQ_CST) > MAX_SESSIONS ||
          spawn("vwa_ftp_s", session, (void *)c, 0x4000) < 0) {
        __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
        send_fmt(c, "421 Too many sessions\r\n");
        sceNetSocketClose(c);
      }
    }
    sceNetSocketClose(ls);
    sceKernelDelayThread(1000000);
  }
  return 0;
}

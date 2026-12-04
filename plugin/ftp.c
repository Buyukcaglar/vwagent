/*
 * Minimal FTP server (passive mode only), path style compatible with VitaShell's server:
 * "/" lists the devices, "/ux0:/data/x" is "ux0:/data/x". LIST output uses the same
 * "perms 1 owner group size Mon dd hh:mm name" layout, so existing VitaShell-FTP tools work.
 *
 * 0.4.0 additions (README "FTP"):
 *   - access control: the session starts with the unauthenticated scopes ("anon", all by default = 0.3.0
 *     behaviour). "USER <key id>" answers "331 vwa1 <nonce>"; "PASS vwa1:<cnonce>:<hmac>" logs in with the
 *     key's scopes (HMAC as on the command port, context "ftp"). Every path is checked against the
 *     path policy (auth.c ftp_path_scope): reads need observe, writes control, system paths maint, and
 *     the credential store is never reachable.
 *   - HASH <path> and SITE HASH <offset> <length> <path> (SHA-256), SITE PUBLISH <tmp> <dest> [sha256]
 *     (replace dest by tmp, keeping dest if anything fails), SITE OWN <token>, strict REST (a STOR resume
 *     offset must equal the current file size), 452 when the card is full, 501 for paths that do not fit
 *     (never truncated).
 */
#include "util.h"
#include "agent.h"
#include "sha256.h"
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>

#define MAX_SESSIONS 4
#define BUF_SIZE (64 * 1024)
#define PATH_MAX_ 512
#define ERR_ENOSPC 0x8001001C

static volatile int sessions;

typedef struct {
  int ctrl;
  int pasv;            /* listening data socket or -1 */
  char cwd[PATH_MAX_]; /* FTP path, always starts with '/' and never ends with '/' (except root) */
  char rnfr[PATH_MAX_];
  unsigned long long rest;
  int rest_set;
  char *buf;
  int buf_size;
  SceUID buf_uid;
  LineBuf in;
  uint32_t scopes;
  int authed;
  char user[AUTH_ID + 2];
  char snonce[33];
  char own_token[OWN_TOKEN];
  char line[PATH_MAX_ + 64];
} Ftp;

static const char *DEVICES[] = {"ux0:", "ur0:", "uma0:", "imc0:", "xmc0:", "grw0:", "gro0:", "os0:", "pd0:",
                                "sa0:", "tm0:", "ud0:", "vd0:", "vs0:", "uw0:", "host0:", "sd0:", NULL};
static const char *MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static int reply(Ftp *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int reply(Ftp *f, const char *fmt, ...) {
  char b[PATH_MAX_ + 128];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(b, sizeof(b) - 2, fmt, ap);
  va_end(ap);
  if (n > (int)sizeof(b) - 3) n = sizeof(b) - 3;
  b[n++] = '\r';
  b[n++] = '\n';
  stats_add(&g_stats.ftp_bytes_out, n);
  return send_all(f->ctrl, b, n);
}

static void pasv_drop(Ftp *f) {
  if (f->pasv >= 0) { sceNetSocketClose(f->pasv); f->pasv = -1; }
}

/* Resolve arg against cwd into a normalised FTP path ("/", "/ux0:", "/ux0:/a/b"). -1 if it does not fit. */
static int resolve(const Ftp *f, const char *arg, char *out) {
  char tmp[PATH_MAX_ * 2];
  if (!arg || !*arg) arg = ".";
  int n0 = arg[0] == '/' ? snprintf(tmp, sizeof(tmp), "%s", arg) : snprintf(tmp, sizeof(tmp), "%s/%s", f->cwd, arg);
  if (n0 >= (int)sizeof(tmp) - 1) return -1;
  char *parts[96];
  int np = 0;
  char *p = tmp;
  while (*p) {
    while (*p == '/') *p++ = 0;
    if (!*p) break;
    char *start = p;
    while (*p && *p != '/') p++;
    if (*p) *p++ = 0;
    if (!strcmp(start, ".")) continue;
    if (!strcmp(start, "..")) { if (np) np--; continue; }
    if (np >= 96) return -1;
    parts[np++] = start;
  }
  int n = 0;
  out[0] = 0;
  for (int i = 0; i < np; i++) {
    int k = snprintf(out + n, PATH_MAX_ - n, "/%s", parts[i]);
    if (k >= PATH_MAX_ - n) return -1;
    n += k;
  }
  if (!n) str_copy(out, "/", PATH_MAX_);
  return 0;
}

/* FTP path -> Vita path. Returns 0 for "/" (device list). */
static int to_vita(const char *ftp, char *out) {
  if (!strcmp(ftp, "/")) return 0;
  str_copy(out, ftp + 1, PATH_MAX_);
  return 1;
}

/* resolve + policy. write: 0 read, 1 write, 2 rename/remove (auth.h ftp_path_scope). 1 = vp is a Vita path
 * the session may use; 0 = root ("/", reads only); -1 = refused (the reply was sent, the passive socket
 * dropped). */
static int path_for(Ftp *f, const char *arg, int write, char *fp, char *vp) {
  if (resolve(f, arg, fp) < 0) { reply(f, "501 Path too long"); pasv_drop(f); return -1; }
  if (!to_vita(fp, vp)) {
    if (write) { reply(f, "550 Not a file"); pasv_drop(f); return -1; }
    if (!(f->scopes & SC_OBSERVE)) { reply(f, "530 Not logged in (needs observe)"); pasv_drop(f); return -1; }
    return 0;
  }
  uint32_t need = ftp_path_scope(vp, write);
  if (need == SC_DENY) { reply(f, "550 Access denied"); pasv_drop(f); return -1; }
  if (!(f->scopes & need)) {
    char sc[16];
    scopes_str(need, sc, sizeof(sc));
    reply(f, "530 Permission denied (needs %s)", sc);
    pasv_drop(f);
    return -1;
  }
  if (write && need == SC_MAINT) {   /* maintenance writes respect the run/control ownership */
    char info[160];
    JBuf j;
    jb_init(&j, info, sizeof(info));
    if (!own_check(&g_own, now_us(), f->own_token, &j)) { reply(f, "450 E_OWNED %s", j.overflow ? "{}" : info); pasv_drop(f); return -1; }
  }
  return 1;
}

/* Accepts the passive data connection. Only the control connection's peer may connect: anyone else on the
 * LAN could otherwise race the client to the announced port and read or supply the data. A stranger
 * closes the data channel (the caller replies 425); the client retries with a new PASV. */
static int data_open(Ftp *f) {
  if (f->pasv < 0) return -1;
  SceNetSockaddrIn a, c;
  unsigned int al = sizeof(a), cl = sizeof(c);
  memset(&a, 0, sizeof(a));
  memset(&c, 0, sizeof(c));
  int d = sceNetAccept(f->pasv, (SceNetSockaddr *)&a, &al);
  sceNetSocketClose(f->pasv);
  f->pasv = -1;
  if (d < 0) return d;
  if (sceNetGetpeername(f->ctrl, (SceNetSockaddr *)&c, &cl) < 0 || a.sin_addr.s_addr != c.sin_addr.s_addr) {
    unsigned char *x = (unsigned char *)&a.sin_addr.s_addr;
    alog("ftp: data connection from %u.%u.%u.%u is not the control peer: dropped", x[0], x[1], x[2], x[3]);
    sceNetSocketClose(d);
    return -1;
  }
  sock_timeout(d, 60);
  return d;
}

static void cmd_pasv(Ftp *f) {
  pasv_drop(f);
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
  int k = path_for(f, arg && *arg ? arg : ".", 0, fp, vp);
  if (k < 0) return;
  int is_root = k == 0;
  SceUID dfd = -1;
  if (!is_root && (dfd = sceIoDopen(vp)) < 0) {
    reply(f, "550 Cannot open directory (0x%08x)", dfd);
    pasv_drop(f);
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
  unsigned long long rest = f->rest;
  f->rest = 0;
  f->rest_set = 0;
  int k = path_for(f, arg, 0, fp, vp);
  if (k < 0) return;
  SceIoStat st;
  SceUID fd = k ? sceIoOpen(vp, SCE_O_RDONLY, 0) : -1;
  if (fd < 0) {
    reply(f, "550 Cannot open file (0x%08x)", fd);
    pasv_drop(f);
    return;
  }
  if (rest) {
    if (sceIoGetstat(vp, &st) < 0 || rest > (unsigned long long)st.st_size) {
      sceIoClose(fd);
      reply(f, "554 REST offset %llu is beyond the end of the file", rest);
      pasv_drop(f);
      return;
    }
    if (sceIoLseek(fd, rest, SCE_SEEK_SET) != (SceOff)rest) {
      sceIoClose(fd);
      reply(f, "554 Cannot seek to %llu", rest);
      pasv_drop(f);
      return;
    }
  }
  reply(f, "150 Opening data connection");
  int d = data_open(f);
  if (d < 0) { sceIoClose(fd); reply(f, "425 No data connection"); return; }
  int ok = 1, n, rerr = 0;
  uint64_t moved = 0;
  while (ok && (n = sceIoRead(fd, f->buf, f->buf_size)) > 0) {
    ok = send_all(d, f->buf, n) == 0;
    if (ok) moved += n;
  }
  if (n < 0) { ok = 0; rerr = n; }
  sceIoClose(fd);
  sceNetSocketClose(d);
  stats_add(&g_stats.ftp_bytes_out, moved);
  if (ok) reply(f, "226 Transfer complete");
  else if (rerr) reply(f, "451 Read error 0x%08x", rerr);
  else reply(f, "426 Transfer aborted (data connection)");
}

static void cmd_stor(Ftp *f, const char *arg, int append) {
  char fp[PATH_MAX_], vp[PATH_MAX_];
  unsigned long long rest = f->rest;
  int rest_set = f->rest_set;
  f->rest = 0;
  f->rest_set = 0;
  if (path_for(f, arg, 1, fp, vp) <= 0) return;
  if (rest_set && !append) {
    /* verified resume: the offset must be exactly what is there (no holes, no overwriting the middle) */
    SceIoStat st;
    unsigned long long have = sceIoGetstat(vp, &st) < 0 ? 0 : (unsigned long long)st.st_size;
    if (rest != have) {
      reply(f, "554 REST %llu does not match the file size %llu", rest, have);
      pasv_drop(f);
      return;
    }
  }
  int flags = SCE_O_WRONLY | SCE_O_CREAT | (append ? SCE_O_APPEND : rest_set ? 0 : SCE_O_TRUNC);
  SceUID fd = sceIoOpen(vp, flags, 0666);
  if (fd < 0) {
    if ((unsigned)fd == ERR_ENOSPC) reply(f, "452 Insufficient storage space (0x%08x)", fd);
    else reply(f, "550 Cannot create file (0x%08x)", fd);
    pasv_drop(f);
    return;
  }
  if (rest_set && !append && rest && sceIoLseek(fd, rest, SCE_SEEK_SET) != (SceOff)rest) {
    sceIoClose(fd);
    reply(f, "554 Cannot seek to %llu", rest);
    pasv_drop(f);
    return;
  }
  reply(f, "150 Opening data connection");
  int d = data_open(f);
  if (d < 0) { sceIoClose(fd); reply(f, "425 No data connection"); return; }
  int ok = 1, werr = 0, nerr = 0;
  uint64_t moved = 0;
  for (;;) {
    int got = 0, n = 0;
    /* fill the buffer before writing: fewer, larger card writes */
    while (got < f->buf_size && (n = sceNetRecv(d, f->buf + got, f->buf_size - got, 0)) > 0) got += n;
    if (got) {
      int w = sceIoWrite(fd, f->buf, got);
      if (w != got) { ok = 0; werr = w < 0 ? w : (int)ERR_ENOSPC; break; }   /* a short write is a full card */
      moved += got;
    }
    if (n <= 0) { if (n < 0) { ok = 0; nerr = n; } break; }
  }
  int c = sceIoClose(fd);
  if (c < 0 && ok) { ok = 0; werr = c; }
  sceNetSocketClose(d);
  stats_add(&g_stats.ftp_bytes_in, moved);
  if (ok) reply(f, "226 Transfer complete");
  else if ((unsigned)werr == ERR_ENOSPC) reply(f, "452 Insufficient storage space (%llu bytes written)", (unsigned long long)moved);
  else if (werr) reply(f, "451 Write error 0x%08x", werr);
  else reply(f, "426 Transfer aborted (data connection 0x%08x)", nerr);
}

/* SHA-256 of [off, off+len) (len 0 = to the end). 0 ok; *end gets the end offset. */
static int hash_range(Ftp *f, const char *vp, unsigned long long off, unsigned long long len, char hex[65], unsigned long long *end) {
  SceIoStat st;
  if (sceIoGetstat(vp, &st) < 0) return -1;
  unsigned long long size = st.st_size;
  if (off > size || (len && len > size - off)) return -2;
  if (!len) len = size - off;
  SceUID fd = sceIoOpen(vp, SCE_O_RDONLY, 0);
  if (fd < 0) return -1;
  if (off && sceIoLseek(fd, off, SCE_SEEK_SET) != (SceOff)off) { sceIoClose(fd); return -3; }
  Sha256 h;
  sha256_init(&h);
  unsigned long long left = len;
  while (left) {
    int want = left < (unsigned long long)f->buf_size ? (int)left : f->buf_size;
    int n = sceIoRead(fd, f->buf, want);
    if (n <= 0) { sceIoClose(fd); return -3; }
    sha256_update(&h, f->buf, n);
    left -= n;
  }
  sceIoClose(fd);
  uint8_t d[32];
  sha256_final(&h, d);
  hex_encode(d, 32, hex);
  *end = off + len;
  return 0;
}

static void cmd_hash(Ftp *f, const char *arg, unsigned long long off, unsigned long long len) {
  char fp[PATH_MAX_], vp[PATH_MAX_], hex[65];
  unsigned long long end;
  int k = path_for(f, arg, 0, fp, vp);
  if (k <= 0) { if (k == 0) reply(f, "550 Not a file"); return; }
  int r = hash_range(f, vp, off, len, hex, &end);
  if (r == -2) reply(f, "554 Range outside the file");
  else if (r < 0) reply(f, "550 Cannot read file");
  else reply(f, "213 SHA-256 %llu-%llu %s %s", off, end, hex, fp);
}

/* SITE PUBLISH <tmp> <dest> [sha256]: replace dest by tmp. dest is renamed to dest.vwaold first and put
 * back if the final rename fails; with a hash, tmp must match it before anything changes. A crash between
 * the two renames leaves dest.vwaold and tmp: the host (install.py / vwa.py) finishes or undoes it. */
static void site_publish(Ftp *f, char *arg) {
  char a[PATH_MAX_], b[PATH_MAX_], hx[72];
  const char *p = arg;
  int n1 = tok_next(&p, a, sizeof(a)), n2 = tok_next(&p, b, sizeof(b)), n3 = tok_next(&p, hx, sizeof(hx));
  if (n1 <= 0 || n2 <= 0 || n3 < 0 || (n3 > 0 && n3 != 64) || tok_next(&p, hx + 70, 2) != 0) {
    reply(f, "501 SITE PUBLISH tmp dest [sha256] (paths without spaces)");
    return;
  }
  char fa[PATH_MAX_], va[PATH_MAX_], fb[PATH_MAX_], vb[PATH_MAX_], old[PATH_MAX_ + 8], got[65];
  if (path_for(f, a, 2, fa, va) <= 0 || path_for(f, b, 2, fb, vb) <= 0) return;   /* both are renamed */
  if (n3 > 0) {
    unsigned long long end;
    for (int i = 0; hx[i]; i++) if (hx[i] >= 'A' && hx[i] <= 'F') hx[i] += 32;
    if (hash_range(f, va, 0, 0, got, &end) < 0) { reply(f, "550 Cannot read %s", fa); return; }
    if (strcmp(got, hx)) { reply(f, "554 SHA-256 mismatch: %s has %s", fa, got); return; }
  }
  SceIoStat st;
  if (sceIoGetstat(va, &st) < 0 || SCE_S_ISDIR(st.st_mode)) { reply(f, "550 No such file %s", fa); return; }
  if (snprintf(old, sizeof(old), "%s.vwaold", vb) >= (int)sizeof(old) - 1) { reply(f, "501 Path too long"); return; }
  int had = sceIoGetstat(vb, &st) >= 0;
  if (had) {
    sceIoRemove(old);
    int r = sceIoRename(vb, old);
    if (r < 0) { reply(f, "550 Cannot move the old file aside (0x%08x); nothing changed", r); return; }
  }
  int r = sceIoRename(va, vb);
  if (r < 0) {
    int back = had ? sceIoRename(old, vb) : 0;
    reply(f, "550 Rename failed (0x%08x); old file %s", r, back < 0 ? "left as .vwaold" : "kept");
    return;
  }
  if (had) sceIoRemove(old);
  alog("ftp: published %s -> %s", va, vb);
  reply(f, "250 Published %s", fb);
}

static void do_login(Ftp *f, const char *pass) {
  /* "PASS vwa1:<cnonce>:<hmac>" after "USER <key id>"; anything else gets the unauthenticated scopes.
   * The decision (and the reset to anonymous on a failed login) is ftp_login in auth.c (host-tested). */
  char proof[65];
  int r = ftp_login(&g_auth, f->user, f->snonce, pass, &f->scopes, &f->authed, proof);
  f->snonce[0] = 0;
  if (r == FTP_LOGIN_FAIL) {
    sceKernelDelayThread(300 * 1000);
    alog("ftp auth: failed for '%s'", f->user);
    reply(f, "530 Login incorrect");
  } else if (r == FTP_LOGIN_ANON_REFUSED) reply(f, "530 Login incorrect (this agent requires a paired key)");
  else if (r == FTP_LOGIN_KEY) {
    char ss[40];
    scopes_str(f->scopes, ss, sizeof(ss));
    reply(f, "230 Logged in as %s (%s) proof %s", f->user, ss, proof);
  } else reply(f, "230 Logged in");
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
  f->scopes = auth_anon(&g_auth);
  str_copy(f->cwd, "/", sizeof(f->cwd));
  /* SceShell can be short of memory for a moment (seen while an app starts): retry, then fall back
   * to a smaller buffer, and say so instead of dropping the connection. */
  f->buf_size = BUF_SIZE;
  for (int i = 0; i < 10 && !f->buf; i++) {
    f->buf = block_alloc(&f->buf_uid, f->buf_size);
    if (!f->buf) {
      if (i >= 4) f->buf_size = 16 * 1024;
      sceKernelDelayThread(200 * 1000);
    }
  }
  sock_timeout(ctrl, 600);
  if (!f->buf) {
    alog("ftp: no memory for a session buffer");
    reply(f, "421 Out of memory, try again");
  } else reply(f, "220 vwagent %s FTP ready", VWA_VERSION_STR);

  char fp[PATH_MAX_], vp[PATH_MAX_], fp2[PATH_MAX_], vp2[PATH_MAX_];
  char *line = f->line;
  for (;;) {
    if (!f->buf) break;
    int ln = line_read(&f->in, net_recv_fn, &ctrl, line, sizeof(f->line));
    if (ln == LINE_EOF) break;
    __atomic_add_fetch(&g_stats.ftp_cmds, 1, __ATOMIC_RELAXED);
    stats_add(&g_stats.ftp_bytes_in, ln > 0 ? (uint64_t)ln + 2 : 2);
    if (ln == LINE_TOO_LONG) { reply(f, "500 Line too long (discarded)"); pasv_drop(f); continue; }
    if (ln < 0) { reply(f, "500 Bad line (discarded)"); continue; }
    char *arg = strchr(line, ' ');
    if (arg) *arg++ = 0;
    else arg = "";
    str_upper(line);
    SceIoStat st;
    agent_touch();
    if (!strcmp(line, "USER")) {
      str_copy(f->user, arg, sizeof(f->user));
      f->snonce[0] = 0;
      ftp_login_reset(&g_auth, &f->scopes, &f->authed);   /* a new login starts from the anonymous scopes */
      if (auth_id_ok(arg) && agent_random_hex(f->snonce, 16) == 0) reply(f, "331 vwa1 %s", f->snonce);
      else reply(f, "331 Password required");
    }
    else if (!strcmp(line, "PASS")) do_login(f, arg);
    else if (!strcmp(line, "SYST")) reply(f, "215 UNIX Type: L8");
    else if (!strcmp(line, "FEAT")) reply(f, "211-Features:\r\n SIZE\r\n MDTM\r\n REST STREAM\r\n UTF8\r\n HASH SHA-256*\r\n SITE PUBLISH\r\n SITE HASH\r\n SITE OWN\r\n211 End");
    else if (!strcmp(line, "OPTS") || !strcmp(line, "TYPE") || !strcmp(line, "MODE") || !strcmp(line, "STRU") ||
             !strcmp(line, "NOOP") || !strcmp(line, "ALLO")) reply(f, "200 OK");
    else if (!strcmp(line, "PWD") || !strcmp(line, "XPWD")) reply(f, "257 \"%s\" is the current directory", f->cwd);
    else if (!strcmp(line, "CWD") || !strcmp(line, "CDUP") || !strcmp(line, "XCWD")) {
      int k = path_for(f, !strcmp(line, "CDUP") ? ".." : arg, 0, fp, vp);
      if (k < 0) continue;
      SceUID t = k ? sceIoDopen(vp) : 0;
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
    else if (!strcmp(line, "REST")) {
      if (parse_u64_strict(arg, &f->rest) < 0) { f->rest = 0; f->rest_set = 0; reply(f, "501 REST needs a decimal offset"); }
      else { f->rest_set = 1; reply(f, "350 Restarting at %llu", f->rest); }
    }
    else if (!strcmp(line, "SIZE") || !strcmp(line, "MDTM")) {
      int k = path_for(f, arg, 0, fp, vp);
      if (k < 0) continue;
      if (!k || sceIoGetstat(vp, &st) < 0) reply(f, "550 No such file");
      else if (line[0] == 'S') reply(f, "213 %llu", (unsigned long long)st.st_size);
      else reply(f, "213 %04d%02d%02d%02d%02d%02d", st.st_mtime.year, st.st_mtime.month, st.st_mtime.day,
                 st.st_mtime.hour, st.st_mtime.minute, st.st_mtime.second);
    }
    else if (!strcmp(line, "HASH")) cmd_hash(f, arg, 0, 0);
    else if (!strcmp(line, "DELE")) {
      if (path_for(f, arg, 2, fp, vp) <= 0) continue;
      int r = sceIoRemove(vp);
      if (r >= 0) reply(f, "250 Deleted");
      else reply(f, "550 Cannot delete (0x%08x)", r);
    }
    else if (!strcmp(line, "MKD") || !strcmp(line, "XMKD")) {
      if (path_for(f, arg, 1, fp, vp) <= 0) continue;
      int r = sceIoMkdir(vp, 0777);
      if (r >= 0) reply(f, "257 \"%s\" created", fp);
      else if ((unsigned)r == ERR_ENOSPC) reply(f, "452 Insufficient storage space");
      else reply(f, "550 Cannot create directory (0x%08x)", r);
    }
    else if (!strcmp(line, "RMD") || !strcmp(line, "XRMD")) {
      if (path_for(f, arg, 2, fp, vp) <= 0) continue;
      int r = sceIoRmdir(vp);
      if (r >= 0) reply(f, "250 Removed");
      else reply(f, "550 Cannot remove directory (0x%08x)", r);
    }
    else if (!strcmp(line, "RNFR")) {
      f->rnfr[0] = 0;
      if (path_for(f, arg, 2, fp, vp) <= 0) continue;
      str_copy(f->rnfr, fp, sizeof(f->rnfr));
      reply(f, "350 Ready for RNTO");
    }
    else if (!strcmp(line, "RNTO")) {
      if (!f->rnfr[0]) { reply(f, "503 RNFR first"); continue; }
      if (path_for(f, arg, 2, fp2, vp2) <= 0) { f->rnfr[0] = 0; continue; }
      to_vita(f->rnfr, vp);
      int r = sceIoRename(vp, vp2);
      f->rnfr[0] = 0;
      if (r >= 0) reply(f, "250 Renamed");
      else reply(f, "550 Cannot rename (0x%08x)", r);
    }
    else if (!strcmp(line, "SITE")) {
      char *sub = arg, *rest = strchr(arg, ' ');
      if (rest) *rest++ = 0;
      else rest = "";
      str_upper(sub);
      if (!strcmp(sub, "HASH")) {
        char o[24], l[24];
        const char *p = rest;
        unsigned long long off, len;
        if (tok_next(&p, o, sizeof(o)) <= 0 || tok_next(&p, l, sizeof(l)) <= 0 || parse_u64_strict(o, &off) < 0 ||
            parse_u64_strict(l, &len) < 0) { reply(f, "501 SITE HASH offset length path (length 0 = to the end)"); continue; }
        while (*p == ' ') p++;
        cmd_hash(f, p, off, len);
      } else if (!strcmp(sub, "PUBLISH")) site_publish(f, rest);
      else if (!strcmp(sub, "OWN")) {
        str_copy(f->own_token, rest, sizeof(f->own_token));
        reply(f, "200 Ownership token %s", own_check(&g_own, now_us(), f->own_token, NULL) ? "accepted" : "set (not the current owner)");
      } else reply(f, "504 SITE HASH | PUBLISH | OWN");
    }
    else if (!strcmp(line, "QUIT")) { reply(f, "221 Bye"); break; }
    else reply(f, "502 Command not implemented");
  }
  pasv_drop(f);
  sceNetSocketClose(ctrl);
  block_free(f->buf_uid);
  memset(f, 0, sizeof(*f));
  block_free(fuid);
  stats_add(&g_stats.clocks_ftp_sessions, thread_clocks(sceKernelGetThreadId()));
  __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
  return sceKernelExitDeleteThread(0);
}

int ftp_sessions(void) { return sessions; }

int ftp_server(SceSize args, void *argp) {
  for (;;) {
    int err = 0, ls = tcp_listen(VWA_FTP_PORT, 4, &err);
    if (ls < 0) { g_health.ftp_listen_err = err; sceKernelDelayThread(2000000); continue; }
    g_health.ftp_listening = 1;
    alog("ftp: listening on %d", VWA_FTP_PORT);
    for (;;) {
      SceNetSockaddrIn a;
      unsigned int al = sizeof(a);
      int c = sceNetAccept(ls, (SceNetSockaddr *)&a, &al);
      if (c < 0) { alog("ftp: accept 0x%08x, restarting listener", c); break; }
      if (__atomic_add_fetch(&sessions, 1, __ATOMIC_SEQ_CST) > MAX_SESSIONS ||
          spawn("vwa_ftp_s", session, (void *)c, 0x4000) < 0) {
        __atomic_sub_fetch(&sessions, 1, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&g_stats.ftp_refused_sessions, 1, __ATOMIC_RELAXED);
        send_fmt(c, "421 Too many sessions\r\n");
        sceNetSocketClose(c);
      } else __atomic_add_fetch(&g_stats.ftp_sessions_total, 1, __ATOMIC_RELAXED);
    }
    g_health.ftp_listening = 0;
    sceNetSocketClose(ls);
    sceKernelDelayThread(1000000);
  }
  return 0;
}

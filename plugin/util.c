#include "util.h"
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/net/net.h>
#include <psp2/sysmodule.h>

/* symbols the compiler may emit calls to */
void *memcpy(void *d, const void *s, size_t n) { return sceClibMemcpy(d, s, n); }
void *memset(void *d, int c, size_t n) { return sceClibMemset(d, c, n); }
void *memmove(void *d, const void *s, size_t n) { return sceClibMemmove(d, s, n); }
size_t strlen(const char *s) { return sceClibStrnlen(s, 0x7FFFFFFF); }

void str_copy(char *dst, const char *src, size_t cap) {
  if (!cap) return;
  size_t n = sceClibStrnlen(src, cap - 1);
  sceClibMemcpy(dst, src, n);
  dst[n] = 0;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
int str_ieq_prefix(const char *s, const char *p) {
  for (; *p; s++, p++)
    if (lower(*s) != lower(*p)) return 0;
  return 1;
}
void str_upper(char *s) { for (; *s; s++) if (*s >= 'a' && *s <= 'z') *s -= 32; }

unsigned long long parse_u64(const char *s, const char **end) {
  unsigned long long v = 0;
  while (*s == ' ') s++;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    s += 2;
    for (;; s++) {
      int d = *s >= '0' && *s <= '9' ? *s - '0' : lower(*s) >= 'a' && lower(*s) <= 'f' ? lower(*s) - 'a' + 10 : -1;
      if (d < 0) break;
      v = v * 16 + d;
    }
  } else {
    for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (*s - '0');
  }
  if (end) *end = s;
  return v;
}

unsigned long long now_us(void) { return (unsigned long long)sceKernelGetSystemTimeWide(); }

/* ---------- log ---------- */
static SceUID log_mtx = -1;
#define LOG_PATH VWA_DIR "/log.txt"
void log_init(void) {
  sceIoMkdir("ux0:data", 0777);
  sceIoMkdir(VWA_DIR, 0777);
  log_mtx = sceKernelCreateMutex("vwa_log", 0, 0, NULL);
}
void alog(const char *fmt, ...) {
  char line[512];
  unsigned long long t = now_us() / 1000;
  int n = snprintf(line, sizeof(line), "[%5llu.%03llu] ", t / 1000, t % 1000);
  va_list ap;
  va_start(ap, fmt);
  n += vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
  va_end(ap);
  if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
  line[n++] = '\n';
  line[n] = 0;
  if (log_mtx >= 0) sceKernelLockMutex(log_mtx, 1, NULL);
  SceIoStat st;
  if (sceIoGetstat(LOG_PATH, &st) >= 0 && st.st_size > 512 * 1024) {
    sceIoRemove(VWA_DIR "/log.old.txt");
    sceIoRename(LOG_PATH, VWA_DIR "/log.old.txt");
  }
  SceUID fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
  if (fd >= 0) {
    sceIoWrite(fd, line, n);
    sceIoClose(fd);
  }
  if (log_mtx >= 0) sceKernelUnlockMutex(log_mtx, 1);
}

/* ---------- flags ---------- */
static void flag_path(char *p, size_t cap, const char *name) { snprintf(p, cap, VWA_DIR "/%s", name); }
int flag_exists(const char *name) {
  char p[128];
  SceIoStat st;
  flag_path(p, sizeof(p), name);
  return sceIoGetstat(p, &st) >= 0;
}
int flag_read_int(const char *name, int def) {
  char p[128], b[16] = {0};
  flag_path(p, sizeof(p), name);
  SceUID fd = sceIoOpen(p, SCE_O_RDONLY, 0);
  if (fd < 0) return def;
  int n = sceIoRead(fd, b, sizeof(b) - 1);
  sceIoClose(fd);
  if (n <= 0 || b[0] < '0' || b[0] > '9') return def;
  return (int)parse_u64(b, NULL);
}
void flag_write_int(const char *name, int v) {
  char p[128], b[16];
  flag_path(p, sizeof(p), name);
  SceUID fd = sceIoOpen(p, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
  if (fd < 0) return;
  sceIoWrite(fd, b, snprintf(b, sizeof(b), "%d\n", v));
  sceIoClose(fd);
}
void flag_remove(const char *name) {
  char p[128];
  flag_path(p, sizeof(p), name);
  sceIoRemove(p);
}

/* ---------- threads ---------- */
SceUID spawn(const char *name, int (*fn)(SceSize, void *), void *arg, int stack) {
  SceUID t = sceKernelCreateThread(name, fn, 0x10000100, stack, 0, 0, NULL);
  if (t < 0) return t;
  int r = sceKernelStartThread(t, sizeof(arg), &arg);
  if (r < 0) { sceKernelDeleteThread(t); return r; }
  return t;
}

/* ---------- net ---------- */
static char net_mem[64 * 1024] __attribute__((aligned(64)));
void net_start(void) {
  /* Networking is per process: if this process (SceShell) has not initialised it, do it now
   * (the approach other SceShell FTP plugins use). */
  sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
  int r = sceNetShowNetstat();
  if (r == (int)SCE_NET_ERROR_ENOTINIT) {
    SceNetInitParam p = {net_mem, sizeof(net_mem), 0};
    int i = sceNetInit(&p);
    alog("net was not initialised in this process; sceNetInit -> 0x%08x", i);
  } else alog("net already initialised (netstat 0x%08x)", r);
}

int tcp_listen(int port, int backlog) {
  int s = sceNetSocket("vwa_listen", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
  if (s < 0) return s;
  int one = 1;
  sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_REUSEADDR, &one, sizeof(one));
  SceNetSockaddrIn a;
  memset(&a, 0, sizeof(a));
  a.sin_len = sizeof(a);
  a.sin_family = SCE_NET_AF_INET;
  a.sin_port = sceNetHtons(port);
  a.sin_addr.s_addr = 0;
  int r = sceNetBind(s, (SceNetSockaddr *)&a, sizeof(a));
  if (r >= 0) r = sceNetListen(s, backlog);
  if (r < 0) { sceNetSocketClose(s); return r; }
  return s;
}

int send_all(int s, const void *buf, unsigned int len) {
  const char *p = buf;
  while (len) {
    int n = sceNetSend(s, p, len, 0);
    if (n <= 0) return -1;
    p += n;
    len -= n;
  }
  return 0;
}

int send_fmt(int s, const char *fmt, ...) {
  char b[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  if (n > (int)sizeof(b) - 1) n = sizeof(b) - 1;
  return send_all(s, b, n);
}

void sock_timeout(int s, int seconds) {
  int us = seconds * 1000000;
  sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVTIMEO, &us, sizeof(us));
  sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_SNDTIMEO, &us, sizeof(us));
}

int read_line(LineReader *r, char *out, int cap) {
  for (;;) {
    for (int i = 0; i < r->len; i++) {
      if (r->buf[i] == '\n') {
        int n = i;
        if (n > 0 && r->buf[n - 1] == '\r') n--;
        if (n > cap - 1) n = cap - 1;
        memcpy(out, r->buf, n);
        out[n] = 0;
        memmove(r->buf, r->buf + i + 1, r->len - i - 1);
        r->len -= i + 1;
        return n;
      }
    }
    if (r->len == (int)sizeof(r->buf)) r->len = 0;   /* overlong line: drop it */
    int n = sceNetRecv(r->s, r->buf + r->len, sizeof(r->buf) - r->len, 0);
    if (n <= 0) return -1;
    r->len += n;
  }
}

void *block_alloc(SceUID *uid, unsigned int size) {
  void *p = NULL;
  *uid = sceKernelAllocMemBlock("vwa_buf", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (size + 0xFFF) & ~0xFFF, NULL);
  if (*uid < 0 || sceKernelGetMemBlockBase(*uid, &p) < 0) return NULL;
  return p;
}
void block_free(SceUID uid) { if (uid >= 0) sceKernelFreeMemBlock(uid); }

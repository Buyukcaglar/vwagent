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

int parse_u64_strict(const char *s, unsigned long long *out) {
  unsigned long long v = 0;
  int d = 0;
  for (; *s; s++, d++) {
    if (*s < '0' || *s > '9' || d >= 19) return -1;   /* 19 digits always fit 64 bits */
    v = v * 10 + (unsigned long long)(*s - '0');
  }
  if (!d) return -1;
  *out = v;
  return 0;
}

unsigned long long now_us(void) { return (unsigned long long)sceKernelGetSystemTimeWide(); }

/* ---------- log ---------- */
static SceKernelLwMutexWork log_mtx;
static int log_ready, measuring;
static char defer_buf[8192];
static uint32_t defer_len;
static LogStats lst;
#define LOG_PATH VWA_DIR "/log.txt"

void log_init(void) {
  sceIoMkdir("ux0:data", 0777);
  sceIoMkdir(VWA_DIR, 0777);
  sceKernelCreateLwMutex(&log_mtx, "vwa_log", 0, 0, NULL);
  log_ready = 1;
}

static void write_file_locked(const char *data, int n) {
  SceIoStat st;
  if (sceIoGetstat(LOG_PATH, &st) >= 0 && st.st_size > 512 * 1024) {
    sceIoRemove(VWA_DIR "/log.old.txt");
    sceIoRename(LOG_PATH, VWA_DIR "/log.old.txt");
  }
  SceUID fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
  if (fd >= 0) {
    sceIoWrite(fd, data, n);
    sceIoClose(fd);
    lst.file_writes++;
  }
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
  if (!log_ready) return;
  sceKernelLockLwMutex(&log_mtx, 1, NULL);
  if (measuring) {
    if (defer_len + (uint32_t)n <= sizeof(defer_buf)) {
      memcpy(defer_buf + defer_len, line, n);
      defer_len += (uint32_t)n;
      lst.lines_deferred++;
    } else lst.lines_dropped++;
  } else {
    write_file_locked(line, n);
    lst.lines_written++;
  }
  sceKernelUnlockLwMutex(&log_mtx, 1);
}

static void flush_locked(void) {
  if (defer_len) {
    write_file_locked(defer_buf, (int)defer_len);
    defer_len = 0;
  }
}
void log_flush(void) {
  if (!log_ready) return;
  sceKernelLockLwMutex(&log_mtx, 1, NULL);
  flush_locked();
  sceKernelUnlockLwMutex(&log_mtx, 1);
}
void log_measure(int on) {
  if (!log_ready) return;
  sceKernelLockLwMutex(&log_mtx, 1, NULL);
  if (!on) flush_locked();
  measuring = on;
  sceKernelUnlockLwMutex(&log_mtx, 1);
}
int log_measuring(void) { return measuring; }
void log_stats(LogStats *out) {
  if (!log_ready) { memset(out, 0, sizeof(*out)); return; }
  sceKernelLockLwMutex(&log_mtx, 1, NULL);
  *out = lst;
  out->buffered_bytes = defer_len;
  sceKernelUnlockLwMutex(&log_mtx, 1);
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
  if (n <= 0) return def;
  b[n] = 0;
  int k = 0;
  while (b[k] >= '0' && b[k] <= '9') k++;
  b[k] = 0;
  unsigned long long v;
  if (parse_u64_strict(b, &v) < 0 || v > 1000000) return def;
  return (int)v;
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

/* ---------- small files ---------- */
int file_read_all(const char *path, char *buf, int cap) {
  SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
  if (fd < 0) {
    SceIoStat st;
    return sceIoGetstat(path, &st) < 0 ? -1 : -2;
  }
  int n = sceIoRead(fd, buf, cap);
  char extra;
  int more = n >= 0 && n == cap ? sceIoRead(fd, &extra, 1) : 0;
  sceIoClose(fd);
  if (n < 0) return -2;
  if (more > 0) return -3;
  return n;
}

int file_write_safe(const char *path, const void *data, int len) {
  char tmp[256];
  if (snprintf(tmp, sizeof(tmp), "%s.new", path) >= (int)sizeof(tmp) - 1) return -1;
  SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
  if (fd < 0) return fd;
  int w = sceIoWrite(fd, data, len);
  int c = sceIoClose(fd);
  if (w != len || c < 0) { sceIoRemove(tmp); return -2; }
  static char check[4096];
  static SceKernelLwMutexWork m;
  static int m_ready;
  if (!m_ready) { sceKernelCreateLwMutex(&m, "vwa_fws", 0, 0, NULL); m_ready = 1; }
  if (len > (int)sizeof(check)) { sceIoRemove(tmp); return -3; }
  sceKernelLockLwMutex(&m, 1, NULL);
  int r = file_read_all(tmp, check, sizeof(check));
  int same = r == len && !sceClibMemcmp(check, data, len);
  sceKernelUnlockLwMutex(&m, 1);
  if (!same) { sceIoRemove(tmp); return -4; }
  SceIoStat st;
  if (sceIoGetstat(path, &st) >= 0 && sceIoRemove(path) < 0) { sceIoRemove(tmp); return -5; }
  if (sceIoRename(tmp, path) < 0) return -6;   /* path.new stays: file_recover_new completes it */
  return 0;
}

void file_recover_new(const char *path) {
  char tmp[256];
  SceIoStat st;
  snprintf(tmp, sizeof(tmp), "%s.new", path);
  if (sceIoGetstat(tmp, &st) < 0) return;
  if (sceIoGetstat(path, &st) < 0) sceIoRename(tmp, path);   /* crash between remove and rename */
  else sceIoRemove(tmp);                                       /* crash before the remove: old is valid */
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
int net_start(void) {
  /* Networking is per process: if this process (SceShell) has not initialised it, do it now
   * (the approach other SceShell FTP plugins use). */
  int m = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
  int r = sceNetShowNetstat();
  if (r == (int)SCE_NET_ERROR_ENOTINIT) {
    SceNetInitParam p = {net_mem, sizeof(net_mem), 0};
    int i = sceNetInit(&p);
    alog("net was not initialised in this process; sceNetInit -> 0x%08x", i);
    return i < 0 ? i : 0;
  }
  alog("net already initialised (netstat 0x%08x, sysmodule 0x%08x)", r, m);
  return r < 0 && m < 0 ? m : 0;
}

int tcp_listen(int port, int backlog, int *err) {
  int s = sceNetSocket("vwa_listen", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
  if (s < 0) { *err = s; return s; }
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
  if (r < 0) { sceNetSocketClose(s); *err = r; return r; }
  *err = 0;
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

int net_recv_fn(void *ctx, void *buf, int cap) { return sceNetRecv(*(int *)ctx, buf, cap, 0); }

void *block_alloc(SceUID *uid, unsigned int size) {
  void *p = NULL;
  *uid = sceKernelAllocMemBlock("vwa_buf", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (size + 0xFFF) & ~0xFFF, NULL);
  if (*uid < 0) { *uid = -1; return NULL; }
  if (sceKernelGetMemBlockBase(*uid, &p) < 0 || !p) { sceKernelFreeMemBlock(*uid); *uid = -1; return NULL; }
  return p;
}
void block_free(SceUID uid) { if (uid >= 0) sceKernelFreeMemBlock(uid); }

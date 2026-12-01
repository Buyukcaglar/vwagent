#ifndef VWA_UTIL_H
#define VWA_UTIL_H
#include <psp2/types.h>
#include <psp2/kernel/clib.h>
#include <stdarg.h>
#include <stddef.h>
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
void *memmove(void *d, const void *s, size_t n);

#define VWA_DIR        "ux0:data/vwagent"
#define VWA_FTP_PORT   1338
#define VWA_CMD_PORT   1339

/* tiny libc over sceClib (the plugin has no newlib) */
#define snprintf  sceClibSnprintf
#define vsnprintf sceClibVsnprintf
#define strncmp   sceClibStrncmp
#define strcmp    sceClibStrcmp
#define strchr    sceClibStrchr
#define strrchr   sceClibStrrchr
size_t strlen(const char *s);
void str_copy(char *dst, const char *src, size_t cap);        /* always terminates */
int str_ieq_prefix(const char *s, const char *prefix);         /* case-insensitive prefix match */
unsigned long long parse_u64(const char *s, const char **end);
void str_upper(char *s);

/* time */
unsigned long long now_us(void);

/* log to ux0:data/vwagent/log.txt (uptime-stamped, rotated at 512 KiB) */
void log_init(void);
void alog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* flags: small files in VWA_DIR */
int flag_exists(const char *name);
int flag_read_int(const char *name, int def);
void flag_write_int(const char *name, int v);
void flag_remove(const char *name);

/* threads */
SceUID spawn(const char *name, int (*fn)(SceSize, void *), void *arg, int stack);

/* net */
void net_start(void);
int tcp_listen(int port, int backlog);
int send_all(int s, const void *buf, unsigned int len);
int send_fmt(int s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sock_timeout(int s, int seconds);

typedef struct {
  int s;
  int len;
  char buf[1024];
} LineReader;
/* Read one line (CR/LF stripped) into out. Returns length, -1 on close/error. */
int read_line(LineReader *r, char *out, int cap);

/* user memory block helpers */
void *block_alloc(SceUID *uid, unsigned int size);
void block_free(SceUID uid);

#endif

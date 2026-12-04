#ifndef VWA_UTIL_H
#define VWA_UTIL_H
#include <psp2/types.h>
#include "pure.h"
#include "proto.h"

#define VWA_DIR        "ux0:data/vwagent"
#define VWA_FTP_PORT   1338
#define VWA_CMD_PORT   1339

void str_copy(char *dst, const char *src, size_t cap);        /* always terminates */
int str_ieq_prefix(const char *s, const char *prefix);         /* case-insensitive prefix match */
void str_upper(char *s);
int parse_u64_strict(const char *s, unsigned long long *out);  /* whole string, decimal; 0 ok */

/* time */
unsigned long long now_us(void);

/* log to ux0:data/vwagent/log.txt (uptime-stamped, rotated at 512 KiB).
 * Measurement mode (WP6): lines go to a RAM buffer instead of the card and are written by log_flush()
 * (or when the mode ends); lines beyond the buffer are counted as dropped. */
void log_init(void);
void alog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_measure(int on);       /* on: defer; off: flush and write directly again */
int log_measuring(void);
void log_flush(void);
typedef struct { uint32_t lines_written, lines_deferred, lines_dropped, file_writes; uint32_t buffered_bytes; } LogStats;
void log_stats(LogStats *out);

/* flags: small files in VWA_DIR */
int flag_exists(const char *name);
int flag_read_int(const char *name, int def);
void flag_write_int(const char *name, int v);
void flag_remove(const char *name);

/* small files */
int file_read_all(const char *path, char *buf, int cap);       /* bytes, -1 missing, <-1 error/too big */
/* Replace path with data: write path.new, read it back, remove path, rename .new over it. A crash leaves
 * either the old file, or path.new complete next to it (file_recover_new picks it up). 0 ok. */
int file_write_safe(const char *path, const void *data, int len);
void file_recover_new(const char *path);

/* threads */
SceUID spawn(const char *name, int (*fn)(SceSize, void *), void *arg, int stack);

/* net */
int net_start(void);            /* 0 ok, <0 error */
int tcp_listen(int port, int backlog, int *err);
int send_all(int s, const void *buf, unsigned int len);
int send_fmt(int s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sock_timeout(int s, int seconds);
int net_recv_fn(void *ctx, void *buf, int cap);   /* vwa_recv_fn over a socket (ctx = int *) */

/* user memory block helpers: NULL (and *uid = -1) on failure */
void *block_alloc(SceUID *uid, unsigned int size);
void block_free(SceUID uid);

#endif

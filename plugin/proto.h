/* Wire-protocol helpers shared by the command and FTP servers. Pure: host-tested in tests/c. */
#ifndef VWA_PROTO_H
#define VWA_PROTO_H
#include "pure.h"

/* ---- line framing ----
 * A line is terminated by '\n' (an optional '\r' before it is stripped). A line whose content does not fit
 * (out capacity or the 1024-byte buffer) is discarded through its delimiter and reported as LINE_TOO_LONG:
 * no part of it, in particular not its suffix, is ever returned as a line. A line containing a NUL byte is
 * discarded as LINE_BAD. A partial line at EOF is never returned. */
#define LINE_EOF      (-1)
#define LINE_TOO_LONG (-2)
#define LINE_BAD      (-3)
#define LINE_BUF      1024
typedef int (*vwa_recv_fn)(void *ctx, void *buf, int cap);   /* >0 bytes, 0 EOF, <0 error */
typedef struct {
  int len;
  int discarding;      /* inside an oversized line: dropping bytes up to its '\n' */
  char buf[LINE_BUF];
} LineBuf;
int line_read(LineBuf *r, vwa_recv_fn fn, void *ctx, char *out, int cap);

/* ---- strict argument parsing ---- */
/* Next space-separated token into tok. Returns its length, 0 at the end, -1 if longer than cap-1 (the
 * token is skipped). */
int tok_next(const char **p, char *tok, int cap);
/* Whole token as an unsigned number (decimal, or hex with 0x). 0 ok; -1 empty, junk, or > max. */
int parse_uint(const char *tok, uint32_t max, uint32_t *out);
/* "cross+up" or "0x4000" -> nonzero mask of known buttons. 0 ok; -1 with bad set to the offending part
 * (always a terminated string). Unknown names, empty parts, a zero mask and unknown bits are rejected. */
int parse_buttons(const char *tok, uint32_t *mask, char *bad, int badcap);
#define VWA_BUTTONS_KNOWN 0x4031FFFFu   /* union of the SCE_CTRL_* bits named in proto.c */
/* Title ID: 9 characters A-Z / 0-9 (lower case is made upper case in place). 1 if valid. */
int titleid_ok(char *s);

uint64_t fnv1a64(const void *data, size_t n);

/* ---- bounded JSON / text building: never writes past cap; overflow is sticky and must be checked ---- */
typedef struct { char *p; int cap, len, overflow; } JBuf;
void jb_init(JBuf *j, char *buf, int cap);
void jb_add(JBuf *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void jb_str(JBuf *j, const char *s);        /* JSON string literal, escaped */

void hex_encode(const uint8_t *in, int n, char *out);   /* out: 2n+1 */
int hex_decode(const char *in, uint8_t *out, int max);  /* bytes, or -1 (odd length, junk, too long) */

#endif

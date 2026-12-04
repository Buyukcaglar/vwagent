/* line framing (AG05), strict parsers, buttons, title IDs, bounded JSON */
#include "t.h"
#include "../../plugin/proto.h"

typedef struct { const char *chunks[16]; int lens[16]; int n, i, err_at; } Script;
static int recv_script(void *ctx, void *buf, int cap) {
  Script *s = ctx;
  if (s->err_at && s->i == s->err_at) return -5;
  if (s->i >= s->n) return 0;
  int len = s->lens[s->i] ? s->lens[s->i] : (int)strlen(s->chunks[s->i]);
  if (len > cap) {   /* deliver what fits, keep the rest */
    memcpy(buf, s->chunks[s->i], cap);
    s->chunks[s->i] += cap;
    s->lens[s->i] = len - cap;
    return cap;
  }
  memcpy(buf, s->chunks[s->i], len);
  s->i++;
  return len;
}
#define SCRIPT(...) do { const char *_c[] = {__VA_ARGS__}; memset(&sc, 0, sizeof(sc)); sc.n = (int)(sizeof(_c) / sizeof(_c[0])); \
    for (int _k = 0; _k < sc.n; _k++) { sc.chunks[_k] = _c[_k]; } memset(&lb, 0, sizeof(lb)); } while (0)

static char big[4096];

int main(void) {
  Script sc;
  LineBuf lb;
  char out[512];
  /* fragmented and coalesced */
  SCRIPT("pi", "ng\npress cr", "oss 120\r\nst", "ate\n");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 4); CHECK_STR(out, "ping");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 15); CHECK_STR(out, "press cross 120");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 5); CHECK_STR(out, "state");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_EOF);
  /* all coalesced in one segment */
  SCRIPT("a\nb\r\n\nc\n");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 1); CHECK_STR(out, "a");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 1); CHECK_STR(out, "b");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 0); CHECK_STR(out, "");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 1); CHECK_STR(out, "c");
  /* the audit reproducer: 1024 x then "reboot\n" must never yield "reboot" */
  memset(big, 'x', 1024); memcpy(big + 1024, "reboot\nping\n", 13);
  SCRIPT(big);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_TOO_LONG);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 4); CHECK_STR(out, "ping");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_EOF);
  /* oversized line delivered in pieces, the delimiter in a later segment */
  memset(big, 'y', 3000); big[3000] = 0;
  SCRIPT(big, "yyyy", "reboot\nquit\n");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_TOO_LONG);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 4); CHECK_STR(out, "quit");
  /* exact boundaries against the output capacity: 511 fits in 512, 512 does not (never truncated) */
  memset(big, 'z', 511); memcpy(big + 511, "\n", 2);
  SCRIPT(big);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 511);
  memset(big, 'z', 512); memcpy(big + 512, "\nok\n", 5);
  SCRIPT(big);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_TOO_LONG);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 2); CHECK_STR(out, "ok");
  /* the buffer boundary: 1023 content + '\n' fits the 1024 buffer exactly; with CRLF 1022 + "\r\n" */
  {
    static char o2[2048];
    memset(big, 'w', 1023); memcpy(big + 1023, "\n", 2);
    SCRIPT(big);
    CHECK_EQ(line_read(&lb, recv_script, &sc, o2, sizeof(o2)), 1023);
    memset(big, 'w', 1024); memcpy(big + 1024, "\n", 2);
    SCRIPT(big);
    CHECK_EQ(line_read(&lb, recv_script, &sc, o2, sizeof(o2)), LINE_TOO_LONG);
    memset(big, 'w', 1022); memcpy(big + 1022, "\r\n", 3);
    SCRIPT(big);
    CHECK_EQ(line_read(&lb, recv_script, &sc, o2, sizeof(o2)), 1022);
  }
  /* EOF in the middle of a line: the partial line is not returned */
  SCRIPT("ping\nreb");
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 4);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_EOF);
  /* receive error */
  SCRIPT("pi", "ng\n");
  sc.err_at = 1;
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_EOF);
  /* NUL inside a line */
  SCRIPT("x");
  sc.chunks[0] = "reboot\0x\nping\n"; sc.lens[0] = 14;
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), LINE_BAD);
  CHECK_EQ(line_read(&lb, recv_script, &sc, out, sizeof(out)), 4); CHECK_STR(out, "ping");

  /* tokens */
  const char *p = "  cross+up   120 ";
  char tok[8];
  CHECK_EQ(tok_next(&p, tok, sizeof(tok)), -1);                  /* 8 chars do not fit 8 bytes: never truncated */
  { char t9[9]; CHECK_EQ(tok_next(&p, t9, sizeof(t9)), 3); CHECK_STR(t9, "120"); CHECK_EQ(tok_next(&p, t9, sizeof(t9)), 0); }
  p = "abc 1"; CHECK_EQ(tok_next(&p, tok, 4), 3); CHECK_STR(tok, "abc"); CHECK_EQ(tok_next(&p, tok, 4), 1); CHECK_EQ(tok_next(&p, tok, 4), 0);
  p = "abcdef x"; CHECK_EQ(tok_next(&p, tok, 4), -1); CHECK_EQ(tok_next(&p, tok, 4), 1); CHECK_STR(tok, "x");

  /* numbers */
  uint32_t v;
  CHECK_EQ(parse_uint("120", 60000, &v), 0); CHECK_EQ(v, 120);
  CHECK_EQ(parse_uint("60000", 60000, &v), 0);
  CHECK_EQ(parse_uint("60001", 60000, &v), -1);
  CHECK_EQ(parse_uint("4294967295", 0xFFFFFFFFu, &v), 0); CHECK_EQ(v, 4294967295u);
  CHECK_EQ(parse_uint("4294967296", 0xFFFFFFFFu, &v), -1);       /* wrapped to 0 before */
  CHECK_EQ(parse_uint("4294967396", 959, &v), -1);               /* wrapped to 100 before: passed the bounds check */
  CHECK_EQ(parse_uint("99999999999999999999999", 0xFFFFFFFFu, &v), -1);
  CHECK_EQ(parse_uint("", 10, &v), -1);
  CHECK_EQ(parse_uint("12a", 1000, &v), -1);
  CHECK_EQ(parse_uint("-1", 1000, &v), -1);
  CHECK_EQ(parse_uint("0x", 1000, &v), -1);
  CHECK_EQ(parse_uint("0x10", 1000, &v), 0); CHECK_EQ(v, 16);
  CHECK_EQ(parse_uint("abc", 1000, &v), -1);

  /* buttons */
  char bad[16] = "garbage";
  uint32_t m;
  CHECK_EQ(parse_buttons("cross", &m, bad, sizeof(bad)), 0); CHECK_EQ(m, 0x4000); CHECK_STR(bad, "");
  CHECK_EQ(parse_buttons("up+cross", &m, bad, sizeof(bad)), 0); CHECK_EQ(m, 0x4010);
  CHECK_EQ(parse_buttons("l+r", &m, bad, sizeof(bad)), 0); CHECK_EQ(m, 0x300);
  CHECK_EQ(parse_buttons("0x4000", &m, bad, sizeof(bad)), 0); CHECK_EQ(m, 0x4000);
  CHECK_EQ(parse_buttons("", &m, bad, sizeof(bad)), -1); CHECK_STR(bad, "(none)");
  CHECK_EQ(parse_buttons("cross+", &m, bad, sizeof(bad)), -1); CHECK_STR(bad, "(empty)");
  CHECK_EQ(parse_buttons("+cross", &m, bad, sizeof(bad)), -1);
  CHECK_EQ(parse_buttons("crosss", &m, bad, sizeof(bad)), -1); CHECK_STR(bad, "crosss");
  CHECK_EQ(parse_buttons("0x0", &m, bad, sizeof(bad)), -1);
  CHECK_EQ(parse_buttons("0x80000000", &m, bad, sizeof(bad)), -1);       /* unknown bit */
  CHECK_EQ(parse_buttons("0x100000000", &m, bad, sizeof(bad)), -1);      /* overflow */
  CHECK_EQ(parse_buttons("aaaaaaaaaaaaaaaaaaaaacross", &m, bad, sizeof(bad)), -1); CHECK_EQ(strlen(bad), 15);
  CHECK_EQ(parse_buttons("Cross", &m, bad, sizeof(bad)), -1);            /* names are lower case */

  /* title IDs */
  char t1[] = "vitashell", t2[] = "ABCD1234", t3[] = "ABCD12345X", t4[] = "ABC/12345", t5[] = "NFSSE0001";
  CHECK(titleid_ok(t1)); CHECK_STR(t1, "VITASHELL");
  CHECK(!titleid_ok(t2)); CHECK(!titleid_ok(t3)); CHECK(!titleid_ok(t4)); CHECK(titleid_ok(t5));

  /* bounded JSON */
  char jb_buf[16];
  JBuf j;
  jb_init(&j, jb_buf, sizeof(jb_buf));
  jb_add(&j, "{\"a\":%d", 1); CHECK(!j.overflow);
  jb_add(&j, ",\"long\":\"%s\"}", "0123456789"); CHECK(j.overflow); CHECK(strlen(jb_buf) < sizeof(jb_buf));
  jb_add(&j, "x"); CHECK(j.overflow);
  char sbuf[64];
  jb_init(&j, sbuf, sizeof(sbuf));
  jb_str(&j, "a\"b\\c\n"); CHECK(!j.overflow); CHECK_STR(sbuf, "\"a\\\"b\\\\c\\u000a\"");
  jb_init(&j, sbuf, 6); jb_str(&j, "abcdef"); CHECK(j.overflow);

  /* hex */
  uint8_t bin[4];
  char hx[9];
  CHECK_EQ(hex_decode("00ff10Ab", bin, 4), 4); hex_encode(bin, 4, hx); CHECK_STR(hx, "00ff10ab");
  CHECK_EQ(hex_decode("abc", bin, 4), -1); CHECK_EQ(hex_decode("zz", bin, 4), -1); CHECK_EQ(hex_decode("0011223344", bin, 4), -1);
  CHECK_EQ(fnv1a64("", 0), 0xcbf29ce484222325ULL);
  DONE();
}

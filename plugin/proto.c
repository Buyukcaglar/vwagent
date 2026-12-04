#include "proto.h"

int line_read(LineBuf *r, vwa_recv_fn fn, void *ctx, char *out, int cap) {
  for (;;) {
    for (int i = 0; i < r->len; i++) {
      if (r->buf[i] != '\n') continue;
      int n = i, too_long = r->discarding, bad = 0;
      if (n > 0 && r->buf[n - 1] == '\r') n--;
      if (!too_long && n > cap - 1) too_long = 1;
      if (!too_long)
        for (int k = 0; k < n; k++)
          if (!r->buf[k]) { bad = 1; break; }
      if (!too_long && !bad) {
        memcpy(out, r->buf, n);
        out[n] = 0;
      }
      memmove(r->buf, r->buf + i + 1, r->len - i - 1);
      r->len -= i + 1;
      r->discarding = 0;
      return too_long ? LINE_TOO_LONG : bad ? LINE_BAD : n;
    }
    if (r->len == (int)sizeof(r->buf)) {   /* no delimiter in a full buffer: drop up to the next '\n' */
      r->discarding = 1;
      r->len = 0;
    }
    int n = fn(ctx, r->buf + r->len, (int)sizeof(r->buf) - r->len);
    if (n <= 0) return LINE_EOF;
    if (n > (int)sizeof(r->buf) - r->len) return LINE_EOF;   /* a misbehaving recv: never overrun */
    r->len += n;
  }
}

int tok_next(const char **pp, char *tok, int cap) {
  const char *p = *pp;
  while (*p == ' ') p++;
  int n = 0, over = 0;
  while (*p && *p != ' ') {
    if (n < cap - 1) tok[n++] = *p;
    else over = 1;
    p++;
  }
  if (cap > 0) tok[n < cap ? n : cap - 1] = 0;
  *pp = p;
  return over ? -1 : n;
}

int parse_uint(const char *s, uint32_t max, uint32_t *out) {
  uint64_t v = 0;
  int hex = s[0] == '0' && (s[1] == 'x' || s[1] == 'X'), digits = 0;
  if (hex) s += 2;
  for (; *s; s++, digits++) {
    int d;
    if (*s >= '0' && *s <= '9') d = *s - '0';
    else if (hex && *s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
    else if (hex && *s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
    else return -1;
    v = v * (hex ? 16 : 10) + (uint64_t)d;
    if (v > max) return -1;
  }
  if (!digits) return -1;
  *out = (uint32_t)v;
  return 0;
}

static const struct { const char *name; uint32_t bit; } BUTTONS[] = {
  {"select", 0x1}, {"l3", 0x2}, {"r3", 0x4}, {"start", 0x8}, {"up", 0x10}, {"right", 0x20}, {"down", 0x40},
  {"left", 0x80}, {"l", 0x100}, {"l2", 0x100}, {"r", 0x200}, {"r2", 0x200}, {"l1", 0x400}, {"r1", 0x800},
  {"triangle", 0x1000}, {"circle", 0x2000}, {"cross", 0x4000}, {"square", 0x8000}, {"ps", 0x10000},
  {"volup", 0x100000}, {"voldown", 0x200000}, {"power", 0x40000000}, {NULL, 0}};

static void set_bad(char *bad, int cap, const char *s, int n) {
  if (cap <= 0) return;
  if (n > cap - 1) n = cap - 1;
  memcpy(bad, s, n);
  bad[n] = 0;
}

int parse_buttons(const char *s, uint32_t *mask_out, char *bad, int badcap) {
  uint32_t mask = 0;
  set_bad(bad, badcap, "", 0);
  if (!*s) { set_bad(bad, badcap, "(none)", 6); return -1; }
  for (;;) {
    const char *e = s;
    while (*e && *e != '+') e++;
    int n = (int)(e - s);
    if (!n) { set_bad(bad, badcap, "(empty)", 7); return -1; }
    if (n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
      char t[16];
      uint32_t v;
      if (n > 10) { set_bad(bad, badcap, s, n); return -1; }
      memcpy(t, s, n);
      t[n] = 0;
      if (parse_uint(t, 0xFFFFFFFFu, &v) < 0 || !v || (v & ~VWA_BUTTONS_KNOWN)) { set_bad(bad, badcap, s, n); return -1; }
      mask |= v;
    } else {
      int i;
      for (i = 0; BUTTONS[i].name; i++)
        if ((int)strlen(BUTTONS[i].name) == n && !strncmp(BUTTONS[i].name, s, n)) break;
      if (!BUTTONS[i].name) { set_bad(bad, badcap, s, n); return -1; }
      mask |= BUTTONS[i].bit;
    }
    if (!*e) break;
    s = e + 1;
  }
  *mask_out = mask;
  return 0;
}

int titleid_ok(char *s) {
  int n = 0;
  for (; s[n]; n++) {
    if (s[n] >= 'a' && s[n] <= 'z') s[n] -= 32;
    if (!((s[n] >= 'A' && s[n] <= 'Z') || (s[n] >= '0' && s[n] <= '9'))) return 0;
  }
  return n == 9;
}

uint64_t fnv1a64(const void *data, size_t n) {
  const unsigned char *p = data;
  uint64_t h = 0xcbf29ce484222325ULL;
  while (n--) { h ^= *p++; h *= 0x100000001b3ULL; }
  return h;
}

void jb_init(JBuf *j, char *buf, int cap) {
  j->p = buf; j->cap = cap; j->len = 0; j->overflow = 0;
  if (cap > 0) buf[0] = 0;
}

void jb_add(JBuf *j, const char *fmt, ...) {
  if (j->overflow) return;
  int room = j->cap - j->len;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(j->p + j->len, room, fmt, ap);
  va_end(ap);
  /* sceClibVsnprintf may return the truncated count: a result that fills the room is treated as overflow */
  if (n < 0 || n >= room - 1) { j->overflow = 1; j->p[j->len] = 0; return; }
  j->len += n;
}

void jb_str(JBuf *j, const char *s) {
  if (j->overflow) return;
  int start = j->len;
  if (j->len + 2 > j->cap - 1) { j->overflow = 1; return; }
  j->p[j->len++] = '"';
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    char esc[8];
    int n = 0;
    if (c == '"' || c == '\\') { esc[0] = '\\'; esc[1] = (char)c; n = 2; }
    else if (c < 0x20) { const char *h = "0123456789abcdef"; esc[0] = '\\'; esc[1] = 'u'; esc[2] = '0'; esc[3] = '0'; esc[4] = h[c >> 4]; esc[5] = h[c & 15]; n = 6; }
    else { esc[0] = (char)c; n = 1; }
    if (j->len + n + 1 > j->cap - 1) { j->overflow = 1; j->len = start; j->p[start] = 0; return; }
    memcpy(j->p + j->len, esc, n);
    j->len += n;
  }
  j->p[j->len++] = '"';
  j->p[j->len] = 0;
}

void hex_encode(const uint8_t *in, int n, char *out) {
  const char *h = "0123456789abcdef";
  for (int i = 0; i < n; i++) { out[2 * i] = h[in[i] >> 4]; out[2 * i + 1] = h[in[i] & 15]; }
  out[2 * n] = 0;
}

int hex_decode(const char *in, uint8_t *out, int max) {
  int n = 0;
  for (; in[0]; in += 2) {
    if (!in[1] || n >= max) return -1;
    int v = 0;
    for (int k = 0; k < 2; k++) {
      char c = in[k];
      int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (d < 0) return -1;
      v = v * 16 + d;
    }
    out[n++] = (uint8_t)v;
  }
  return n;
}

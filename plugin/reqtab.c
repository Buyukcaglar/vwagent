#include "reqtab.h"

enum { E_FREE = 0, E_RUNNING, E_DONE };
#define REPLY_DROPPED "ERR E_REPLY_NOT_KEPT the request ran once; its reply was too long to keep"

void rt_init(ReqTab *t) {
  vwa_mutex_init(&t->m, "vwa_reqtab");
  memset(&t->c, 0, sizeof(t->c));
  memset(&t->e, 0, sizeof(t->e));
  t->tick = 0;
  t->executed = t->replayed = t->in_progress = t->reused = t->evicted = t->unknown_client = t->full = 0;
  t->entries_dropped = t->clients_dropped = t->other = 0;
}

static int nonce_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

int rt_parse_id(const char *s, char *nonce, uint32_t *seq) {
  int n = 0;
  while (s[n] && s[n] != '.') {
    if (!nonce_char(s[n]) || n >= RT_NONCE - 1) return -1;
    n++;
  }
  if (!n || s[n] != '.') return -1;
  memcpy(nonce, s, n);
  nonce[n] = 0;
  const char *p = s + n + 1;
  uint64_t v = 0;
  int d = 0;
  for (; *p; p++, d++) {
    if (*p < '0' || *p > '9' || d >= 10) return -1;
    v = v * 10 + (uint64_t)(*p - '0');
  }
  if (!d || !v || v > 0x7FFFFFFF) return -1;
  *seq = (uint32_t)v;
  return 0;
}

static int find_entry(ReqTab *t, const char *nonce, uint32_t seq) {
  for (int i = 0; i < RT_ENTRIES; i++)
    if (t->e[i].state != E_FREE && t->e[i].seq == seq && !strcmp(t->e[i].nonce, nonce)) return i;
  return -1;
}
static int find_client(ReqTab *t, const char *nonce) {
  for (int i = 0; i < RT_CLIENTS; i++)
    if (t->c[i].inuse && !strcmp(t->c[i].nonce, nonce)) return i;
  return -1;
}
static void copy_reply(char *dst, int cap, const char *src) {
  if (cap <= 0) return;
  int n = (int)strlen(src);
  if (n > cap - 1) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = 0;
}

int rt_begin(ReqTab *t, const char *nonce, uint32_t seq, uint64_t hash, uint64_t who, char *reply, int cap) {
  vwa_lock(&t->m);
  uint32_t now = ++t->tick;
  int r, i = find_entry(t, nonce, seq);
  if (i >= 0) {
    if (t->e[i].who != who) { r = RT_OTHER; t->other++; }
    else if (t->e[i].hash != hash) { r = RT_REUSE; t->reused++; }
    else if (t->e[i].state == E_RUNNING) { r = RT_IN_PROGRESS; t->in_progress++; }
    else { r = RT_REPLAY; t->replayed++; t->e[i].used = now; copy_reply(reply, cap, t->e[i].reply); }
    goto out;
  }
  int c = find_client(t, nonce);
  if (c < 0) {
    if (seq != 1) { r = RT_UNKNOWN_CLIENT; t->unknown_client++; goto out; }
    int lru = 0;
    for (int k = 0; k < RT_CLIENTS; k++) {
      if (!t->c[k].inuse) { lru = k; break; }
      if (t->c[k].used < t->c[lru].used) lru = k;
    }
    if (t->c[lru].inuse) t->clients_dropped++;
    copy_reply(t->c[lru].nonce, RT_NONCE, nonce);
    t->c[lru].high = 0;
    t->c[lru].inuse = 1;
    c = lru;
  }
  t->c[c].used = now;
  if (seq <= t->c[c].high) { r = RT_EVICTED; t->evicted++; goto out; }
  int slot = -1;
  for (int k = 0; k < RT_ENTRIES; k++) {
    if (t->e[k].state == E_FREE) { slot = k; break; }
    if (t->e[k].state == E_DONE && (slot < 0 || t->e[k].used < t->e[slot].used)) slot = k;
  }
  if (slot < 0) { r = RT_FULL; t->full++; goto out; }
  if (t->e[slot].state == E_DONE) t->entries_dropped++;
  copy_reply(t->e[slot].nonce, RT_NONCE, nonce);
  t->e[slot].seq = seq;
  t->e[slot].hash = hash;
  t->e[slot].who = who;
  t->e[slot].state = E_RUNNING;
  t->e[slot].used = now;
  t->e[slot].reply[0] = 0;
  t->c[c].high = seq;
  t->executed++;
  r = RT_EXECUTE;
out:
  vwa_unlock(&t->m);
  return r;
}

void rt_finish(ReqTab *t, const char *nonce, uint32_t seq, const char *reply) {
  vwa_lock(&t->m);
  int i = find_entry(t, nonce, seq);
  if (i >= 0) {
    if ((int)strlen(reply) > RT_REPLY - 1) copy_reply(t->e[i].reply, RT_REPLY, REPLY_DROPPED);
    else copy_reply(t->e[i].reply, RT_REPLY, reply);
    t->e[i].state = E_DONE;
    t->e[i].used = ++t->tick;
  }
  vwa_unlock(&t->m);
}

int rt_status(ReqTab *t, const char *nonce, uint32_t seq, uint64_t who, char *reply, int cap) {
  vwa_lock(&t->m);
  int r, i = find_entry(t, nonce, seq);
  if (i >= 0) {
    r = t->e[i].who != who ? RT_S_OTHER : t->e[i].state == E_RUNNING ? RT_S_RUNNING : RT_S_DONE;
    if (r == RT_S_DONE) copy_reply(reply, cap, t->e[i].reply);
  } else {
    int c = find_client(t, nonce);
    if (c < 0) r = RT_S_UNKNOWN_CLIENT;
    else r = seq > t->c[c].high ? RT_S_NEVER : RT_S_EVICTED;
  }
  vwa_unlock(&t->m);
  return r;
}

const char *rt_status_str(int s) {
  switch (s) {
    case RT_S_DONE: return "done";
    case RT_S_RUNNING: return "running";
    case RT_S_NEVER: return "never-seen";
    case RT_S_EVICTED: return "evicted";
    case RT_S_UNKNOWN_CLIENT: return "unknown-client";
    case RT_S_OTHER: return "other-principal";
  }
  return "?";
}

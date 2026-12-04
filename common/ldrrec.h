/*
 * vwagent A/B update record, shared by the boot loader (loader/main.c), the host tests and, as a Python
 * port, host/vwaldr.py. Pure C: no SDK calls.
 *
 * Layout on the console (all on ur0:, which is mounted when *KERNEL plugins load):
 *   ur0:tai/vwagent.skprx            the loader (this never changes during an update)
 *   ur0:tai/vwagent.suprx            the SceShell plugin taiHEN loads; the loader copies it from the slot it
 *                                    boots, before SceShell starts
 *   ur0:tai/vwagent/{a,b}/vwagent.skprx, vwagent.suprx   the two slots
 *   ur0:tai/vwagent/rec0.txt, rec1.txt                   the record, written alternately
 *
 * A record is one line:
 *   vwaldr1 seq=<n> active=<a|b> pending=<-|a|b> tries=<n> failed=<-|a|b> a=<ks>:<kcrc>,<us>:<ucrc> b=... crc=<hex>
 * crc is the CRC-32 of everything before " crc=". The newest valid record (highest seq) wins; a write goes to
 * rec<seq % 2>, so a torn write damages only the record being written and the older one stays valid.
 *
 * Boot decision (ldr_decide): a pending slot is tried once (tries 0 -> 1). If the next boot still finds it
 * pending (nobody committed it after checking its health), or its files do not match the record, the loader
 * rolls back to the active slot. The new plugin never has to repair itself: the loader is old code.
 */
#ifndef VWA_LDRREC_H
#define VWA_LDRREC_H
#include <stdint.h>

#define LDR_MAX_TRIES 1
#define LDR_REC_MAX   256

typedef struct { uint32_t ksize, kcrc, usize, ucrc; int set; } LdrSums;
typedef struct {
  uint32_t seq;
  char active, pending, failed;   /* 'a' / 'b', pending/failed may be '-' */
  uint32_t tries;
  LdrSums slot[2];                /* [0] = a, [1] = b */
} LdrRec;

static inline uint32_t ldr_crc32_update(uint32_t crc, const void *data, uint32_t n) {
  const unsigned char *p = (const unsigned char *)data;
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
  }
  return ~crc;
}

static inline int ldr_slot_index(char c) { return c == 'a' ? 0 : c == 'b' ? 1 : -1; }

/* tiny formatter (the kernel has no snprintf with these guarantees) */
static inline int ldr_put_s(char *o, int n, int cap, const char *s) {
  if (n < 0) return -1;
  while (*s) { if (n >= cap - 1) return -1; o[n++] = *s++; }
  return n;
}
static inline int ldr_put_u(char *o, int n, int cap, uint32_t v, int hex) {
  char t[12];
  if (n < 0) return -1;
  int k = 0;
  do { uint32_t d = hex ? v & 15 : v % 10; t[k++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v = hex ? v >> 4 : v / 10; } while (v);
  if (hex) while (k < 8) t[k++] = '0';
  while (k) { if (n >= cap - 1) return -1; o[n++] = t[--k]; }
  return n;
}
static inline int ldr_put_c(char *o, int n, int cap, char c) { if (n < 0 || n >= cap - 1) return -1; o[n++] = c; return n; }

/* Writes the record line (with '\n') into out; returns its length or -1. */
static inline int ldr_format(const LdrRec *r, char *out, int cap) {
  int n = 0;
  n = ldr_put_s(out, n, cap, "vwaldr1 seq="); if (n < 0) return -1;
  n = ldr_put_u(out, n, cap, r->seq, 0); if (n < 0) return -1;
  n = ldr_put_s(out, n, cap, " active="); n = ldr_put_c(out, n, cap, r->active); if (n < 0) return -1;
  n = ldr_put_s(out, n, cap, " pending="); n = ldr_put_c(out, n, cap, r->pending); if (n < 0) return -1;
  n = ldr_put_s(out, n, cap, " tries="); if (n < 0) return -1;
  n = ldr_put_u(out, n, cap, r->tries, 0); if (n < 0) return -1;
  n = ldr_put_s(out, n, cap, " failed="); n = ldr_put_c(out, n, cap, r->failed); if (n < 0) return -1;
  for (int i = 0; i < 2; i++) {
    n = ldr_put_s(out, n, cap, i ? " b=" : " a="); if (n < 0) return -1;
    const LdrSums *s = &r->slot[i];
    if (!s->set) { n = ldr_put_c(out, n, cap, '-'); if (n < 0) return -1; continue; }
    n = ldr_put_u(out, n, cap, s->ksize, 0); n = ldr_put_c(out, n, cap, ':'); if (n < 0) return -1;
    n = ldr_put_u(out, n, cap, s->kcrc, 1); n = ldr_put_c(out, n, cap, ','); if (n < 0) return -1;
    n = ldr_put_u(out, n, cap, s->usize, 0); n = ldr_put_c(out, n, cap, ':'); if (n < 0) return -1;
    n = ldr_put_u(out, n, cap, s->ucrc, 1); if (n < 0) return -1;
  }
  uint32_t crc = ldr_crc32_update(0, out, (uint32_t)n);
  n = ldr_put_s(out, n, cap, " crc="); if (n < 0) return -1;
  n = ldr_put_u(out, n, cap, crc, 1); n = ldr_put_c(out, n, cap, '\n'); if (n < 0) return -1;
  out[n] = 0;
  return n;
}

/* parser helpers: strict, no whitespace slack */
static inline const char *ldr_lit(const char *p, const char *e, const char *lit) {
  while (*lit) { if (p >= e || *p != *lit) return 0; p++; lit++; }
  return p;
}
static inline const char *ldr_num(const char *p, const char *e, uint32_t *v, int hex) {
  uint64_t x = 0;
  int k = 0;
  for (; p < e; p++, k++) {
    int d = *p >= '0' && *p <= '9' ? *p - '0' : hex && *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 : -1;
    if (d < 0) break;
    x = x * (hex ? 16 : 10) + (uint64_t)d;
    if (x > 0xFFFFFFFFu || k > 10) return 0;
  }
  if (!k || (hex && k != 8)) return 0;
  *v = (uint32_t)x;
  return p;
}
static inline const char *ldr_slotc(const char *p, const char *e, char *c, int allow_none) {
  if (p >= e) return 0;
  if (*p == 'a' || *p == 'b' || (allow_none && *p == '-')) { *c = *p; return p + 1; }
  return 0;
}

/* Parses one record from buf[0..len). 0 = valid. */
static inline int ldr_parse(const char *buf, int len, LdrRec *r) {
  const char *p = buf, *e = buf + len;
  while (e > p && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == 0)) e--;
  /* the crc covers everything before " crc=" */
  const char *c = e;
  if (e - p < 14) return -1;
  c = e - 13;                       /* " crc=" + 8 hex */
  const char *q = ldr_lit(c, e, " crc=");
  uint32_t want;
  if (!q || !(q = ldr_num(q, e, &want, 1)) || q != e) return -1;
  if (ldr_crc32_update(0, p, (uint32_t)(c - p)) != want) return -1;
  e = c;
  LdrRec t;
  for (int i = 0; i < 2; i++) t.slot[i].set = 0;
  if (!(p = ldr_lit(p, e, "vwaldr1 seq=")) || !(p = ldr_num(p, e, &t.seq, 0))) return -1;
  if (!(p = ldr_lit(p, e, " active=")) || !(p = ldr_slotc(p, e, &t.active, 0))) return -1;
  if (!(p = ldr_lit(p, e, " pending=")) || !(p = ldr_slotc(p, e, &t.pending, 1))) return -1;
  if (!(p = ldr_lit(p, e, " tries=")) || !(p = ldr_num(p, e, &t.tries, 0))) return -1;
  if (!(p = ldr_lit(p, e, " failed=")) || !(p = ldr_slotc(p, e, &t.failed, 1))) return -1;
  for (int i = 0; i < 2; i++) {
    if (!(p = ldr_lit(p, e, i ? " b=" : " a="))) return -1;
    if (p < e && *p == '-') { p++; continue; }
    LdrSums *s = &t.slot[i];
    if (!(p = ldr_num(p, e, &s->ksize, 0)) || !(p = ldr_lit(p, e, ":")) || !(p = ldr_num(p, e, &s->kcrc, 1)) ||
        !(p = ldr_lit(p, e, ",")) || !(p = ldr_num(p, e, &s->usize, 0)) || !(p = ldr_lit(p, e, ":")) ||
        !(p = ldr_num(p, e, &s->ucrc, 1)))
      return -1;
    s->set = 1;
  }
  if (p != e) return -1;
  if (t.pending == t.active) return -1;
  *r = t;
  return 0;
}

/* Picks the newest valid record. valid[i] says whether recs[i] parsed. Returns index or -1. */
static inline int ldr_pick(const LdrRec recs[2], const int valid[2]) {
  if (valid[0] && valid[1]) return recs[1].seq > recs[0].seq ? 1 : 0;
  return valid[0] ? 0 : valid[1] ? 1 : -1;
}

enum { LDR_BOOT_NONE = 0 };
enum { LDR_R_NORECORD = 1, LDR_R_ACTIVE, LDR_R_TRYING, LDR_R_ROLLBACK_UNCONFIRMED, LDR_R_ROLLBACK_BADSLOT,
       LDR_R_ACTIVE_DAMAGED, LDR_R_NOTHING_VALID, LDR_R_TRY_UNRECORDED };
static inline const char *ldr_reason_str(int r) {
  switch (r) {
    case LDR_R_NORECORD: return "no-record";
    case LDR_R_ACTIVE: return "active";
    case LDR_R_TRYING: return "trying-pending";
    case LDR_R_ROLLBACK_UNCONFIRMED: return "rollback-unconfirmed";
    case LDR_R_ROLLBACK_BADSLOT: return "rollback-bad-slot";
    case LDR_R_ACTIVE_DAMAGED: return "active-damaged-using-other";
    case LDR_R_NOTHING_VALID: return "nothing-valid";
    case LDR_R_TRY_UNRECORDED: return "try-not-recorded-using-active";
  }
  return "?";
}

/* Boot decision. have_rec: r is valid. slot_ok[i]: slot i's files match r->slot[i] (or, without a record,
 * simply exist). Returns the slot to boot ('a', 'b' or 0) and updates *r; *write says whether *r changed and
 * must be written (with seq + 1) before booting. */
static inline char ldr_decide(LdrRec *r, int have_rec, const int slot_ok[2], int *write, int *reason) {
  *write = 0;
  if (!have_rec) {
    *reason = LDR_R_NORECORD;
    return slot_ok[0] ? 'a' : slot_ok[1] ? 'b' : 0;
  }
  int act = ldr_slot_index(r->active), pen = ldr_slot_index(r->pending);
  if (pen >= 0) {
    if (r->tries >= LDR_MAX_TRIES || !slot_ok[pen] || !r->slot[pen].set) {
      *reason = r->tries >= LDR_MAX_TRIES ? LDR_R_ROLLBACK_UNCONFIRMED : LDR_R_ROLLBACK_BADSLOT;
      r->failed = r->pending;
      r->pending = '-';
      r->tries = 0;
      *write = 1;
    } else {
      r->tries++;
      *write = 1;
      *reason = LDR_R_TRYING;
      return r->pending;
    }
  } else *reason = LDR_R_ACTIVE;
  if (slot_ok[act]) return r->active;
  int other = 1 - act;
  if (slot_ok[other] && r->slot[other].set && r->failed != (other ? 'b' : 'a')) {
    *reason = LDR_R_ACTIVE_DAMAGED;
    return other ? 'b' : 'a';
  }
  *reason = LDR_R_NOTHING_VALID;
  return 0;
}

/* After the kernel module of the slot being tried failed to load: roll back at once. */
static inline void ldr_fail_pending(LdrRec *r) {
  if (r->pending != '-') { r->failed = r->pending; r->pending = '-'; r->tries = 0; }
}

/* Commit: the host checked the health of the slot that booted. With nothing pending, a booted slot other
 * than the active one means the active slot's files were damaged (LDR_R_ACTIVE_DAMAGED) and the loader
 * fell back to the other, good slot: committing adopts it as the active slot. Without this the record
 * could not be repaired over the API (staging refuses both the active and the running slot). */
static inline int ldr_commit(LdrRec *r, char booted) {
  if (r->pending == '-') {
    if (booted == r->active) return 0;                                /* nothing to do */
    int b = ldr_slot_index(booted);
    if (b < 0 || !r->slot[b].set || r->failed == booted) return -1;
    r->active = booted; r->tries = 0;
    return 1;
  }
  if (booted != r->pending) return -1;                                /* commit only what actually runs */
  r->active = r->pending; r->pending = '-'; r->tries = 0; r->failed = '-';
  return 1;
}

/* Rollback: drop the pending slot (the next boot uses the active one). */
static inline int ldr_rollback(LdrRec *r) {
  if (r->pending == '-') return 0;
  r->failed = r->pending; r->pending = '-'; r->tries = 0;
  return 1;
}

/* Stage: slot gets new files (already written and checked against sums by the caller). The running and
 * the active slot are never staged over. */
static inline int ldr_stage(LdrRec *r, char slot, char booted, const LdrSums *sums) {
  int i = ldr_slot_index(slot);
  if (i < 0 || slot == r->active || slot == booted) return -1;
  r->slot[i] = *sums;
  r->slot[i].set = 1;
  r->pending = slot; r->tries = 0; r->failed = '-';
  return 1;
}

#endif

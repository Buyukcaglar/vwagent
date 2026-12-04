/*
 * Synthetic touch gesture state, shared by the kernel module and the host tests (pure C, no SDK calls).
 *
 * One writer (vwaKTouch, serialised by the kernel's ctrl mutex) publishes a gesture; readers run in the
 * touch driver's sampling callback, in user-level SceTouch hooks and in the 64-bit sweeper. Readers never
 * wait: they take a seqlock snapshot and skip the sample if the writer is busy.
 *
 *   - Every gesture gets a fresh nonzero generation. `active` holds the generation of the live gesture.
 *   - A reader that finds its snapshot expired clears `active` with compare-and-swap from the generation it
 *     read, so expiring an old gesture can never cancel a replacement published in the meantime.
 *   - Elapsed time on the 32-bit microsecond clock is `now - start` (unsigned, wrap-safe); anything
 *     at or past total_us (including "negative" values, which only occur 35+ minutes later) is expired.
 *     The clock wraps every 2^32 us (71m35s): a gesture left active that long would come back. The driver
 *     callback clears it at the first sample after it ends, and vwaKTouchSweep clears it on the 64-bit
 *     clock (the plugin calls it every 2 s), so it cannot survive to the wrap even without samples.
 */
#ifndef VWA_GESTURE_H
#define VWA_GESTURE_H
#include <stdint.h>

enum { VG_GEN, VG_PORT, VG_X0, VG_Y0, VG_X1, VG_Y1, VG_START_LOW, VG_PRE, VG_MOVE, VG_TOTAL, VG_ID,
       VG_START_WLO, VG_START_WHI, VG_NWORDS };

typedef struct {
  uint32_t gen;
  int32_t port;
  int32_t x0, y0, x1, y1;
  uint32_t start_low;          /* 32-bit clock at the start */
  uint32_t pre_us, move_us, total_us;
  uint32_t id;
  uint64_t start_wide;         /* 64-bit clock at the start */
} VwaGesture;

typedef struct {
  uint32_t seq;                /* even: stable; odd: the writer is changing w[] */
  uint32_t active;             /* generation of the live gesture, 0 = none */
  uint32_t w[VG_NWORDS];
  uint32_t next_gen;           /* writer only */
  uint32_t cb_expired;         /* expired by a sample reader (callback / user hook) */
  uint32_t sweeps;             /* expired by the 64-bit sweeper */
  uint32_t skipped;            /* snapshots skipped because the writer was busy or the gesture changed */
} VwaGestureState;

#define VG_LOAD(p)      __atomic_load_n((p), __ATOMIC_RELAXED)
#define VG_STORE(p, v)  __atomic_store_n((p), (v), __ATOMIC_RELAXED)

/* Writer: publish a gesture (fields of g except gen). Returns its generation. Callers serialise writers. */
static inline uint32_t vg_publish(VwaGestureState *s, const VwaGesture *g) {
  uint32_t gen = ++s->next_gen;
  if (!gen) gen = ++s->next_gen;
  uint32_t w[VG_NWORDS];
  w[VG_GEN] = gen; w[VG_PORT] = (uint32_t)g->port;
  w[VG_X0] = (uint32_t)g->x0; w[VG_Y0] = (uint32_t)g->y0; w[VG_X1] = (uint32_t)g->x1; w[VG_Y1] = (uint32_t)g->y1;
  w[VG_START_LOW] = g->start_low; w[VG_PRE] = g->pre_us; w[VG_MOVE] = g->move_us; w[VG_TOTAL] = g->total_us;
  w[VG_ID] = g->id; w[VG_START_WLO] = (uint32_t)g->start_wide; w[VG_START_WHI] = (uint32_t)(g->start_wide >> 32);
  /* Seqlock without standalone fences: each word is a release store (ordered after seq = odd), each read
   * an acquire load (ordered before the second seq read). TSAN can check this form. */
  uint32_t q = VG_LOAD(&s->seq);
  VG_STORE(&s->seq, q + 1);
  for (int i = 0; i < VG_NWORDS; i++) __atomic_store_n(&s->w[i], w[i], __ATOMIC_RELEASE);
  __atomic_store_n(&s->seq, q + 2, __ATOMIC_RELEASE);
  __atomic_store_n(&s->active, gen, __ATOMIC_RELEASE);
  return gen;
}

/* Writer: lift now (whatever is active). */
static inline void vg_cancel(VwaGestureState *s) { __atomic_store_n(&s->active, 0, __ATOMIC_RELEASE); }

static inline uint32_t vg_active(const VwaGestureState *s) { return __atomic_load_n(&s->active, __ATOMIC_ACQUIRE); }

/* Reader: consistent snapshot of the live gesture without waiting. 1 = got it, 0 = none / writer busy. */
static inline int vg_snapshot(VwaGestureState *s, VwaGesture *g) {
  uint32_t a = __atomic_load_n(&s->active, __ATOMIC_ACQUIRE);
  if (!a) return 0;
  uint32_t q1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
  if (q1 & 1) { __atomic_fetch_add(&s->skipped, 1, __ATOMIC_RELAXED); return 0; }
  uint32_t w[VG_NWORDS];
  for (int i = 0; i < VG_NWORDS; i++) w[i] = __atomic_load_n(&s->w[i], __ATOMIC_ACQUIRE);
  uint32_t q2 = VG_LOAD(&s->seq);
  if (q1 != q2 || w[VG_GEN] != a) { __atomic_fetch_add(&s->skipped, 1, __ATOMIC_RELAXED); return 0; }
  g->gen = w[VG_GEN]; g->port = (int32_t)w[VG_PORT];
  g->x0 = (int32_t)w[VG_X0]; g->y0 = (int32_t)w[VG_Y0]; g->x1 = (int32_t)w[VG_X1]; g->y1 = (int32_t)w[VG_Y1];
  g->start_low = w[VG_START_LOW]; g->pre_us = w[VG_PRE]; g->move_us = w[VG_MOVE]; g->total_us = w[VG_TOTAL];
  g->id = w[VG_ID]; g->start_wide = (uint64_t)w[VG_START_WLO] | ((uint64_t)w[VG_START_WHI] << 32);
  return 1;
}

/* Expire generation gen unless something else replaced it. 1 if this call cleared it. */
static inline int vg_expire(VwaGestureState *s, uint32_t gen, uint32_t *counter) {
  uint32_t expect = gen;
  if (__atomic_compare_exchange_n(&s->active, &expect, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
    return 1;
  }
  return 0;
}

/* Finger position el us after the start; 0 if the finger is not down then. */
static inline int vg_pos(const VwaGesture *g, uint32_t el, int *x, int *y) {
  if ((int32_t)el < 0 || el >= g->total_us) return 0;
  *x = g->x0; *y = g->y0;
  if (el < g->pre_us) return 1;                 /* resting on the start point (a real finger does) */
  el -= g->pre_us;
  *x = g->x1; *y = g->y1;
  if (el < g->move_us) {
    *x = g->x0 + (int)((int64_t)(g->x1 - g->x0) * el / g->move_us);
    *y = g->y0 + (int)((int64_t)(g->y1 - g->y0) * el / g->move_us);
  }
  return 1;
}

/* Sample reader (driver callback, user hooks): the finger to write into a sample of `port`, or 0.
 * The clock is read after the snapshot: a gesture published in between is then never seen as started
 * "in the future" (which would look expired). Expires the gesture once the clock is grace_us past its end. */
typedef uint32_t (*vg_clock32_fn)(void);
static inline int vg_sample(VwaGestureState *s, int port, vg_clock32_fn clock, uint32_t grace_us, VwaGesture *g,
                            int *x, int *y, uint32_t *now_out) {
  if (!vg_snapshot(s, g)) return 0;
  uint32_t now = clock();
  if (now_out) *now_out = now;
  uint32_t el = now - g->start_low;
  if (el >= g->total_us + grace_us) { vg_expire(s, g->gen, &s->cb_expired); return 0; }
  if (g->port != port) return 0;
  return vg_pos(g, el, x, y);
}

/* 64-bit sweeper. Must run under the writer's lock (so no gesture is published between the snapshot and
 * the clock read). 1 if it expired the live gesture. */
static inline int vg_sweep(VwaGestureState *s, uint64_t now_wide, uint32_t grace_us) {
  VwaGesture g;
  if (!vg_snapshot(s, &g)) return 0;
  if (now_wide < g.start_wide) return 0;
  if (now_wide - g.start_wide < (uint64_t)g.total_us + grace_us) return 0;
  return vg_expire(s, g.gen, &s->sweeps);
}

/* User-level history rewrite: position for a sample whose timestamp is `age` us older than the newest
 * one (the newest is taken as now_low). age > 2 s means a nonsense timestamp: use now. */
static inline int vg_history_pos(const VwaGesture *g, uint32_t now_low, uint32_t age, int *x, int *y,
                                 int *fallback) {
  if (age > 2000000) { *fallback = 1; return vg_pos(g, now_low - g->start_low, x, y); }
  *fallback = 0;
  return vg_pos(g, now_low - age - g->start_low, x, y);
}

#endif

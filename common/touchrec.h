/*
 * Touch recorder state, shared by the kernel module and the host tests (pure C, no SDK calls).
 *
 * Writers are the user-level SceTouch hooks: any number of threads on any core. They never wait. Control
 * calls (arm, stop, get) are serialised by the kernel's ctrl mutex. The entries themselves are plain memory:
 *
 *   - A writer announces itself in `busy` before it looks at `armed`, and control clears `armed` before it
 *     looks at `busy` (all four sequentially consistent). So once control has cleared `armed` and seen
 *     busy == 0, no writer of the old recording is left and none can start: only then is `n` reset.
 *   - A slot is claimed while the writer is counted in `busy`. After reading `n` and then seeing busy == 0,
 *     entries 0..n-1 are complete, and later writers only take slots at n and above.
 */
#ifndef VWA_TOUCHREC_H
#define VWA_TOUCHREC_H
#include <stdint.h>

typedef struct {
  uint32_t armed;
  uint32_t n;                  /* slots claimed; may pass the maximum by the number of concurrent writers */
  uint32_t busy;               /* writers between tr_enter and tr_leave */
} VwaTouchRecState;

/* Writer: 1 = recording and not full; the caller must then call tr_leave. 0 = nothing to do. */
static inline int tr_enter(VwaTouchRecState *s, uint32_t max) {
  if (!__atomic_load_n(&s->armed, __ATOMIC_RELAXED)) return 0;      /* the usual case costs one load */
  __atomic_fetch_add(&s->busy, 1, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&s->armed, __ATOMIC_SEQ_CST) && __atomic_load_n(&s->n, __ATOMIC_ACQUIRE) < max) return 1;
  __atomic_fetch_sub(&s->busy, 1, __ATOMIC_RELEASE);
  return 0;
}

/* Writer, between tr_enter and tr_leave: slot to fill, or -1 if another writer took the last one. */
static inline int tr_claim(VwaTouchRecState *s, uint32_t max) {
  uint32_t k = __atomic_fetch_add(&s->n, 1, __ATOMIC_ACQ_REL);
  return k < max ? (int)k : -1;
}

static inline void tr_leave(VwaTouchRecState *s) { __atomic_fetch_sub(&s->busy, 1, __ATOMIC_RELEASE); }

/* Control: stop recording. Writers already inside finish their entry; poll tr_quiet for that. */
static inline void tr_stop(VwaTouchRecState *s) { __atomic_store_n(&s->armed, 0, __ATOMIC_SEQ_CST); }

/* Control: 1 = no writer was inside at this moment. */
static inline int tr_quiet(const VwaTouchRecState *s) { return __atomic_load_n(&s->busy, __ATOMIC_SEQ_CST) == 0; }

/* Control: start an empty recording. Only after tr_stop and a tr_quiet that returned 1. */
static inline void tr_start(VwaTouchRecState *s) {
  __atomic_store_n(&s->n, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&s->armed, 1, __ATOMIC_SEQ_CST);                 /* publishes n = 0 */
}

static inline uint32_t tr_count(const VwaTouchRecState *s, uint32_t max) {
  uint32_t n = __atomic_load_n(&s->n, __ATOMIC_SEQ_CST);
  return n < max ? n : max;
}

#endif

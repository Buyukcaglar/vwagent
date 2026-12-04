#include "lease.h"

void lease_init(Lease *l) {
  vwa_mutex_init(&l->m, "vwa_lease");
  l->until = 0;
  l->extends = l->activity_extends = 0;
}

static uint32_t left_locked(const Lease *l, uint64_t now) {
  return l->until > now ? (uint32_t)((l->until - now + 999999) / 1000000) : 0;
}

uint32_t lease_hold(Lease *l, uint64_t now, int64_t seconds) {
  if (seconds < 0) seconds = 0;
  if (seconds > LEASE_MAX_S) seconds = LEASE_MAX_S;
  uint64_t want = now + (uint64_t)seconds * 1000000ULL;
  vwa_lock(&l->m);
  if (want > l->until) { l->until = want; l->extends++; }
  uint32_t left = left_locked(l, now);
  vwa_unlock(&l->m);
  return left;
}

void lease_activity(Lease *l, uint64_t now) {
  uint64_t want = now + (uint64_t)LEASE_ACTIVITY_S * 1000000ULL;
  vwa_lock(&l->m);
  if (l->until > now && l->until < want) { l->until = want; l->activity_extends++; }
  vwa_unlock(&l->m);
}

int lease_active(Lease *l, uint64_t now) {
  vwa_lock(&l->m);
  int a = l->until > now;
  vwa_unlock(&l->m);
  return a;
}

uint32_t lease_left_s(Lease *l, uint64_t now) {
  vwa_lock(&l->m);
  uint32_t left = left_locked(l, now);
  vwa_unlock(&l->m);
  return left;
}

int keepawake_set(Keepawake *k, Lease *l, uint64_t now, int mode, int force) {
  if (mode == 2) { lease_hold(l, now, LEASE_LEGACY_S); return 0; }
  if (mode == 1) { __atomic_store_n(&k->mode, 1, __ATOMIC_RELAXED); return 0; }
  if (mode == 0) {
    if (!force) return -1;
    __atomic_store_n(&k->mode, 0, __ATOMIC_RELAXED);
    return 0;
  }
  return -2;
}

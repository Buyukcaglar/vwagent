/* AG04: screen-on lease only extends; concurrent short/long holds and activity never shorten it. */
#include "t.h"
#include <pthread.h>
#include "../../plugin/lease.h"

static Lease L;
static uint64_t base = 5000000000ULL;   /* above 2^32: the deadline does not fit 32 bits */
typedef struct { int id; uint64_t max_until; } Arg;
static void *worker(void *p) {
  Arg *a = p;
  uint64_t local_max = 0;
  for (int i = 0; i < 20000; i++) {
    uint64_t now = base + (uint64_t)(i % 100);
    int64_t secs = (a->id & 1) ? 1 : 3000;        /* short and long leases interleave */
    if (i % 7 == 0) lease_activity(&L, now);
    else {
      lease_hold(&L, now, secs);
      uint64_t want = now + (uint64_t)secs * 1000000ULL;
      if (want > local_max) local_max = want;
    }
    (void)lease_left_s(&L, now);
  }
  a->max_until = local_max;
  return NULL;
}
static volatile int stop;
static uint64_t regressions;
static void *watcher(void *p) {
  (void)p;
  uint64_t prev = 0;
  while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
    vwa_lock(&L.m);
    uint64_t u = L.until;
    vwa_unlock(&L.m);
    if (u < prev) regressions++;
    prev = u;
  }
  return NULL;
}

int main(void) {
  lease_init(&L);
  uint64_t t = base;
  CHECK_EQ(lease_left_s(&L, t), 0);
  CHECK_EQ(lease_active(&L, t), 0);
  CHECK_EQ(lease_hold(&L, t, 90), 90);
  CHECK_EQ(lease_hold(&L, t, 10), 90);                       /* a shorter lease does not shorten it */
  CHECK_EQ(lease_hold(&L, t + 5000000, 600), 600);
  CHECK_EQ(lease_left_s(&L, t + 5000000), 600);
  CHECK_EQ(lease_hold(&L, t, 99999), LEASE_MAX_S);          /* clamped */
  CHECK_EQ(lease_hold(&L, t, -5), LEASE_MAX_S);              /* negative: nothing */
  lease_init(&L);
  lease_activity(&L, t);                                     /* no lease: activity does not create one */
  CHECK_EQ(lease_active(&L, t), 0);
  lease_hold(&L, t, 30);
  lease_activity(&L, t + 1000000);                           /* a running lease: at least 120 s from now */
  CHECK_EQ(lease_left_s(&L, t + 1000000), LEASE_ACTIVITY_S);
  lease_hold(&L, t, 1000);
  lease_activity(&L, t);
  CHECK_EQ(lease_left_s(&L, t), 1000);                       /* activity never shortens */
  CHECK_EQ(lease_left_s(&L, t + 1000000000ULL), 0);
  CHECK_EQ(lease_left_s(&L, t + 999500000ULL), 1);           /* rounds up */
  /* keepawake */
  Keepawake k = {1};
  lease_init(&L);
  CHECK_EQ(keepawake_set(&k, &L, t, 0, 0), -1); CHECK_EQ(k.mode, 1);
  CHECK_EQ(keepawake_set(&k, &L, t, 0, 1), 0); CHECK_EQ(k.mode, 0);
  CHECK_EQ(keepawake_set(&k, &L, t, 1, 0), 0); CHECK_EQ(k.mode, 1);
  CHECK_EQ(keepawake_set(&k, &L, t, 2, 0), 0); CHECK_EQ(k.mode, 1); CHECK_EQ(lease_left_s(&L, t), LEASE_LEGACY_S);
  CHECK_EQ(keepawake_set(&k, &L, t, 3, 1), -2);
  /* races */
  lease_init(&L);
  pthread_t th[4], w;
  Arg args[4];
  pthread_create(&w, NULL, watcher, NULL);
  for (int i = 0; i < 4; i++) { args[i].id = i; pthread_create(&th[i], NULL, worker, &args[i]); }
  uint64_t want = 0;
  for (int i = 0; i < 4; i++) { pthread_join(th[i], NULL); if (args[i].max_until > want) want = args[i].max_until; }
  __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
  pthread_join(w, NULL);
  CHECK_EQ(L.until, want);             /* the longest lease asked for wins */
  CHECK_EQ(regressions, 0);            /* and the deadline never moved backwards */
  DONE();
}

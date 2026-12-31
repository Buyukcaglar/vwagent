/* Issue #1: touch recorder state. Single-threaded rules, then writers against re-arming and reading (TSAN too):
 * no entry of an earlier recording appears in a later one, no copied entry is half written, and a new
 * recording never starts out looking full. */
#include "t.h"
#include <pthread.h>
#include <sched.h>
#include "../../common/touchrec.h"

#define MAX 8
#define WORDS 32
#define WRITERS 3
#define ROUNDS 20000

static VwaTouchRecState st;
static uint32_t rec[MAX][WORDS];        /* plain memory, as in the kernel module */
static uint32_t session;                /* plain: written only while the recorder is stopped and quiet */
static uint32_t stop;

static void *writer(void *arg) {
  (void)arg;
  while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
    if (!tr_enter(&st, MAX)) { sched_yield(); continue; }
    int k = tr_claim(&st, MAX);
    if (k >= 0) for (int i = 0; i < WORDS; i++) rec[k][i] = session;
    tr_leave(&st);
  }
  return NULL;
}

static void quiet(void) { while (!tr_quiet(&st)) sched_yield(); }

int main(void) {
  /* disarmed: nothing happens */
  CHECK_EQ(tr_enter(&st, 2), 0); CHECK(tr_quiet(&st)); CHECK_EQ(tr_count(&st, 2), 0);
  /* armed: slots in order, then full */
  tr_start(&st);
  CHECK_EQ(tr_enter(&st, 2), 1); CHECK(!tr_quiet(&st)); CHECK_EQ(tr_claim(&st, 2), 0); tr_leave(&st);
  CHECK(tr_quiet(&st));
  /* two writers inside for the last slot: one gets it, the count stays at the maximum */
  CHECK_EQ(tr_enter(&st, 2), 1); CHECK_EQ(tr_enter(&st, 2), 1);
  CHECK_EQ(tr_claim(&st, 2), 1); CHECK_EQ(tr_claim(&st, 2), -1);
  CHECK_EQ(tr_count(&st, 2), 2);
  /* stopping does not hide a writer that is still inside */
  tr_stop(&st);
  CHECK(!tr_quiet(&st)); tr_leave(&st); CHECK(!tr_quiet(&st)); tr_leave(&st); CHECK(tr_quiet(&st));
  CHECK_EQ(tr_enter(&st, 2), 0); CHECK(tr_quiet(&st));
  /* a new recording is empty */
  tr_start(&st);
  CHECK_EQ(tr_count(&st, 2), 0); CHECK_EQ(tr_enter(&st, 2), 1); CHECK_EQ(tr_claim(&st, 2), 0); tr_leave(&st);
  tr_stop(&st);

  pthread_t t[WRITERS];
  for (int i = 0; i < WRITERS; i++) pthread_create(&t[i], NULL, writer, NULL);
  long bad = 0, seen = 0, empty = 0;
  for (uint32_t r = 1; r <= ROUNDS; r++) {
    tr_stop(&st); quiet();
    session = r;
    tr_start(&st);
    if (r % 2) for (int i = 0; i < 1000 && !tr_count(&st, MAX); i++) sched_yield();
    uint32_t n = tr_count(&st, MAX);    /* read while armed, like "touchrec get" during a recording */
    quiet();
    for (uint32_t k = 0; k < n; k++)
      for (int i = 0; i < WORDS; i++) if (rec[k][i] != r) { bad++; break; }
    seen += n;
    empty += !n;
  }
  __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
  for (int i = 0; i < WRITERS; i++) pthread_join(t[i], NULL);
  CHECK_EQ(bad, 0);
  CHECK(seen > ROUNDS / 10);            /* the threads really overlapped */
  CHECK(tr_quiet(&st));
  printf("entries checked: %ld, empty rounds: %ld\n", seen, empty);
  DONE();
}

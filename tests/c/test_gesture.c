/* AG01: gesture expiry in the callback path, 32-bit clock wrap, replacement during a callback, seqlock,
 * sweeper, front/back panels, history positions; plus a threaded stress (run under TSAN too). */
#include "t.h"
#include <pthread.h>
#include <stdlib.h>
#include "../../common/gesture.h"

static VwaGestureState st;
static uint32_t fake_now;
static uint32_t clk(void) { return fake_now; }

static uint32_t publish(uint32_t start, uint32_t total_us, int port, int x0, int y0, int x1, int y1, uint32_t pre, uint32_t move) {
  VwaGesture g;
  memset(&g, 0, sizeof(g));
  g.port = port; g.x0 = x0; g.y0 = y0; g.x1 = x1; g.y1 = y1; g.pre_us = pre; g.move_us = move; g.total_us = total_us;
  g.start_low = start; g.start_wide = 0x100000000ULL * 7 + start; g.id = 1;
  return vg_publish(&st, &g);
}
static int sample(int port, uint32_t now, int *x, int *y) {
  VwaGesture g;
  fake_now = now;
  return vg_sample(&st, port, clk, 0, &g, x, y, NULL);
}

/* clock hook that publishes a replacement while the callback is between its snapshot and its clock read */
static uint32_t replace_at, replaced_gen;
static uint32_t clk_replacing(void) {
  if (!replaced_gen) replaced_gen = publish(replace_at, 300000, 0, 9, 9, 9, 9, 0, 0);
  return replace_at;
}

/* ---- threaded stress ---- */
static volatile int stop;
static uint32_t stress_clock;
static uint32_t sclk(void) { return __atomic_load_n(&stress_clock, __ATOMIC_RELAXED); }
static long torn, seen;
static void *reader(void *arg) {
  (void)arg;
  long t = 0, s = 0;
  while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
    VwaGesture g;
    int x, y;
    if (vg_snapshot(&st, &g)) {
      s++;
      if (g.x0 != g.y0 || g.x1 != g.y1 || g.x0 != g.x1 || (uint32_t)g.x0 != g.id) t++;
    }
    vg_sample(&st, 0, sclk, 0, &g, &x, &y, NULL);   /* expires whatever it finds over */
  }
  __atomic_fetch_add(&torn, t, __ATOMIC_RELAXED);
  __atomic_fetch_add(&seen, s, __ATOMIC_RELAXED);
  return NULL;
}

int main(void) {
  int x, y;
  /* audit scenario: start 1 s, total 100001 us, samples at +50 ms, +200 ms, +1 s, +2^32 + 50 ms */
  memset(&st, 0, sizeof(st));
  uint32_t g1 = publish(1000000, 100001, 0, 1, 2, 1, 2, 0, 0);
  CHECK(g1 != 0);
  CHECK_EQ(sample(0, 1000000 + 50000, &x, &y), 1); CHECK_EQ(x, 1); CHECK_EQ(y, 2);
  CHECK_EQ(sample(0, 1000000 + 200000, &x, &y), 0); CHECK_EQ(vg_active(&st), 0);   /* expired in the callback */
  CHECK_EQ(st.cb_expired, 1);
  CHECK_EQ(sample(0, 1000000 + 1000000, &x, &y), 0);
  CHECK_EQ(sample(0, (uint32_t)(1000000 + 4294967296ULL + 50000), &x, &y), 0);       /* no replay after the wrap */

  /* a gesture that crosses the 32-bit wrap while it runs */
  memset(&st, 0, sizeof(st));
  uint32_t start = 0xFFFFFFFFu - 30000;    /* 30 ms before the wrap */
  publish(start, 100001, 0, 0, 0, 100, 0, 0, 100000);
  CHECK_EQ(sample(0, start + 10000, &x, &y), 1); CHECK_EQ(x, 10);
  CHECK_EQ(sample(0, start + 60000, &x, &y), 1); CHECK_EQ(x, 60);      /* after the wrap: now < start numerically */
  CHECK_EQ(sample(0, start + 100002, &x, &y), 0); CHECK_EQ(vg_active(&st), 0);

  /* no sample at all until the clock wraps: only the 64-bit sweeper can stop the replay */
  memset(&st, 0, sizeof(st));
  publish(5000, 100001, 0, 3, 3, 3, 3, 0, 0);
  CHECK_EQ(vg_sweep(&st, 0x100000000ULL * 7 + 5000 + 50000, 0), 0);    /* still running */
  CHECK_EQ(vg_sweep(&st, 0x100000000ULL * 7 + 5000 + 2000000, 0), 1);  /* 2 s later: expired */
  CHECK_EQ(st.sweeps, 1);
  CHECK_EQ(sample(0, (uint32_t)(5000 + 4294967296ULL + 50000), &x, &y), 0);
  /* (without the sweep the 32-bit reader would replay it: the documented reason for vwaKTouchSweep) */
  memset(&st, 0, sizeof(st));
  publish(5000, 100001, 0, 3, 3, 3, 3, 0, 0);
  CHECK_EQ(sample(0, (uint32_t)(5000 + 4294967296ULL + 50000), &x, &y), 1);
  /* sweeper never expires a gesture that started after its clock reading */
  memset(&st, 0, sizeof(st));
  publish(5000, 100001, 0, 3, 3, 3, 3, 0, 0);
  CHECK_EQ(vg_sweep(&st, 0x100000000ULL * 7 + 4000, 0), 0); CHECK(vg_active(&st) != 0);

  /* replacement during the callback: the old snapshot is over, but its expiry must not cancel the new one */
  memset(&st, 0, sizeof(st));
  uint32_t old = publish(0, 100001, 0, 1, 1, 1, 1, 0, 0);
  replace_at = 500000; replaced_gen = 0;
  VwaGesture g;
  CHECK_EQ(vg_sample(&st, 0, clk_replacing, 0, &g, &x, &y, NULL), 0);
  CHECK_EQ(g.gen, old);
  CHECK(replaced_gen != 0 && replaced_gen != old);
  CHECK_EQ(vg_active(&st), replaced_gen);                         /* the replacement survived */
  CHECK_EQ(st.cb_expired, 0);
  CHECK_EQ(sample(0, 500000 + 1000, &x, &y), 1); CHECK_EQ(x, 9);

  /* expire is generation-checked */
  uint32_t cnt = 0;
  CHECK_EQ(vg_expire(&st, old, &cnt), 0); CHECK_EQ(cnt, 0);
  CHECK_EQ(vg_expire(&st, replaced_gen, &cnt), 1); CHECK_EQ(cnt, 1);

  /* writer busy (odd seq): the reader skips the sample instead of waiting */
  memset(&st, 0, sizeof(st));
  publish(0, 100001, 0, 1, 1, 1, 1, 0, 0);
  st.seq++;
  CHECK_EQ(sample(0, 1000, &x, &y), 0); CHECK_EQ(st.skipped, 1); CHECK(vg_active(&st) != 0);
  st.seq++;
  CHECK_EQ(sample(0, 1000, &x, &y), 1);

  /* front / back: a back-panel gesture is invisible to front samples, but either panel's callback expires it */
  memset(&st, 0, sizeof(st));
  publish(0, 100001, 1, 7, 8, 7, 8, 0, 0);
  CHECK_EQ(sample(0, 1000, &x, &y), 0);
  CHECK_EQ(sample(1, 1000, &x, &y), 1); CHECK_EQ(x, 7); CHECK_EQ(y, 8);
  CHECK_EQ(sample(0, 200000, &x, &y), 0); CHECK_EQ(vg_active(&st), 0);

  /* cancel (lift now) */
  publish(0, 100001, 0, 1, 1, 1, 1, 0, 0);
  vg_cancel(&st);
  CHECK_EQ(sample(0, 1000, &x, &y), 0);

  /* swipe positions: pre 150 ms on the start, move 300 ms, hold 50 ms */
  memset(&st, 0, sizeof(st));
  publish(0, 500001, 0, 100, 200, 400, 800, 150000, 300000);
  CHECK_EQ(sample(0, 100000, &x, &y), 1); CHECK_EQ(x, 100); CHECK_EQ(y, 200);
  CHECK_EQ(sample(0, 300000, &x, &y), 1); CHECK_EQ(x, 250); CHECK_EQ(y, 500);
  CHECK_EQ(sample(0, 470000, &x, &y), 1); CHECK_EQ(x, 400); CHECK_EQ(y, 800);
  CHECK_EQ(sample(0, 500001, &x, &y), 0);

  /* user-level history: samples placed by age; a nonsense age falls back to now */
  VwaGesture h;
  memset(&h, 0, sizeof(h));
  h.x0 = 0; h.x1 = 100; h.move_us = 100000; h.total_us = 200001; h.start_low = 1000;
  int fb;
  CHECK_EQ(vg_history_pos(&h, 1000 + 80000, 30000, &x, &y, &fb), 1); CHECK_EQ(x, 50); CHECK_EQ(fb, 0);
  CHECK_EQ(vg_history_pos(&h, 1000 + 80000, 90000, &x, &y, &fb), 0);   /* before the gesture started */
  CHECK_EQ(vg_history_pos(&h, 1000 + 80000, 3000000, &x, &y, &fb), 1); CHECK_EQ(fb, 1); CHECK_EQ(x, 80);

  /* threaded stress: one writer (publishing / cancelling), three readers expiring concurrently */
  memset(&st, 0, sizeof(st));
  pthread_t th[3];
  for (int i = 0; i < 3; i++) pthread_create(&th[i], NULL, reader, NULL);
  uint32_t last = 0;
  for (uint32_t k = 1; k <= 200000; k++) {
    VwaGesture w;
    memset(&w, 0, sizeof(w));
    uint32_t now = __atomic_add_fetch(&stress_clock, 37, __ATOMIC_RELAXED);
    w.x0 = w.y0 = w.x1 = w.y1 = (int)k;
    w.id = k;
    w.start_low = now;
    w.total_us = (k % 3) ? 50 : 5000000;   /* most gestures end almost at once, some run long */
    last = vg_publish(&st, &w);
    if (k % 1000 == 0) vg_cancel(&st);
  }
  /* a final long gesture published after the readers saw many expiries must stay active */
  VwaGesture fin;
  memset(&fin, 0, sizeof(fin));
  fin.x0 = fin.y0 = fin.x1 = fin.y1 = 424242; fin.id = 424242;
  fin.start_low = sclk(); fin.total_us = 0x7FFFFFFF;
  last = vg_publish(&st, &fin);
  for (int i = 0; i < 1000; i++) __atomic_add_fetch(&stress_clock, 1, __ATOMIC_RELAXED);
  __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
  for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
  CHECK_EQ(torn, 0);
  CHECK(seen > 0);
  CHECK_EQ(vg_active(&st), last);
  printf("stress: %ld snapshots, %u expired by readers, %u skipped\n", seen, st.cb_expired, st.skipped);
  DONE();
}

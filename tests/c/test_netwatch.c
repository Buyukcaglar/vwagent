/* A6 (audit 2026-12-14): display-off after a wake waits SCREEN_OFF_AFTER_US of CONNECTED time. */
#include "t.h"
#include "../../plugin/netwatch.h"

#define S(x) ((uint64_t)(x) * 1000000ull)
enum { UP = 3, DOWN = 0 };

int main(void) {
  NetWatch w; int prev, a;
  nw_init(&w);
  a = nw_step(&w, UP, UP, 1, S(1), &prev);                     CHECK(a == NW_CHANGED && prev == -1000);
  a = nw_step(&w, DOWN, UP, 1, S(10), &prev);                  CHECK(a == (NW_CHANGED | NW_DROP));
  a = nw_step(&w, DOWN, UP, 1, S(13), &prev);                  CHECK(a == 0);           /* < 4 s down */
  a = nw_step(&w, DOWN, UP, 1, S(14), &prev);                  CHECK(a == NW_WAKE);
  a = nw_step(&w, DOWN, UP, 1, S(30), &prev);                  CHECK(a == 0);           /* rate limit */
  /* long outage: 10 minutes down, then Wi-Fi returns */
  a = nw_step(&w, UP, UP, 1, S(610), &prev);                   CHECK(a == NW_CHANGED);  /* NOT display off yet */
  a = nw_step(&w, UP, UP, 1, S(639), &prev);                   CHECK(a == 0);           /* 29 s connected */
  a = nw_step(&w, UP, UP, 1, S(640), &prev);                   CHECK(a == NW_DISPLAY_OFF);
  a = nw_step(&w, UP, UP, 1, S(700), &prev);                   CHECK(a == 0);           /* once */
  /* repeated drops: each reconnection restarts the 30 s */
  nw_step(&w, DOWN, UP, 1, S(800), &prev);
  a = nw_step(&w, DOWN, UP, 1, S(805), &prev);                 CHECK(a == NW_WAKE);
  nw_step(&w, UP, UP, 1, S(806), &prev);
  nw_step(&w, DOWN, UP, 1, S(820), &prev);
  a = nw_step(&w, UP, UP, 1, S(840), &prev);                   CHECK(a == NW_CHANGED);
  a = nw_step(&w, UP, UP, 1, S(869), &prev);                   CHECK(a == 0);
  a = nw_step(&w, UP, UP, 1, S(870), &prev);                   CHECK(a == NW_DISPLAY_OFF);
  /* keep-awake off: never wakes */
  nw_init(&w);
  nw_step(&w, DOWN, UP, 0, S(1), &prev);
  a = nw_step(&w, DOWN, UP, 0, S(100), &prev);                 CHECK(a == 0);
  DONE();
}

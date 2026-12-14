/* Wi-Fi watch decisions (pure; host-tested by tests/c/test_netwatch.c). Audit 2026-12-14 A6: the
 * display-off delay after a wake counts from the moment Wi-Fi came BACK, not from when it went down, so a
 * long outage cannot turn the display off the instant the connection returns. */
#ifndef VWA_NETWATCH_H
#define VWA_NETWATCH_H
#include <stdint.h>

#define NET_WAKE_AFTER_US (4ull * 1000 * 1000)
#define NET_WAKE_EVERY_US (30ull * 1000 * 1000)
#define SCREEN_OFF_AFTER_US (30ull * 1000 * 1000)

typedef struct {
  int last;              /* last state seen; -1000 = none yet */
  uint64_t since;        /* when `last` began */
  uint64_t last_wake;    /* last display-on request, 0 = none */
  uint64_t woke_at;      /* pending display-off after a wake, 0 = none */
} NetWatch;

enum { NW_CHANGED = 1, NW_DROP = 2, NW_WAKE = 4, NW_DISPLAY_OFF = 8 };

static inline void nw_init(NetWatch *w) { w->last = -1000; w->since = w->last_wake = w->woke_at = 0; }

/* One tick. `connected` is the NetCtl connected state value; keep_awake < 1 disables waking.
 * *prev_out receives the state before this tick (for logging). Returns NW_* flags. */
static inline int nw_step(NetWatch *w, int st, int connected, int keep_awake, uint64_t now, int *prev_out) {
  int act = 0;
  *prev_out = w->last;
  if (st != w->last) {                      /* update first: `since` is now the start of THIS state */
    act |= NW_CHANGED;
    if (w->last == connected) act |= NW_DROP;
    w->last = st;
    w->since = now;
  }
  if (st == connected) {
    if (w->woke_at && now - w->since >= SCREEN_OFF_AFTER_US) {
      w->woke_at = 0;
      act |= NW_DISPLAY_OFF;
    }
    return act;
  }
  if (keep_awake < 1) return act;
  if (now - w->since < NET_WAKE_AFTER_US || (w->last_wake && now - w->last_wake < NET_WAKE_EVERY_US)) return act;
  w->last_wake = w->woke_at = now;
  return act | NW_WAKE;
}
#endif

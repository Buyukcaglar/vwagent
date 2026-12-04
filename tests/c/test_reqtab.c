/* WP4: request ids, bounded deduplication, status lookup, eviction, restart semantics */
#include "t.h"
#include <pthread.h>
#include "../../plugin/reqtab.h"
#include "../../plugin/proto.h"

static ReqTab T;
static uint64_t H(const char *s) { return fnv1a64(s, strlen(s)); }

int main(void) {
  char n[RT_NONCE], r[RT_REPLY];
  uint32_t seq;
  CHECK_EQ(rt_parse_id("abc.1", n, &seq), 0); CHECK_STR(n, "abc"); CHECK_EQ(seq, 1);
  CHECK_EQ(rt_parse_id("a-b_C9.2147483647", n, &seq), 0);
  CHECK_EQ(rt_parse_id("abc.0", n, &seq), -1);
  CHECK_EQ(rt_parse_id("abc.2147483648", n, &seq), -1);
  CHECK_EQ(rt_parse_id("abc.", n, &seq), -1);
  CHECK_EQ(rt_parse_id(".1", n, &seq), -1);
  CHECK_EQ(rt_parse_id("a b.1", n, &seq), -1);
  CHECK_EQ(rt_parse_id("abc.1x", n, &seq), -1);
  CHECK_EQ(rt_parse_id("abcdefghijklmnopqrstuvwx.1", n, &seq), -1);   /* 24 chars: too long */
  CHECK_EQ(rt_parse_id("abc.99999999999", n, &seq), -1);

  rt_init(&T);
  /* new request runs; a retry gets the stored reply without running it again */
  CHECK_EQ(rt_begin(&T, "c1", 1, H("press cross 120"), 1, r, sizeof(r)), RT_EXECUTE);
  CHECK_EQ(rt_status(&T, "c1", 1, 1, r, sizeof(r)), RT_S_RUNNING);
  CHECK_EQ(rt_begin(&T, "c1", 1, H("press cross 120"), 1, r, sizeof(r)), RT_IN_PROGRESS);
  rt_finish(&T, "c1", 1, "OK 0x4000 120ms hooks=0x3ff");
  CHECK_EQ(rt_begin(&T, "c1", 1, H("press cross 120"), 1, r, sizeof(r)), RT_REPLAY); CHECK_STR(r, "OK 0x4000 120ms hooks=0x3ff");
  CHECK_EQ(rt_status(&T, "c1", 1, 1, r, sizeof(r)), RT_S_DONE);
  /* same id, different payload */
  CHECK_EQ(rt_begin(&T, "c1", 1, H("reboot"), 1, r, sizeof(r)), RT_REUSE);
  /* a failure reply is stored and replayed the same way */
  CHECK_EQ(rt_begin(&T, "c1", 2, H("launch X"), 1, r, sizeof(r)), RT_EXECUTE);
  rt_finish(&T, "c1", 2, "ERR usage: launch TITLEID [keep]");
  CHECK_EQ(rt_begin(&T, "c1", 2, H("launch X"), 1, r, sizeof(r)), RT_REPLAY); CHECK_STR(r, "ERR usage: launch TITLEID [keep]");
  /* status of a never-sent seq, gaps allowed */
  CHECK_EQ(rt_status(&T, "c1", 5, 1, r, sizeof(r)), RT_S_NEVER);
  CHECK_EQ(rt_begin(&T, "c1", 5, H("x"), 1, r, sizeof(r)), RT_EXECUTE); rt_finish(&T, "c1", 5, "OK");
  CHECK_EQ(rt_status(&T, "c1", 3, 1, r, sizeof(r)), RT_S_EVICTED);      /* below the high-water mark, not stored */
  CHECK_EQ(rt_begin(&T, "c1", 3, H("x"), 1, r, sizeof(r)), RT_EVICTED);
  /* unknown client: seq 1 starts it, anything else is an unknown outcome (agent restart) */
  CHECK_EQ(rt_begin(&T, "c2", 7, H("x"), 1, r, sizeof(r)), RT_UNKNOWN_CLIENT);
  CHECK_EQ(rt_status(&T, "c2", 7, 1, r, sizeof(r)), RT_S_UNKNOWN_CLIENT);
  /* an agent restart forgets everything */
  rt_init(&T);
  CHECK_EQ(rt_begin(&T, "c1", 6, H("x"), 1, r, sizeof(r)), RT_UNKNOWN_CLIENT);
  CHECK_EQ(rt_begin(&T, "c1", 1, H("x"), 1, r, sizeof(r)), RT_EXECUTE);
  rt_finish(&T, "c1", 1, "OK");
  /* eviction: RT_ENTRIES newer requests push the oldest out; a retry of it is refused, not rerun */
  for (uint32_t s = 2; s < 2 + RT_ENTRIES; s++) { CHECK_EQ(rt_begin(&T, "c1", s, H("x"), 1, r, sizeof(r)), RT_EXECUTE); rt_finish(&T, "c1", s, "OK"); }
  CHECK_EQ(rt_begin(&T, "c1", 1, H("x"), 1, r, sizeof(r)), RT_EVICTED);
  CHECK_EQ(T.entries_dropped, 1);
  /* all entries running: refused, nothing run */
  rt_init(&T);
  for (uint32_t s = 1; s <= RT_ENTRIES; s++) CHECK_EQ(rt_begin(&T, "c1", s, H("x"), 1, r, sizeof(r)), RT_EXECUTE);
  CHECK_EQ(rt_begin(&T, "c1", RT_ENTRIES + 1, H("x"), 1, r, sizeof(r)), RT_FULL);
  /* client table eviction */
  rt_init(&T);
  char nn[16];
  for (int c = 0; c < RT_CLIENTS + 1; c++) { snprintf(nn, sizeof(nn), "k%d", c); CHECK_EQ(rt_begin(&T, nn, 1, H("x"), 1, r, sizeof(r)), RT_EXECUTE); rt_finish(&T, nn, 1, "OK"); }
  CHECK_EQ(T.clients_dropped, 1);
  CHECK_EQ(rt_begin(&T, "k0", 1, H("x"), 1, r, sizeof(r)), RT_REPLAY);    /* its entry is still there */
  CHECK_EQ(rt_begin(&T, "k0", 2, H("x"), 1, r, sizeof(r)), RT_UNKNOWN_CLIENT);
  /* a reply too long to keep: the replay says so instead of truncating silently */
  rt_init(&T);
  char longr[400];
  memset(longr, 'a', sizeof(longr) - 1); longr[sizeof(longr) - 1] = 0;
  CHECK_EQ(rt_begin(&T, "z", 1, H("x"), 1, r, sizeof(r)), RT_EXECUTE);
  rt_finish(&T, "z", 1, longr);
  CHECK_EQ(rt_begin(&T, "z", 1, H("x"), 1, r, sizeof(r)), RT_REPLAY);
  CHECK(!strncmp(r, "ERR E_REPLY_NOT_KEPT", 20));
  /* a recorded request belongs to its principal: another one gets neither a replay nor the reply */
  rt_init(&T);
  CHECK_EQ(rt_begin(&T, "o", 1, H("own acquire ci"), 7, r, sizeof(r)), RT_EXECUTE);
  CHECK_EQ(rt_begin(&T, "o", 1, H("own acquire ci"), 8, r, sizeof(r)), RT_OTHER);   /* also while running */
  rt_finish(&T, "o", 1, "OK {\"token\":\"secret\"}");
  r[0] = 0;
  CHECK_EQ(rt_begin(&T, "o", 1, H("own acquire ci"), 8, r, sizeof(r)), RT_OTHER); CHECK_STR(r, "");
  CHECK_EQ(rt_status(&T, "o", 1, 8, r, sizeof(r)), RT_S_OTHER); CHECK_STR(r, "");
  CHECK_STR(rt_status_str(RT_S_OTHER), "other-principal");
  CHECK_EQ(T.other, 2);
  CHECK_EQ(rt_begin(&T, "o", 1, H("own acquire ci"), 7, r, sizeof(r)), RT_REPLAY); CHECK_STR(r, "OK {\"token\":\"secret\"}");
  CHECK_EQ(rt_status(&T, "o", 1, 7, r, sizeof(r)), RT_S_DONE);
  DONE();
}

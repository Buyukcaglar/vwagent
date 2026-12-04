/* WP4: exclusive control ownership: acquire, conflict, renew, expiry, release, break, check */
#include "t.h"
#include "../../plugin/owner.h"

static const char *TOK1 = "0123456789abcdef0123456789abcdef", *TOK2 = "fedcba9876543210fedcba9876543210";
int main(void) {
  Owner o;
  own_init(&o);
  char info[200];
  JBuf j;
  uint64_t t = 10000000000ULL;
  jb_init(&j, info, sizeof(info));
  CHECK_EQ(own_check(&o, t, NULL, &j), 1);                          /* nobody holds it: allowed */
  CHECK_EQ(own_acquire(&o, t, "nfs3-bench", 60, TOK1, &j), OWN_OK);
  jb_init(&j, info, sizeof(info));
  CHECK_EQ(own_acquire(&o, t + 1, "other", 60, TOK2, &j), OWN_E_HELD);
  CHECK(strstr(info, "\"holder\":\"nfs3-bench\"") != NULL);
  jb_init(&j, info, sizeof(info));
  CHECK_EQ(own_check(&o, t, NULL, &j), 0);
  CHECK_EQ(own_check(&o, t, "", &j), 0);
  CHECK_EQ(own_check(&o, t, TOK2, &j), 0);
  CHECK_EQ(own_check(&o, t, TOK1, &j), 1);
  CHECK_EQ(own_renew(&o, t, TOK2, 60), OWN_E_NOT_OWNER);
  CHECK_EQ(own_renew(&o, t + 50000000ULL, TOK1, 60), OWN_OK);         /* 50 s later: now until t+110 s */
  CHECK_EQ(own_check(&o, t + 100000000ULL, NULL, &j), 0);
  /* expiry: free again, lazily */
  CHECK_EQ(own_check(&o, t + 111000000ULL, NULL, &j), 1);
  CHECK_EQ(o.expired, 1);
  CHECK_EQ(own_renew(&o, t + 111000000ULL, TOK1, 60), OWN_E_NOT_OWNER);   /* too late to renew */
  /* release */
  CHECK_EQ(own_acquire(&o, t, "a", 0, TOK1, &j), OWN_OK);
  CHECK_EQ(own_release(&o, t, TOK2), OWN_E_NOT_OWNER);
  CHECK_EQ(own_release(&o, t, TOK1), OWN_OK);
  CHECK_EQ(own_check(&o, t, NULL, &j), 1);
  /* operator break */
  char prev[40];
  CHECK_EQ(own_acquire(&o, t, "stuck-runner", 600, TOK1, &j), OWN_OK);
  CHECK_EQ(own_break(&o, t, prev, sizeof(prev)), 1); CHECK_STR(prev, "stuck-runner");
  CHECK_EQ(own_break(&o, t, prev, sizeof(prev)), 0);
  /* ttl clamps */
  CHECK_EQ(own_acquire(&o, t, "a", 1, TOK1, &j), OWN_OK);
  CHECK_EQ(own_check(&o, t + 4900000ULL, NULL, &j), 0);
  CHECK_EQ(own_check(&o, t + 5000000ULL, NULL, &j), 1);
  CHECK_EQ(own_acquire(&o, t, "a", 99999, TOK1, &j), OWN_OK);
  CHECK_EQ(own_check(&o, t + 599000000ULL, NULL, &j), 0);
  CHECK_EQ(own_check(&o, t + 600000000ULL, NULL, &j), 1);
  /* bad arguments */
  CHECK_EQ(own_acquire(&o, t, "", 60, TOK1, &j), OWN_E_ARGS);
  CHECK_EQ(own_acquire(&o, t, "a", 60, "short", &j), OWN_E_ARGS);
  CHECK_EQ(own_acquire(&o, t, "0123456789012345678901234567890123", 60, TOK1, &j), OWN_E_ARGS);
  /* status JSON */
  own_acquire(&o, t, "x\"y", 60, TOK1, &j);
  jb_init(&j, info, sizeof(info));
  own_status(&o, t, &j);
  CHECK(!j.overflow); CHECK(strstr(info, "\"holder\":\"x\\\"y\"") != NULL);
  DONE();
}

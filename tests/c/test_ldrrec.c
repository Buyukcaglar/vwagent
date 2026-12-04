/* WP5: A/B loader record: format/parse, CRC, torn writes, boot decisions; writes vectors for the Python port */
#include "t.h"
#include <stdlib.h>
#include "../../common/ldrrec.h"

static LdrRec mk(uint32_t seq, char act, char pen, uint32_t tries, char failed) {
  LdrRec r;
  memset(&r, 0, sizeof(r));
  r.seq = seq; r.active = act; r.pending = pen; r.tries = tries; r.failed = failed;
  r.slot[0] = (LdrSums){1000, 0xdeadbeef, 2000, 0x12345678, 1};
  r.slot[1] = (LdrSums){1001, 0x0badf00d, 2001, 0x00000001, 1};
  return r;
}

int main(int argc, char **argv) {
  char buf[LDR_REC_MAX];
  LdrRec r = mk(7, 'a', 'b', 0, '-'), p;
  int n = ldr_format(&r, buf, sizeof(buf));
  CHECK(n > 0);
  CHECK(!strncmp(buf, "vwaldr1 seq=7 active=a pending=b tries=0 failed=- a=1000:deadbeef,2000:12345678 b=1001:0badf00d,2001:00000001 crc=", sizeof("vwaldr1 seq=7 active=a pending=b tries=0 failed=- a=1000:deadbeef,2000:12345678 b=1001:0badf00d,2001:00000001 crc=") - 1));
  CHECK_EQ(ldr_parse(buf, n, &p), 0);
  CHECK_EQ(p.seq, 7); CHECK_EQ(p.active, 'a'); CHECK_EQ(p.pending, 'b'); CHECK_EQ(p.slot[1].kcrc, 0x0badf00d);
  /* every single-byte corruption and every truncation is rejected */
  int rejected = 0, total = 0;
  for (int i = 0; i < n - 1; i++) {
    char c[LDR_REC_MAX];
    memcpy(c, buf, n);
    c[i] ^= 0x01;
    total++;
    if (ldr_parse(c, n, &p) != 0) rejected++;
  }
  CHECK_EQ(rejected, total);
  rejected = 0;
  for (int k = 0; k < n - 1; k++) if (ldr_parse(buf, k, &p) != 0) rejected++;
  CHECK_EQ(rejected, n - 1);
  /* empty slots */
  LdrRec e = mk(1, 'a', '-', 0, '-');
  e.slot[1].set = 0;
  n = ldr_format(&e, buf, sizeof(buf));
  CHECK_EQ(ldr_parse(buf, n, &p), 0); CHECK_EQ(p.slot[1].set, 0); CHECK_EQ(p.slot[0].set, 1);
  /* pending == active is invalid */
  LdrRec bad = mk(1, 'a', 'a', 0, '-');
  n = ldr_format(&bad, buf, sizeof(buf));
  CHECK_EQ(ldr_parse(buf, n, &p), -1);
  /* pick */
  LdrRec rr[2] = {mk(4, 'a', '-', 0, '-'), mk(5, 'b', '-', 0, '-')};
  int v[2] = {1, 1};
  CHECK_EQ(ldr_pick(rr, v), 1);
  v[1] = 0; CHECK_EQ(ldr_pick(rr, v), 0);    /* torn newest: the older one */
  v[0] = 0; CHECK_EQ(ldr_pick(rr, v), -1);

  /* decisions */
  int ok[2] = {1, 1}, w, why;
  LdrRec d = mk(3, 'a', 'b', 0, '-');
  CHECK_EQ(ldr_decide(&d, 1, ok, &w, &why), 'b'); CHECK_EQ(w, 1); CHECK_EQ(d.tries, 1); CHECK_EQ(why, LDR_R_TRYING);
  CHECK_EQ(ldr_decide(&d, 1, ok, &w, &why), 'a'); CHECK_EQ(w, 1); CHECK_EQ(d.pending, '-'); CHECK_EQ(d.failed, 'b');
  CHECK_EQ(why, LDR_R_ROLLBACK_UNCONFIRMED);
  CHECK_EQ(ldr_decide(&d, 1, ok, &w, &why), 'a'); CHECK_EQ(w, 0); CHECK_EQ(why, LDR_R_ACTIVE);
  d = mk(3, 'a', 'b', 0, '-');
  int okb[2] = {1, 0};
  CHECK_EQ(ldr_decide(&d, 1, okb, &w, &why), 'a'); CHECK_EQ(why, LDR_R_ROLLBACK_BADSLOT); CHECK_EQ(d.failed, 'b');
  d = mk(3, 'a', '-', 0, '-');
  int oka[2] = {0, 1};
  CHECK_EQ(ldr_decide(&d, 1, oka, &w, &why), 'b'); CHECK_EQ(why, LDR_R_ACTIVE_DAMAGED); CHECK_EQ(w, 0);
  d = mk(3, 'a', '-', 0, 'b');
  CHECK_EQ(ldr_decide(&d, 1, oka, &w, &why), 0); CHECK_EQ(why, LDR_R_NOTHING_VALID);   /* never a failed slot */
  int none[2] = {0, 0};
  CHECK_EQ(ldr_decide(&d, 0, none, &w, &why), 0); CHECK_EQ(why, LDR_R_NORECORD);
  CHECK_EQ(ldr_decide(&d, 0, oka, &w, &why), 'b');
  /* commit / rollback / stage */
  d = mk(3, 'a', 'b', 1, '-');
  CHECK_EQ(ldr_commit(&d, 'a'), -1);           /* only what actually runs */
  CHECK_EQ(ldr_commit(&d, 'b'), 1); CHECK_EQ(d.active, 'b'); CHECK_EQ(d.pending, '-');
  CHECK_EQ(ldr_commit(&d, 'b'), 0);
  CHECK_EQ(ldr_rollback(&d), 0);
  LdrSums s = {1, 2, 3, 4, 1};
  CHECK_EQ(ldr_stage(&d, 'b', 'b', &s), -1);   /* never over the active/running slot */
  CHECK_EQ(ldr_stage(&d, 'a', 'b', &s), 1); CHECK_EQ(d.pending, 'a'); CHECK_EQ(d.slot[0].ucrc, 4);
  CHECK_EQ(ldr_rollback(&d), 1); CHECK_EQ(d.failed, 'a'); CHECK_EQ(d.pending, '-');
  CHECK_EQ(ldr_stage(&d, 'c', 'b', &s), -1);
  /* active slot damaged, the loader booted the other one: the host can repair over the API. Before, commit
   * and stage were both refused (the active and the running slot are never staged over). */
  d = mk(3, 'a', '-', 0, '-');
  CHECK_EQ(ldr_decide(&d, 1, oka, &w, &why), 'b'); CHECK_EQ(why, LDR_R_ACTIVE_DAMAGED);
  CHECK_EQ(ldr_stage(&d, 'a', 'b', &s), -1); CHECK_EQ(ldr_stage(&d, 'b', 'b', &s), -1);
  CHECK_EQ(ldr_commit(&d, 'b'), 1); CHECK_EQ(d.active, 'b'); CHECK_EQ(d.pending, '-');
  CHECK_EQ(ldr_commit(&d, 'b'), 0);
  CHECK_EQ(ldr_stage(&d, 'a', 'b', &s), 1); CHECK_EQ(d.pending, 'a');           /* now slot a can be rewritten */
  d = mk(3, 'a', '-', 0, 'b'); CHECK_EQ(ldr_commit(&d, 'b'), -1);               /* never adopt a failed slot */
  d = mk(3, 'a', '-', 0, '-'); d.slot[1].set = 0; CHECK_EQ(ldr_commit(&d, 'b'), -1);   /* nor an unrecorded one */
  d = mk(3, 'a', '-', 0, '-'); CHECK_EQ(ldr_commit(&d, 0), -1);                 /* nothing booted */
  CHECK_STR(ldr_reason_str(LDR_R_TRY_UNRECORDED), "try-not-recorded-using-active");
  CHECK_EQ(ldr_crc32_update(0, "123456789", 9), 0xCBF43926u);

  /* vectors for the Python port (host/vwaldr.py): formatted records and decisions */
  if (argc > 1) {
    FILE *f = fopen(argv[1], "w");
    if (!f) { perror(argv[1]); return 1; }
    const char acts[] = "ab", pens[] = "-ab", fails[] = "-ab";
    for (int ai = 0; ai < 2; ai++) for (int pi = 0; pi < 3; pi++) for (uint32_t tr = 0; tr < 3; tr++)
      for (int fi = 0; fi < 3; fi++) for (int okm = 0; okm < 4; okm++) {
        if (pens[pi] == acts[ai]) continue;
        LdrRec x = mk(100 + tr, acts[ai], pens[pi], tr, fails[fi]);
        int o[2] = {okm & 1, (okm >> 1) & 1}, ww, rs;
        char line[LDR_REC_MAX];
        ldr_format(&x, line, sizeof(line));
        line[strlen(line) - 1] = 0;
        char boot = ldr_decide(&x, 1, o, &ww, &rs);
        char after[LDR_REC_MAX];
        ldr_format(&x, after, sizeof(after));
        after[strlen(after) - 1] = 0;
        fprintf(f, "%s|%d%d|%c|%d|%s|%s\n", line, o[0], o[1], boot ? boot : '0', ww, ldr_reason_str(rs), after);
      }
    fclose(f);
  }
  DONE();
}

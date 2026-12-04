/* WP9: SHA-256/HMAC vectors, key store parse/format, challenge-response, lockout guards, FTP path policy */
#include "t.h"
#include <stdlib.h>
#include "../../plugin/auth.h"
#include "../../plugin/sha256.h"
#include "../../plugin/proto.h"

static void sha_hex(const void *d, size_t n, char *out) { Sha256 s; uint8_t h[32]; sha256_init(&s); sha256_update(&s, d, n); sha256_final(&s, h); hex_encode(h, 32, out); }
static void hmac_hex(const void *k, size_t kl, const void *d, size_t n, char *out) { uint8_t h[32]; hmac_sha256(k, kl, d, n, h); hex_encode(h, 32, out); }

int main(void) {
  char h[65];
  sha_hex("", 0, h); CHECK_STR(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  sha_hex("abc", 3, h); CHECK_STR(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  const char *m2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  sha_hex(m2, strlen(m2), h); CHECK_STR(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  { char *mil = malloc(1000000); memset(mil, 'a', 1000000);
    Sha256 s; uint8_t d[32]; sha256_init(&s);
    for (int i = 0; i < 1000000; i += 333) sha256_update(&s, mil + i, i + 333 > 1000000 ? 1000000 - i : 333);   /* odd chunking */
    sha256_final(&s, d); hex_encode(d, 32, h); free(mil);
    CHECK_STR(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"); }
  uint8_t k1[20]; memset(k1, 0x0b, 20);
  hmac_hex(k1, 20, "Hi There", 8, h); CHECK_STR(h, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  hmac_hex("Jefe", 4, "what do ya want for nothing?", 28, h); CHECK_STR(h, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  uint8_t k6[131]; memset(k6, 0xaa, 131);
  const char *m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
  hmac_hex(k6, 131, m6, strlen(m6), h); CHECK_STR(h, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");

  /* scopes */
  uint32_t sc;
  CHECK_EQ(scopes_parse("observe,control", &sc), 0); CHECK_EQ(sc, SC_OBSERVE | SC_CONTROL);
  CHECK_EQ(scopes_parse("all", &sc), 0); CHECK_EQ(sc, SC_ALL);
  CHECK_EQ(scopes_parse("none", &sc), 0); CHECK_EQ(sc, 0);
  CHECK_EQ(scopes_parse("observe,", &sc), -1); CHECK_EQ(scopes_parse("root", &sc), -1); CHECK_EQ(scopes_parse("", &sc), -1);
  char ss[40]; scopes_str(SC_OBSERVE | SC_MAINT, ss, sizeof(ss)); CHECK_STR(ss, "observe,maint");

  /* store: legacy by default; add / format / parse round trip */
  AuthStore a, b;
  auth_init(&a);
  CHECK_EQ(auth_anon(&a), SC_ALL);
  uint8_t sec[32]; for (int i = 0; i < 32; i++) sec[i] = (uint8_t)(i * 7 + 1);
  CHECK_EQ(auth_add(&a, "host1", SC_ALL, sec, "main pc"), 0);
  CHECK_EQ(auth_add(&a, "host1", SC_ALL, sec, "dup"), -2);
  CHECK_EQ(auth_add(&a, "Bad Id", SC_ALL, sec, ""), -3);
  CHECK_EQ(auth_add(&a, "obs", SC_OBSERVE, sec, "viewer"), 0);
  char txt[2048];
  int n = auth_format(&a, txt, sizeof(txt));
  CHECK(n > 0);
  auth_init(&b);
  CHECK_EQ(auth_parse(&b, txt, n), 0);
  CHECK_EQ(auth_count(&b, SC_MAINT), 1); CHECK_EQ(auth_count(&b, SC_OBSERVE), 2);
  /* malformed stores are rejected as a whole (the caller then fails closed) */
  CHECK_EQ(auth_parse(&b, "anon all\nkey x all 00\n", 22), -1);
  CHECK_EQ(auth_parse(&b, "key x all 0000000000000000000000000000000000000000000000000000000000000000\n", 73), -1);  /* no anon line */
  CHECK_EQ(auth_parse(&b, "anon sudo\n", 10), -1);
  CHECK_EQ(auth_parse(&b, "anon none\r\n# c\n\n", 16), 0); CHECK_EQ(auth_anon(&b), 0);
  /* lockout guards */
  auth_init(&b);
  CHECK_EQ(auth_set_anon(&b, 0), -1);                 /* no maint key: cannot leave legacy */
  CHECK_EQ(auth_add(&b, "m", SC_MAINT | SC_OBSERVE, sec, ""), 0);
  CHECK_EQ(auth_set_anon(&b, SC_OBSERVE), 0);
  CHECK_EQ(auth_revoke(&b, "m"), -2);                 /* the last maint key of an enforcing store stays */
  CHECK_EQ(auth_revoke(&b, "nope"), -1);
  CHECK_EQ(auth_set_anon(&b, SC_ALL), 0);
  CHECK_EQ(auth_revoke(&b, "m"), 0);

  /* challenge-response */
  const char *sn = "00112233445566778899aabbccddeeff", *cn = "fedcba9876543210";
  char msg[200], mac[65], proof[65];
  snprintf(msg, sizeof(msg), "vwa1|cmd|%s|%s|host1", sn, cn);
  hmac_hex(sec, 32, msg, strlen(msg), mac);
  uint32_t got = 0;
  CHECK_EQ(auth_verify(&a, "host1", "cmd", sn, cn, mac, &got, proof), 0); CHECK_EQ(got, SC_ALL);
  snprintf(msg, sizeof(msg), "vwa1-proof|cmd|%s|%s|host1", sn, cn);
  hmac_hex(sec, 32, msg, strlen(msg), h); CHECK_STR(proof, h);
  CHECK_EQ(auth_verify(&a, "host1", "ftp", sn, cn, mac, &got, proof), -1);       /* bound to the channel */
  CHECK_EQ(auth_verify(&a, "host1", "cmd", "ffff", cn, mac, &got, proof), -1);   /* bound to the server nonce */
  CHECK_EQ(auth_verify(&a, "obs", "cmd", sn, cn, mac, &got, proof), -1);         /* bound to the id */
  CHECK_EQ(auth_verify(&a, "host1", "cmd", sn, "short", mac, &got, proof), -1);
  CHECK_EQ(auth_verify(&a, "host1", "cmd", "", cn, mac, &got, proof), -1);       /* no hello: no challenge */
  mac[0] = mac[0] == '0' ? '1' : '0';
  CHECK_EQ(auth_verify(&a, "host1", "cmd", sn, cn, mac, &got, proof), -1);
  CHECK_EQ(auth_revoke(&a, "host1"), 0);
  mac[0] = mac[0] == '0' ? '1' : '0';
  CHECK_EQ(auth_verify(&a, "host1", "cmd", sn, cn, mac, &got, proof), -1);       /* revoked */
  char list[512]; auth_list(&a, list, sizeof(list)); CHECK(strstr(list, "\"id\":\"obs\"") && !strstr(list, "host1"));
  CHECK(strstr(txt, "anon observe,control,maint") != NULL);

  /* FTP path policy */
  CHECK_EQ(ftp_path_scope("ux0:data/vwagent/auth/keys.txt", 0), SC_DENY);
  CHECK_EQ(ftp_path_scope("UX0:/DATA//VWAGENT/AUTH/keys.txt", 0), SC_DENY);
  CHECK_EQ(ftp_path_scope("ux0:/data/vwagent/auth", 1), SC_DENY);
  CHECK_EQ(ftp_path_scope("ux0:data/vwagent/auth/", 0), SC_DENY);
  CHECK_EQ(ftp_path_scope("ux0:data/vwagent/authx", 0), SC_OBSERVE);
  CHECK_EQ(ftp_path_scope("ux0:data/vwagent/log.txt", 0), SC_OBSERVE);
  CHECK_EQ(ftp_path_scope("ux0:data/vwagent/log.txt", 1), SC_MAINT);
  CHECK_EQ(ftp_path_scope("ur0:tai/config.txt", 1), SC_MAINT);
  CHECK_EQ(ftp_path_scope("ux0:tai/config.txt", 1), SC_MAINT);
  CHECK_EQ(ftp_path_scope("ux0:/tai", 1), SC_MAINT);
  CHECK_EQ(ftp_path_scope("ux0:taiga/x", 1), SC_CONTROL);
  CHECK_EQ(ftp_path_scope("ux0:data/NFSSE/USER/quit", 1), SC_CONTROL);
  CHECK_EQ(ftp_path_scope("os0:kd/x", 1), SC_MAINT);
  CHECK_EQ(ftp_path_scope("ux0:data/../tai/x", 1), SC_DENY);
  CHECK_EQ(ftp_path_scope("ux0:data/./x", 0), SC_DENY);
  CHECK_EQ(ftp_path_scope("ux0:data/.hidden", 1), SC_CONTROL);
  DONE();
}

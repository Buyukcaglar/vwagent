/* Pairing and scoped access for both servers (WP9). Pure: host-tested in tests/c.
 *
 * Scopes: observe (read-only: state, captures, FTP reads), control (test control: input, launch/close,
 * reboot, FTP writes outside system paths), maint (maintenance: update, auth changes, FTP writes to
 * ur0:, ux0:tai, ux0:data/vwagent, system devices). Each scope is granted separately.
 *
 * Credentials are 32-byte secrets with an id, stored on the console in ux0:data/vwagent/auth/keys.txt
 * (never readable or writable over FTP). A client proves a secret with HMAC-SHA256 over a fresh server
 * nonce (challenge-response): the secret itself never crosses the network after enrollment. This keeps
 * other LAN clients without the secret out and stops replay of a recorded login. It does NOT encrypt
 * anything: commands, replies, screenshots and files are plaintext, and an active attacker on the path can
 * take over an authenticated TCP session. Enrollment ("pair") returns the new secret once, in plaintext.
 *
 * "anon" is the scope set of unauthenticated sessions: all (legacy, the default: existing installs keep
 * working), observe, or none (enforcing). Switching away from legacy is a deliberate maintenance command. */
#ifndef VWA_AUTH_H
#define VWA_AUTH_H
#include "pure.h"

enum { SC_OBSERVE = 1, SC_CONTROL = 2, SC_MAINT = 4, SC_ALL = 7, SC_DENY = 0x100 };

#define AUTH_KEYS   16
#define AUTH_ID     16     /* 1-15 chars [a-z0-9_-] */
#define AUTH_LABEL  32
#define AUTH_SECRET 32

typedef struct { char id[AUTH_ID]; uint32_t scopes; uint8_t secret[AUTH_SECRET]; char label[AUTH_LABEL]; int inuse; } AuthKey;
typedef struct {
  vwa_mutex_t m;
  vwa_mutex_t cm;                  /* serialises auth_change (read-modify-commit) */
  uint32_t anon;
  AuthKey k[AUTH_KEYS];
  uint32_t gen;
  uint32_t ok, failed;
} AuthStore;

void auth_init(AuthStore *a);                       /* legacy: anon = all, no keys. Creates the locks: once per store */
int auth_parse(AuthStore *a, const char *text, int len);   /* 0 ok, -1 malformed (store left unchanged) */
int auth_format(AuthStore *a, char *out, int cap);  /* bytes or -1 */
int scopes_parse(const char *s, uint32_t *out);     /* "observe,control,maint" | "all" | "none" */
void scopes_str(uint32_t sc, char *out, int cap);
int auth_id_ok(const char *id);
int auth_add(AuthStore *a, const char *id, uint32_t scopes, const uint8_t secret[AUTH_SECRET], const char *label);
int auth_revoke(AuthStore *a, const char *id);      /* 0 ok, -1 unknown */
int auth_count(AuthStore *a, uint32_t need_scope);  /* keys holding need_scope */
uint32_t auth_anon(AuthStore *a);
/* refuses to drop maint from anon unless a key with maint exists (no lockout); 0 ok, -1 refused */
int auth_set_anon(AuthStore *a, uint32_t anon);
/* Verify mac_hex = HMAC(secret, "vwa1|<ctx>|<snonce>|<cnonce>|<id>"). On success: scopes, and proof_hex
 * (65 bytes) = HMAC(secret, "vwa1-proof|<ctx>|<snonce>|<cnonce>|<id>") so the client can check the agent. */
int auth_verify(AuthStore *a, const char *id, const char *ctx, const char *snonce, const char *cnonce,
                const char *mac_hex, uint32_t *scopes, char *proof_hex);
void auth_list(AuthStore *a, char *out, int cap);   /* JSON array of {id, scopes, label} */

/* One change of the credential store (pair, revoke, authmode): under a's change lock, format a, parse it
 * into scratch (an AuthStore initialised once, never shared), apply fn to scratch, format it into text and
 * hand that to commit (which saves it and loads it into a). Every change goes through here, so two changes
 * can never both start from the same old store. fn's and commit's results are returned (0 ok); text and the
 * scratch keys are wiped. */
int auth_change(AuthStore *a, AuthStore *scratch, char *text, int cap, int (*fn)(AuthStore *, const void *),
                const void *arg, int (*commit)(const char *text, int len));

/* FTP login. USER calls ftp_login_reset (back to the unauthenticated scopes); PASS calls ftp_login with the
 * USER argument and the nonce sent in reply to it. "vwa1:<cnonce>:<hmac>" logs in with the key's scopes,
 * anything else with the unauthenticated ones. Every outcome sets *scopes and *authed: a failed login
 * drops the session to the unauthenticated scopes. proof_hex: 65 bytes, set for FTP_LOGIN_KEY. */
enum { FTP_LOGIN_KEY = 1, FTP_LOGIN_ANON = 0, FTP_LOGIN_FAIL = -1, FTP_LOGIN_ANON_REFUSED = -2 };
void ftp_login_reset(AuthStore *a, uint32_t *scopes, int *authed);
int ftp_login(AuthStore *a, const char *user, const char *snonce, const char *pass, uint32_t *scopes, int *authed,
              char *proof_hex);

/* Canonical key for policy and writer reservations. Caller supplies at least strlen(in)+1 bytes. */
void ftp_normalize(const char *in, char *out, int cap);

/* FTP path policy: the scope a session needs for a read (write = 0), a write (write = 1) or a rename/removal
 * (write = 2: source and destination of RNFR/RNTO, DELE, RMD, SITE PUBLISH) of a Vita path ("ux0:data/x" or
 * "ux0:/data/x"), or SC_DENY. For write = 2 the path also needs the scope of every protected path below it,
 * and an ancestor of the credential store is denied. */
uint32_t ftp_path_scope(const char *vita_path, int write);

#endif

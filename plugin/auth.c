#include "auth.h"
#include "proto.h"
#include "sha256.h"

void auth_init(AuthStore *a) {
  vwa_mutex_init(&a->m, "vwa_auth");
  vwa_mutex_init(&a->cm, "vwa_authc");
  a->anon = SC_ALL;
  memset(a->k, 0, sizeof(a->k));
  a->gen = 0;
  a->ok = a->failed = 0;
}

int auth_id_ok(const char *id) {
  int n = 0;
  for (; id[n]; n++)
    if (!((id[n] >= 'a' && id[n] <= 'z') || (id[n] >= '0' && id[n] <= '9') || id[n] == '_' || id[n] == '-')) return 0;
  return n > 0 && n < AUTH_ID;
}

int scopes_parse(const char *s, uint32_t *out) {
  if (!strcmp(s, "all")) { *out = SC_ALL; return 0; }
  if (!strcmp(s, "none")) { *out = 0; return 0; }
  uint32_t v = 0;
  while (*s) {
    const char *e = s;
    while (*e && *e != ',') e++;
    int n = (int)(e - s);
    if (n == 7 && !strncmp(s, "observe", 7)) v |= SC_OBSERVE;
    else if (n == 7 && !strncmp(s, "control", 7)) v |= SC_CONTROL;
    else if (n == 5 && !strncmp(s, "maint", 5)) v |= SC_MAINT;
    else return -1;
    s = *e ? e + 1 : e;
    if (*e && !*s) return -1;   /* trailing comma */
  }
  if (!v) return -1;
  *out = v;
  return 0;
}

void scopes_str(uint32_t sc, char *out, int cap) {
  JBuf j;
  jb_init(&j, out, cap);
  if (!(sc & SC_ALL)) { jb_add(&j, "none"); return; }
  const char *sep = "";
  if (sc & SC_OBSERVE) { jb_add(&j, "observe"); sep = ","; }
  if (sc & SC_CONTROL) { jb_add(&j, "%scontrol", sep); sep = ","; }
  if (sc & SC_MAINT) jb_add(&j, "%smaint", sep);
}

static int find_key(AuthStore *a, const char *id) {
  for (int i = 0; i < AUTH_KEYS; i++)
    if (a->k[i].inuse && !strcmp(a->k[i].id, id)) return i;
  return -1;
}

static int add_locked(AuthStore *a, const char *id, uint32_t scopes, const uint8_t *secret, const char *label) {
  if (!auth_id_ok(id) || !(scopes & SC_ALL) || (scopes & ~SC_ALL)) return -3;
  if (find_key(a, id) >= 0) return -2;
  for (int i = 0; i < AUTH_KEYS; i++) {
    if (a->k[i].inuse) continue;
    AuthKey *k = &a->k[i];
    memset(k, 0, sizeof(*k));
    memcpy(k->id, id, strlen(id) + 1);
    k->scopes = scopes;
    memcpy(k->secret, secret, AUTH_SECRET);
    int n = 0;
    for (; label && label[n] && n < AUTH_LABEL - 1; n++) k->label[n] = (label[n] >= 0x20 && label[n] < 0x7F) ? label[n] : '_';
    k->label[n] = 0;
    k->inuse = 1;
    a->gen++;
    return 0;
  }
  return -1;
}

/* keys.txt:
 *   # comment
 *   anon <scopes>
 *   key <id> <scopes> <64 hex> [label]                                    */
int auth_parse(AuthStore *a, const char *text, int len) {
  AuthStore t;
  t.anon = SC_ALL;
  memset(t.k, 0, sizeof(t.k));
  t.gen = 0;
  int seen_anon = 0;
  char line[256];
  int pos = 0;
  while (pos < len) {
    int e = pos;
    while (e < len && text[e] != '\n') e++;
    int n = e - pos;
    if (n > 0 && text[e - 1] == '\r') n--;
    if (n >= (int)sizeof(line)) return -1;
    memcpy(line, text + pos, n);
    line[n] = 0;
    pos = e + 1;
    const char *p = line;
    char w[80];
    int tl = tok_next(&p, w, sizeof(w));
    if (tl == 0 || w[0] == '#') continue;
    if (tl < 0) return -1;
    if (!strcmp(w, "anon")) {
      uint32_t sc;
      if (tok_next(&p, w, sizeof(w)) <= 0 || scopes_parse(w, &sc) < 0) return -1;
      t.anon = sc;
      seen_anon = 1;
    } else if (!strcmp(w, "key")) {
      char id[AUTH_ID + 4], sc_s[40], hex[80];
      uint32_t sc;
      uint8_t sec[AUTH_SECRET];
      if (tok_next(&p, id, sizeof(id)) <= 0 || tok_next(&p, sc_s, sizeof(sc_s)) <= 0 || tok_next(&p, hex, sizeof(hex)) <= 0)
        return -1;
      if (scopes_parse(sc_s, &sc) < 0 || hex_decode(hex, sec, AUTH_SECRET) != AUTH_SECRET) return -1;
      while (*p == ' ') p++;
      if (add_locked(&t, id, sc, sec, p) < 0) return -1;
    } else return -1;
  }
  if (!seen_anon) return -1;
  vwa_lock(&a->m);
  a->anon = t.anon;
  memcpy(a->k, t.k, sizeof(a->k));
  a->gen++;
  vwa_unlock(&a->m);
  return 0;
}

int auth_format(AuthStore *a, char *out, int cap) {
  JBuf j;
  jb_init(&j, out, cap);
  char sc[40], hex[2 * AUTH_SECRET + 1];
  vwa_lock(&a->m);
  scopes_str(a->anon, sc, sizeof(sc));
  jb_add(&j, "# vwagent auth store v1 (see README: Access control)\nanon %s\n", sc);
  for (int i = 0; i < AUTH_KEYS; i++) {
    if (!a->k[i].inuse) continue;
    scopes_str(a->k[i].scopes, sc, sizeof(sc));
    hex_encode(a->k[i].secret, AUTH_SECRET, hex);
    jb_add(&j, "key %s %s %s %s\n", a->k[i].id, sc, hex, a->k[i].label);
  }
  vwa_unlock(&a->m);
  memset(hex, 0, sizeof(hex));
  return j.overflow ? -1 : j.len;
}

int auth_add(AuthStore *a, const char *id, uint32_t scopes, const uint8_t secret[AUTH_SECRET], const char *label) {
  vwa_lock(&a->m);
  int r = add_locked(a, id, scopes, secret, label);
  vwa_unlock(&a->m);
  return r;
}

int auth_revoke(AuthStore *a, const char *id) {
  vwa_lock(&a->m);
  int i = find_key(a, id), r = -1;
  if (i >= 0) {
    /* never leave an enforcing store without a maintenance key */
    int maint_left = 0;
    for (int k = 0; k < AUTH_KEYS; k++)
      if (k != i && a->k[k].inuse && (a->k[k].scopes & SC_MAINT)) maint_left++;
    if (!(a->anon & SC_MAINT) && (a->k[i].scopes & SC_MAINT) && !maint_left) r = -2;
    else { memset(&a->k[i], 0, sizeof(a->k[i])); a->gen++; r = 0; }
  }
  vwa_unlock(&a->m);
  return r;
}

int auth_count(AuthStore *a, uint32_t need) {
  vwa_lock(&a->m);
  int n = 0;
  for (int i = 0; i < AUTH_KEYS; i++)
    if (a->k[i].inuse && (a->k[i].scopes & need) == need) n++;
  vwa_unlock(&a->m);
  return n;
}

uint32_t auth_anon(AuthStore *a) {
  vwa_lock(&a->m);
  uint32_t v = a->anon;
  vwa_unlock(&a->m);
  return v;
}

int auth_set_anon(AuthStore *a, uint32_t anon) {
  vwa_lock(&a->m);
  int has_maint = 0, r = 0;
  for (int i = 0; i < AUTH_KEYS; i++)
    if (a->k[i].inuse && (a->k[i].scopes & SC_MAINT)) has_maint = 1;
  if (!(anon & SC_MAINT) && !has_maint) r = -1;
  else { a->anon = anon & SC_ALL; a->gen++; }
  vwa_unlock(&a->m);
  return r;
}

static void mac_of(const uint8_t *secret, const char *tag, const char *ctx, const char *sn, const char *cn,
                   const char *id, uint8_t out[32]) {
  char msg[256];
  JBuf j;
  jb_init(&j, msg, sizeof(msg));
  jb_add(&j, "%s|%s|%s|%s|%s", tag, ctx, sn, cn, id);
  hmac_sha256(secret, AUTH_SECRET, msg, (size_t)j.len, out);
}

int auth_verify(AuthStore *a, const char *id, const char *ctx, const char *snonce, const char *cnonce,
                const char *mac_hex, uint32_t *scopes, char *proof_hex) {
  uint8_t want[32], got[32];
  int ok = 0;
  if (!snonce[0] || strlen(cnonce) < 16 || strlen(cnonce) > 64 || strlen(snonce) > 64 || strlen(ctx) > 8 ||
      hex_decode(mac_hex, got, 32) != 32)
    goto out_unlocked;
  vwa_lock(&a->m);
  int i = find_key(a, id);
  /* an unknown id costs the same HMAC as a known one: the reply time does not tell which ids exist */
  static const uint8_t dummy[AUTH_SECRET];
  mac_of(i >= 0 ? a->k[i].secret : dummy, "vwa1", ctx, snonce, cnonce, id, want);
  int eq = ct_equal(want, got, 32);
  if (i >= 0 && eq) {
    ok = 1;
    *scopes = a->k[i].scopes;
    uint8_t proof[32];
    mac_of(a->k[i].secret, "vwa1-proof", ctx, snonce, cnonce, id, proof);
    hex_encode(proof, 32, proof_hex);
  }
  if (ok) a->ok++; else a->failed++;
  vwa_unlock(&a->m);
out_unlocked:
  return ok ? 0 : -1;
}

void auth_list(AuthStore *a, char *out, int cap) {
  JBuf j;
  jb_init(&j, out, cap);
  char sc[40];
  vwa_lock(&a->m);
  jb_add(&j, "[");
  int first = 1;
  for (int i = 0; i < AUTH_KEYS; i++) {
    if (!a->k[i].inuse) continue;
    scopes_str(a->k[i].scopes, sc, sizeof(sc));
    jb_add(&j, "%s{\"id\":", first ? "" : ",");
    jb_str(&j, a->k[i].id);
    jb_add(&j, ",\"scopes\":\"%s\",\"label\":", sc);
    jb_str(&j, a->k[i].label);
    jb_add(&j, "}");
    first = 0;
  }
  jb_add(&j, "]");
  vwa_unlock(&a->m);
  if (j.overflow) { jb_init(&j, out, cap); jb_add(&j, "null"); }
}

/* ---- FTP path policy ---- */
void ftp_normalize(const char *in, char *out, int cap) {
  int n = 0;
  for (const char *p = in; *p && n < cap - 1; p++) {
    char c = *p;
    if (c >= 'A' && c <= 'Z') c += 32;
    if (c == '\\') c = '/';
    if (c == '/' && (n == 0 || out[n - 1] == '/' || out[n - 1] == ':')) continue;   /* "ux0:/a//b" -> "ux0:a/b" */
    out[n++] = c;
  }
  while (n > 0 && out[n - 1] == '/') n--;
  out[n] = 0;
}

/* p is at prefix pre, on a component boundary */
static int under(const char *p, const char *pre) {
  size_t n = strlen(pre);
  if (strncmp(p, pre, n)) return 0;
  return p[n] == 0 || p[n] == '/' || pre[n - 1] == ':';
}

/* the credential store and the copies "auth_reset" leaves (auth.reset<N>): never reachable over FTP */
#define AUTH_STORE_PATH "ux0:data/vwagent/auth"
static int denied(const char *p) {
  return under(p, AUTH_STORE_PATH) || !strncmp(p, AUTH_STORE_PATH ".", sizeof(AUTH_STORE_PATH ".") - 1);
}

static const char *const MAINT[] = {"ur0:", "ux0:tai", "ux0:data/vwagent", "os0:", "vs0:", "sa0:", "pd0:", "tm0:",
                                    "ud0:", "vd0:", "gro0:", "grw0:", "host0:", "sd0:", NULL};

uint32_t ftp_path_scope(const char *vita_path, int write) {
  char p[600];
  if (strlen(vita_path) >= sizeof(p)) return SC_DENY;
  ftp_normalize(vita_path, p, sizeof(p));
  /* "." / ".." components never reach here (the FTP resolver folds them), but refuse them anyway */
  for (const char *q = p; *q; q++)
    if (*q == '.' && (q == p || q[-1] == '/' || q[-1] == ':') && (q[1] == 0 || q[1] == '/' || (q[1] == '.' && (q[2] == 0 || q[2] == '/'))))
      return SC_DENY;
  if (!*p || denied(p)) return SC_DENY;
  if (!write) return SC_OBSERVE;
  uint32_t need = SC_CONTROL;
  for (int i = 0; MAINT[i]; i++)
    if (under(p, MAINT[i])) need = SC_MAINT;
  if (write == 2) {
    /* rename / remove: the whole tree under p moves or goes, so p needs the strongest scope of anything
     * protected inside it ("ux0:data" -> "ux0:d2" would otherwise move the store out of the policy's reach) */
    if (under(AUTH_STORE_PATH, p)) return SC_DENY;
    for (int i = 0; MAINT[i]; i++)
      if (under(MAINT[i], p)) need = SC_MAINT;
  }
  return need;
}

/* ---- serialised store changes ---- */
int auth_change(AuthStore *a, AuthStore *scratch, char *text, int cap, int (*fn)(AuthStore *, const void *),
                const void *arg, int (*commit)(const char *, int)) {
  vwa_lock(&a->cm);
  int n = auth_format(a, text, cap), r = -1;
  if (n > 0 && auth_parse(scratch, text, n) == 0 && (r = fn(scratch, arg)) == 0) {
    n = auth_format(scratch, text, cap);
    r = n > 0 ? commit(text, n) : -1;
  }
  memset(text, 0, (size_t)cap);
  memset(scratch->k, 0, sizeof(scratch->k));
  vwa_unlock(&a->cm);
  return r;
}

/* ---- FTP login ---- */
void ftp_login_reset(AuthStore *a, uint32_t *scopes, int *authed) {
  *scopes = auth_anon(a);
  *authed = 0;
}

int ftp_login(AuthStore *a, const char *user, const char *snonce, const char *pass, uint32_t *scopes, int *authed,
              char *proof_hex) {
  if (!strncmp(pass, "vwa1:", 5)) {
    char cn[72], mac[72];
    const char *c = pass + 5, *m = strchr(c, ':');
    uint32_t sc = 0;
    int ok = m && m - c > 0 && m - c < (int)sizeof(cn) && strlen(m + 1) < sizeof(mac) && snonce[0];
    if (ok) {
      memcpy(cn, c, (size_t)(m - c));
      cn[m - c] = 0;
      memcpy(mac, m + 1, strlen(m + 1) + 1);
      ok = auth_verify(a, user, "ftp", snonce, cn, mac, &sc, proof_hex) == 0;
    }
    if (!ok) {   /* a failed login never keeps what an earlier login granted */
      ftp_login_reset(a, scopes, authed);
      return FTP_LOGIN_FAIL;
    }
    *scopes = sc;
    *authed = 1;
    return FTP_LOGIN_KEY;
  }
  ftp_login_reset(a, scopes, authed);
  return *scopes ? FTP_LOGIN_ANON : FTP_LOGIN_ANON_REFUSED;
}

/* WP3/WP4/WP9 policy on the real command table: invalid or refused requests run no handler; ids dedup
 * mutations only; scopes and ownership gate before any handler; replies are captured for replay. */
#include "t.h"
#include "../../plugin/dispatch.h"
#include "../../plugin/proto.h"

static char sent[8192];
static int sent_len;
static int calls[CMD_COUNT];
static int fake_send(Sess *s, const void *b, int n) { (void)s; if (sent_len + n < (int)sizeof(sent)) { memcpy(sent + sent_len, b, n); sent_len += n; sent[sent_len] = 0; } return n; }
static uint64_t now_val = 1000000000ULL;
static uint64_t fake_now(void) { return now_val; }

#define H(name) static void h_##name(Sess *s, char *arg) { (void)arg; calls[CMD_##name]++; sess_reply(s, "OK " #name " %d", calls[CMD_##name]); }
H(HELLO) H(AUTH) H(PING) H(HELP) H(STATE) H(STATS) H(CAPS) H(DIAG) H(TOUCHDIAG) H(SCREENSHOT) H(CAPTURE) H(TOUCHREC)
H(REQ) H(OWN) H(SCREEN) H(KEEPAWAKE) H(LAUNCH) H(CLOSE) H(URI) H(PRESS) H(HOLD) H(RELEASE) H(TOUCH) H(SWIPE)
H(REBOOT) H(DISABLE) H(ENABLE) H(LOG) H(MEASURE) H(UPDATE) H(PAIR) H(KEYS) H(REVOKE) H(AUTHMODE) H(FBDIAG)
static void h_QUIT(Sess *s, char *arg) { (void)arg; calls[CMD_QUIT]++; sess_reply(s, "OK bye"); s->quit = 1; }
static void h_silent(Sess *s, char *arg) { (void)s; (void)arg; }
static cmd_fn FNS[CMD_COUNT] = {
  [CMD_HELLO] = h_HELLO, [CMD_AUTH] = h_AUTH, [CMD_PING] = h_PING, [CMD_HELP] = h_HELP, [CMD_QUIT] = h_QUIT,
  [CMD_STATE] = h_STATE, [CMD_STATS] = h_STATS, [CMD_CAPS] = h_CAPS, [CMD_DIAG] = h_DIAG, [CMD_TOUCHDIAG] = h_TOUCHDIAG,
  [CMD_SCREENSHOT] = h_SCREENSHOT, [CMD_CAPTURE] = h_CAPTURE, [CMD_TOUCHREC] = h_TOUCHREC, [CMD_REQ] = h_REQ,
  [CMD_OWN] = h_OWN, [CMD_SCREEN] = h_SCREEN, [CMD_KEEPAWAKE] = h_KEEPAWAKE, [CMD_LAUNCH] = h_LAUNCH,
  [CMD_CLOSE] = h_CLOSE, [CMD_URI] = h_URI, [CMD_PRESS] = h_PRESS, [CMD_HOLD] = h_HOLD, [CMD_RELEASE] = h_RELEASE,
  [CMD_TOUCH] = h_TOUCH, [CMD_SWIPE] = h_SWIPE, [CMD_REBOOT] = h_REBOOT, [CMD_DISABLE] = h_DISABLE,
  [CMD_ENABLE] = h_ENABLE, [CMD_LOG] = h_LOG, [CMD_MEASURE] = h_MEASURE, [CMD_UPDATE] = h_UPDATE, [CMD_PAIR] = h_PAIR,
  [CMD_KEYS] = h_KEYS, [CMD_REVOKE] = h_REVOKE, [CMD_AUTHMODE] = h_AUTHMODE, [CMD_FBDIAG] = h_FBDIAG};

static ReqTab rt; static Owner own; static AuthStore au;
static DispatchCtx D = {&rt, &own, &au, fake_now};
static int total_calls(void) { int n = 0; for (int i = 0; i < CMD_COUNT; i++) n += calls[i]; return n; }
static const char *last_line(void) {
  static char l[600];
  int e = sent_len - 1, b = e - 1;
  while (b >= 0 && sent[b] != '\n') b--;
  memcpy(l, sent + b + 1, e - b - 1); l[e - b - 1] = 0;
  return l;
}
static int run(Sess *s, const char *line) { char b[1100]; strcpy(b, line); return dispatch_line(s, &D, b, FNS); }
static void sess(Sess *s, uint32_t scopes) { memset(s, 0, sizeof(*s)); s->send = fake_send; s->scopes = scopes; }

int main(void) {
  rt_init(&rt); own_init(&own); auth_init(&au);
  for (int i = 0; i < CMD_COUNT; i++) { CHECK(CMD_SPECS[i].name != NULL); CHECK(FNS[i] != NULL); }
  /* the table: every global mutation is also recorded; binary replies are never recorded */
  for (int i = 0; i < CMD_COUNT; i++) {
    if (CMD_SPECS[i].flags & F_GLOBAL) CHECK(CMD_SPECS[i].flags & F_MUT);
    if (CMD_SPECS[i].flags & F_BINARY) CHECK(!(CMD_SPECS[i].flags & F_GLOBAL));
  }
  Sess a, b, o;
  sess(&a, SC_ALL);
  /* unknown / empty / bad ids run nothing */
  run(&a, "frobnicate now"); CHECK(!strncmp(last_line(), "ERR unknown command 'frobnicate'", 32));
  run(&a, ""); CHECK(!strncmp(last_line(), "ERR E_EMPTY", 11));
  run(&a, "@bad press cross"); CHECK(!strncmp(last_line(), "ERR E_BAD_ID", 12));
  run(&a, "@x.0 press cross"); CHECK(!strncmp(last_line(), "ERR E_BAD_ID", 12));
  run(&a, "@x.1"); CHECK(!strncmp(last_line(), "ERR E_EMPTY", 11));
  run(&a, "pressssssssssssssssssssssss cross"); CHECK(!strncmp(last_line(), "ERR unknown command", 19));
  CHECK_EQ(total_calls(), 0);
  /* scopes: an observe-only session can read but not act */
  sess(&o, SC_OBSERVE);
  run(&o, "state"); CHECK_EQ(calls[CMD_STATE], 1);
  run(&o, "press cross"); CHECK(!strncmp(last_line(), "ERR E_SCOPE needs control", 25)); CHECK_EQ(calls[CMD_PRESS], 0);
  run(&o, "reboot"); CHECK_EQ(calls[CMD_REBOOT], 0);
  run(&o, "disable"); CHECK_EQ(calls[CMD_DISABLE], 0);
  sess(&o, 0);                                     /* enforcing, not authenticated */
  run(&o, "state"); CHECK(!strncmp(last_line(), "ERR E_SCOPE", 11)); CHECK_EQ(calls[CMD_STATE], 1);
  run(&o, "hello"); run(&o, "auth x y z"); run(&o, "ping"); CHECK_EQ(calls[CMD_HELLO] + calls[CMD_AUTH] + calls[CMD_PING], 3);
  sess(&o, SC_CONTROL | SC_OBSERVE);
  run(&o, "pair x all"); CHECK_EQ(calls[CMD_PAIR], 0);   /* maintenance needs maint */
  /* deduplication */
  run(&a, "@n1.1 press cross 120"); CHECK_EQ(calls[CMD_PRESS], 1); CHECK_STR(last_line(), "OK PRESS 1");
  run(&a, "@n1.1 press cross 120"); CHECK_EQ(calls[CMD_PRESS], 1); CHECK_STR(last_line(), "OK PRESS 1");   /* replayed */
  sess(&b, SC_ALL);                                                                                    /* another connection */
  run(&b, "@n1.1 press cross 120"); CHECK_EQ(calls[CMD_PRESS], 1); CHECK_STR(last_line(), "OK PRESS 1");
  run(&a, "@n1.1 press cross 999"); CHECK(!strncmp(last_line(), "ERR E_ID_REUSE", 14)); CHECK_EQ(calls[CMD_PRESS], 1);
  run(&a, "@n1.2 press cross 120"); CHECK_EQ(calls[CMD_PRESS], 2);
  run(&a, "@n1.2  press cross 120"); CHECK_EQ(calls[CMD_PRESS], 2);   /* extra spaces after the id are not payload */
  run(&a, "@n1.3 state"); run(&a, "@n1.3 state"); CHECK_EQ(calls[CMD_STATE], 3);   /* read-only: not recorded */
  run(&a, "@n1.4 screenshot"); run(&a, "@n1.4 screenshot"); CHECK_EQ(calls[CMD_SCREENSHOT], 2);
  run(&a, "@n9.5 press cross"); CHECK(!strncmp(last_line(), "ERR E_UNKNOWN_CLIENT", 20)); CHECK_EQ(calls[CMD_PRESS], 2);
  run(&a, "press cross"); run(&a, "press cross"); CHECK_EQ(calls[CMD_PRESS], 4);   /* no id: 0.3.0 semantics */
  run(&a, "@n1.7 pair k1 all"); run(&a, "@n1.7 pair k1 all"); CHECK_EQ(calls[CMD_PAIR], 2);   /* secrets never replayed */
  /* replays belong to the principal (key id + scopes): an "own acquire" reply carries the token, and
   * sub-command scope checks (update commit: maint) ran for the requester only */
  Sess k1, k1b, k2, an, ob;
  sess(&k1, SC_OBSERVE | SC_CONTROL); k1.authed = 1; strcpy(k1.key_id, "k1");
  sess(&k1b, SC_OBSERVE | SC_CONTROL); k1b.authed = 1; strcpy(k1b.key_id, "k1");   /* same key, new connection */
  sess(&k2, SC_OBSERVE | SC_CONTROL); k2.authed = 1; strcpy(k2.key_id, "k2");
  sess(&an, SC_OBSERVE | SC_CONTROL);                                                 /* anonymous, same scopes */
  sess(&ob, SC_OBSERVE);
  char pinfo[RT_REPLY];
  int own0 = calls[CMD_OWN];
  run(&k1, "@p1.1 own acquire ci"); CHECK_EQ(calls[CMD_OWN], own0 + 1);
  char first[64]; strcpy(first, last_line());
  run(&k1b, "@p1.1 own acquire ci"); CHECK_STR(last_line(), first); CHECK_EQ(calls[CMD_OWN], own0 + 1);   /* replayed */
  run(&k2, "@p1.1 own acquire ci"); CHECK(!strncmp(last_line(), "ERR E_ID_OTHER", 14));
  run(&an, "@p1.1 own acquire ci"); CHECK(!strncmp(last_line(), "ERR E_ID_OTHER", 14));
  run(&ob, "@p1.1 own acquire ci"); CHECK(!strncmp(last_line(), "ERR E_ID_OTHER", 14));
  CHECK_EQ(calls[CMD_OWN], own0 + 1);
  CHECK_EQ(rt_status(&rt, "p1", 1, sess_principal(&ob), pinfo, sizeof(pinfo)), RT_S_OTHER);
  CHECK_EQ(rt_status(&rt, "p1", 1, sess_principal(&k1b), pinfo, sizeof(pinfo)), RT_S_DONE); CHECK_STR(pinfo, first);
  Sess mt; sess(&mt, SC_ALL); mt.authed = 1; strcpy(mt.key_id, "k1");
  int up0 = calls[CMD_UPDATE];
  run(&mt, "@p2.1 update commit"); CHECK_EQ(calls[CMD_UPDATE], up0 + 1);
  run(&ob, "@p2.1 update commit"); CHECK(!strncmp(last_line(), "ERR E_ID_OTHER", 14));   /* same id, observe only */
  run(&k1, "@p2.1 update commit"); CHECK(!strncmp(last_line(), "ERR E_ID_OTHER", 14));   /* same key, fewer scopes */
  CHECK_EQ(calls[CMD_UPDATE], up0 + 1);
  CHECK(sess_principal(&k1) == sess_principal(&k1b)); CHECK(sess_principal(&k1) != sess_principal(&an));
  /* a handler that forgets to reply still produces exactly one line */
  cmd_fn saved = FNS[CMD_LOG]; FNS[CMD_LOG] = h_silent;
  run(&a, "log x"); CHECK(!strncmp(last_line(), "ERR E_INTERNAL", 14));
  FNS[CMD_LOG] = saved;
  /* ownership: held by session b's token -> a's global mutations are refused before the handler */
  char info[200]; JBuf j; jb_init(&j, info, sizeof(info));
  CHECK_EQ(own_acquire(&own, now_val, "runner-b", 60, "0123456789abcdef0123456789abcdef", &j), OWN_OK);
  strcpy(b.own_token, "0123456789abcdef0123456789abcdef");
  int before = calls[CMD_PRESS];
  run(&a, "press cross"); CHECK(!strncmp(last_line(), "ERR E_OWNED {\"held\":true,\"holder\":\"runner-b\"", 44));
  run(&a, "@n1.6 reboot"); CHECK_EQ(calls[CMD_REBOOT], 0);
  CHECK_EQ(rt_status(&rt, "n1", 6, sess_principal(&a), info, sizeof(info)), RT_S_NEVER);   /* refused requests are not recorded */
  run(&a, "state"); run(&a, "screen hold 60"); CHECK_EQ(calls[CMD_STATE], 4); CHECK_EQ(calls[CMD_SCREEN], 1);
  run(&b, "press cross"); CHECK_EQ(calls[CMD_PRESS], before + 1);
  now_val += 61000000ULL;                                              /* ownership lapses */
  run(&a, "press cross"); CHECK_EQ(calls[CMD_PRESS], before + 2);
  /* quit closes */
  CHECK_EQ(run(&a, "quit"), -1);
  dispatch_bad_line(&a, LINE_TOO_LONG); CHECK(!strncmp(last_line(), "ERR E_LINE_TOO_LONG", 19));
  DONE();
}

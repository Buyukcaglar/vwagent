#include "dispatch.h"
#include "proto.h"

/* name, minimum scope, flags. Handlers with sub-commands add their own checks (sess_need_scope/global). */
const CmdSpec CMD_SPECS[CMD_COUNT] = {
  [CMD_HELLO]      = {"hello", SC_OBSERVE, F_PREAUTH},
  [CMD_AUTH]       = {"auth", SC_OBSERVE, F_PREAUTH},
  [CMD_PING]       = {"ping", SC_OBSERVE, F_PREAUTH},
  [CMD_HELP]       = {"help", SC_OBSERVE, F_PREAUTH},
  [CMD_QUIT]       = {"quit", SC_OBSERVE, F_PREAUTH},
  [CMD_STATE]      = {"state", SC_OBSERVE, 0},
  [CMD_STATS]      = {"stats", SC_OBSERVE, 0},
  [CMD_CAPS]       = {"caps", SC_OBSERVE, 0},
  [CMD_DIAG]       = {"diag", SC_OBSERVE, 0},
  [CMD_TOUCHDIAG]  = {"touchdiag", SC_OBSERVE, 0},
  [CMD_SCREENSHOT] = {"screenshot", SC_OBSERVE, F_BINARY},
  [CMD_CAPTURE]    = {"capture", SC_OBSERVE, F_BINARY},
  [CMD_TOUCHREC]   = {"touchrec", SC_CONTROL, F_BINARY},
  [CMD_REQ]        = {"req", SC_OBSERVE, 0},
  [CMD_OWN]        = {"own", SC_OBSERVE, F_MUT},                 /* acquire/renew/release: control, break: maint */
  [CMD_SCREEN]     = {"screen", SC_CONTROL, F_MUT},              /* off: global */
  [CMD_KEEPAWAKE]  = {"keepawake", SC_OBSERVE, F_MUT},           /* set: control; 0 force: maint + global */
  [CMD_LAUNCH]     = {"launch", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_CLOSE]      = {"close", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_URI]        = {"uri", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_PRESS]      = {"press", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_HOLD]       = {"hold", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_RELEASE]    = {"release", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_TOUCH]      = {"touch", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_SWIPE]      = {"swipe", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_REBOOT]     = {"reboot", SC_CONTROL, F_MUT | F_GLOBAL},
  [CMD_DISABLE]    = {"disable", SC_MAINT, F_MUT | F_GLOBAL},
  [CMD_ENABLE]     = {"enable", SC_MAINT, F_MUT | F_GLOBAL},
  [CMD_LOG]        = {"log", SC_CONTROL, F_MUT},
  [CMD_MEASURE]    = {"measure", SC_OBSERVE, F_MUT},             /* on/off: control + global */
  [CMD_UPDATE]     = {"update", SC_OBSERVE, F_MUT},              /* stage/commit/rollback: maint + global */
  [CMD_PAIR]       = {"pair", SC_MAINT, F_MUT | F_GLOBAL | F_NOREC},
  [CMD_KEYS]       = {"keys", SC_MAINT, 0},
  [CMD_REVOKE]     = {"revoke", SC_MAINT, F_MUT | F_GLOBAL},
  [CMD_AUTHMODE]   = {"authmode", SC_OBSERVE, F_MUT},            /* set: maint + global + authenticated */
  [CMD_FBDIAG]     = {"fbdiag", SC_OBSERVE, 0},
};

int sess_reply(Sess *s, const char *fmt, ...) {
  char b[SESS_REPLY];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(b, sizeof(b) - 1, fmt, ap);
  va_end(ap);
  if (n < 0) n = 0;
  if (n > (int)sizeof(b) - 2) n = (int)sizeof(b) - 2;   /* callers keep replies short; JSON goes via JBuf */
  memcpy(s->reply, b, n);
  s->reply[n] = 0;
  s->replied = 1;
  b[n++] = '\n';
  s->bytes_out += (uint64_t)n;
  return s->send(s, b, n);
}

int sess_send_raw(Sess *s, const void *buf, int len) {
  s->bytes_out += (uint64_t)len;
  return s->send(s, buf, len);
}

uint64_t sess_principal(const Sess *s) {
  char b[48];
  int n = snprintf(b, sizeof(b), "%s|%u", s->authed ? s->key_id : "", (unsigned)s->scopes);
  if (n < 0) n = 0;
  if (n > (int)sizeof(b) - 1) n = (int)sizeof(b) - 1;
  return fnv1a64(b, (size_t)n);
}

int sess_need_scope(Sess *s, uint32_t scope) {
  if ((s->scopes & scope) == scope) return 1;
  char need[40];
  scopes_str(scope, need, sizeof(need));
  sess_reply(s, "ERR E_SCOPE needs %s%s", need, s->authed ? "" : " (authenticate: hello, auth)");
  return 0;
}

int sess_need_global(Sess *s, DispatchCtx *d) {
  if (!d) d = (DispatchCtx *)s->dctx;
  char info[160];
  JBuf j;
  jb_init(&j, info, sizeof(info));
  if (own_check(d->own, d->now(), s->own_token, &j)) return 1;
  sess_reply(s, "ERR E_OWNED %s", j.overflow ? "{}" : info);
  return 0;
}

void dispatch_bad_line(Sess *s, int code) {
  if (code == -2) sess_reply(s, "ERR E_LINE_TOO_LONG line discarded (limit 1023 bytes)");
  else sess_reply(s, "ERR E_BAD_LINE line with a NUL byte discarded");
}

int dispatch_line(Sess *s, DispatchCtx *d, char *line, cmd_fn const *fns) {
  s->dctx = d;
  s->replied = 0;
  s->reply[0] = 0;
  s->cmds++;
  char nonce[RT_NONCE];
  uint32_t seq = 0;
  int has_id = 0;
  if (line[0] == '@') {
    char *sp = strchr(line, ' ');
    if (sp) *sp = 0;
    if (rt_parse_id(line + 1, nonce, &seq) < 0) { sess_reply(s, "ERR E_BAD_ID request id must be @<nonce>.<seq>"); return 0; }
    has_id = 1;
    line = sp ? sp + 1 : line + strlen(line);
    while (*line == ' ') line++;
  }
  char *body = line;                 /* the command text the id is bound to */
  char *arg = strchr(line, ' ');
  char name[16];
  int nl = arg ? (int)(arg - line) : (int)strlen(line);
  if (!nl) { sess_reply(s, "ERR E_EMPTY empty command"); return 0; }
  if (nl >= (int)sizeof(name)) { sess_reply(s, "ERR unknown command"); return 0; }
  memcpy(name, line, nl);
  name[nl] = 0;
  if (arg) { arg++; while (*arg == ' ') arg++; } else arg = "";
  int c;
  for (c = 0; c < CMD_COUNT; c++)
    if (!strcmp(name, CMD_SPECS[c].name)) break;
  if (c == CMD_COUNT) { sess_reply(s, "ERR unknown command '%s'", name); return 0; }
  const CmdSpec *sp = &CMD_SPECS[c];
  if (!(sp->flags & F_PREAUTH) && !sess_need_scope(s, sp->scope)) return 0;
  if ((sp->flags & F_GLOBAL) && !sess_need_global(s, d)) return 0;
  int record = has_id && (sp->flags & F_MUT) && !(sp->flags & (F_BINARY | F_NOREC));
  if (record) {
    char stored[RT_REPLY];
    int r = rt_begin(d->rt, nonce, seq, fnv1a64(body, strlen(body)), sess_principal(s), stored, sizeof(stored));
    switch (r) {
      case RT_REPLAY: sess_reply(s, "%s", stored); return 0;
      case RT_IN_PROGRESS: sess_reply(s, "ERR E_IN_PROGRESS request %s.%u is still running", nonce, (unsigned)seq); return 0;
      case RT_REUSE: sess_reply(s, "ERR E_ID_REUSE request %s.%u was used for a different command", nonce, (unsigned)seq); return 0;
      case RT_EVICTED: sess_reply(s, "ERR E_EVICTED request %s.%u is no longer known: outcome unknown", nonce, (unsigned)seq); return 0;
      case RT_UNKNOWN_CLIENT: sess_reply(s, "ERR E_UNKNOWN_CLIENT %s is not known (agent restarted?): outcome of earlier attempts unknown", nonce); return 0;
      case RT_FULL: sess_reply(s, "ERR E_BUSY too many requests running"); return 0;
      case RT_OTHER: sess_reply(s, "ERR E_ID_OTHER request %s.%u belongs to another key or scope set", nonce, (unsigned)seq); return 0;
    }
  }
  /* the handler may modify arg in place; body is not used after this point */
  fns[c](s, arg);
  if (!s->replied) sess_reply(s, "ERR E_INTERNAL no reply");
  if (record) rt_finish(d->rt, nonce, seq, s->reply);
  return s->quit ? -1 : 0;
}

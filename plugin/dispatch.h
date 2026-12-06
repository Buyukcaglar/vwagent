/* Command dispatch policy for the command server: request ids, scopes, ownership and deduplication are
 * applied here, before any handler runs. Pure: the host tests run it with the real command table and fake
 * handlers (tests/c/test_dispatch.c), so "an invalid or refused request has no side effect" is tested on
 * the actual policy. */
#ifndef VWA_DISPATCH_H
#define VWA_DISPATCH_H
#include "pure.h"
#include "reqtab.h"
#include "owner.h"
#include "auth.h"

/* command flags */
#define F_MUT     1   /* changes state: recorded for deduplication when sent with an id */
#define F_GLOBAL  2   /* global mutation: refused while another session holds the ownership */
#define F_BINARY  4   /* reply can carry a payload: never recorded (read-only or explicitly non-replayable) */
#define F_PREAUTH 8   /* allowed whatever the session's scopes (hello, auth, ping, help, quit) */
#define F_NOREC   16  /* never recorded for replay (the reply carries a secret) */

enum {
  CMD_HELLO, CMD_AUTH, CMD_PING, CMD_HELP, CMD_QUIT, CMD_STATE, CMD_STATS, CMD_CAPS, CMD_DIAG, CMD_TOUCHDIAG,
  CMD_SCREENSHOT, CMD_CAPTURE, CMD_TOUCHREC, CMD_REQ, CMD_OWN, CMD_SCREEN, CMD_KEEPAWAKE, CMD_LAUNCH, CMD_CLOSE,
  CMD_URI, CMD_PRESS, CMD_HOLD, CMD_RELEASE, CMD_TOUCH, CMD_SWIPE, CMD_REBOOT, CMD_DISABLE, CMD_ENABLE, CMD_LOG,
  CMD_MEASURE, CMD_UPDATE, CMD_PAIR, CMD_KEYS, CMD_REVOKE, CMD_AUTHMODE, CMD_FBDIAG, CMD_COUNT
};

typedef struct { const char *name; uint32_t scope; uint32_t flags; } CmdSpec;
extern const CmdSpec CMD_SPECS[CMD_COUNT];

#define SESS_REPLY 512
typedef struct Sess Sess;
struct Sess {
  int sock;
  int (*send)(Sess *s, const void *buf, int len);     /* all bytes or <0 */
  void *ctx;
  void *dctx;                      /* DispatchCtx of the current command */
  uint32_t scopes;                 /* granted: anon scopes, or the authenticated key's */
  int authed;
  char key_id[16];
  char snonce[33];                 /* challenge of this session (from "hello") */
  char own_token[OWN_TOKEN];       /* ownership token presented in this session */
  char reply[SESS_REPLY];          /* last reply line (for deduplication) */
  int replied;
  int quit;
  uint32_t cmds;
  uint64_t bytes_out;
};

typedef void (*cmd_fn)(Sess *s, char *arg);

typedef struct {
  ReqTab *rt;
  Owner *own;
  AuthStore *auth;
  uint64_t (*now)(void);
} DispatchCtx;

/* reply helpers: one line, "\n" added; the copy is kept in s->reply */
int sess_reply(Sess *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int sess_send_raw(Sess *s, const void *buf, int len);   /* payload bytes after an "OK <n> ..." header */
/* for handlers with sub-commands: 1 if allowed, otherwise the ERR is sent and 0 returned */
int sess_need_scope(Sess *s, uint32_t scope);
int sess_need_global(Sess *s, DispatchCtx *d);

/* The principal a recorded request belongs to: the authenticated key id (or "anonymous") and the scopes
 * held. Only the same principal gets a stored reply back (replay, "req"): it carries the requester's data
 * (an "own acquire" token) and passed sub-command scope checks made for the requester's scopes. */
uint64_t sess_principal(const Sess *s);

/* Handles one received line (without its delimiter). Returns 0, or -1 once the session should close. */
int dispatch_line(Sess *s, DispatchCtx *d, char *line, cmd_fn const *fns);
/* For framing errors from line_read. */
void dispatch_bad_line(Sess *s, int code);

#endif

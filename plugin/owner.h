/* Exclusive run/control ownership (WP4). Pure: host-tested in tests/c.
 *
 * One controller at a time may hold the console. While it is held, global mutations (input, launch,
 * close, uri, reboot, screen off, keepawake 0, disable/enable, update, auth changes, measurement mode) from
 * any session that has not presented the owner token are refused with E_OWNED. Read-only commands and screen
 * leases stay open to everyone. When nobody holds it, mutations are allowed (0.3.0 behaviour), so existing
 * clients keep working until a controller takes ownership.
 *
 * Acquire: "own acquire <holder> [ttl_s]" -> token (ttl 5..600 s, default 60). Renew with the token before
 * the ttl runs out; a lapsed ownership is simply free again (expiry is checked lazily, nothing to clean up).
 * Release/cancel: "own release <token>". Operator recovery: "own break" (maintenance scope) drops it
 * whatever the token; a reboot clears it too (RAM only). */
#ifndef VWA_OWNER_H
#define VWA_OWNER_H
#include "pure.h"
#include "proto.h"

#define OWN_TOKEN   33     /* 32 hex chars */
#define OWN_HOLDER  33
#define OWN_TTL_MIN 5
#define OWN_TTL_MAX 600
#define OWN_TTL_DEF 60

enum { OWN_OK = 0, OWN_E_HELD = -1, OWN_E_NOT_OWNER = -2, OWN_E_ARGS = -3 };

typedef struct {
  vwa_mutex_t m;
  char token[OWN_TOKEN], holder[OWN_HOLDER];
  uint64_t until, since;
  uint32_t gen;
  uint32_t acquired, renewed, released, expired, broken, refused;
} Owner;

void own_init(Owner *o);
/* new_token: 32 hex chars from a random source (the caller's). On OWN_E_HELD, info describes the holder. */
int own_acquire(Owner *o, uint64_t now, const char *holder, uint32_t ttl_s, const char *new_token, JBuf *info);
int own_renew(Owner *o, uint64_t now, const char *token, uint32_t ttl_s);
int own_release(Owner *o, uint64_t now, const char *token);
/* operator recovery: 1 if an ownership was dropped (its holder copied to prev) */
int own_break(Owner *o, uint64_t now, char *prev, int cap);
/* 1 if a global mutation is allowed for a session presenting `token` (NULL/"" = none); 0 refused and info
 * filled with the holder. */
int own_check(Owner *o, uint64_t now, const char *token, JBuf *info);
void own_status(Owner *o, uint64_t now, JBuf *j);

#endif

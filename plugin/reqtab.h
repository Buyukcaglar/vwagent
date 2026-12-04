/* Request identity and bounded deduplication (WP4). Pure: host-tested in tests/c.
 *
 * A client prefixes a command line with "@<nonce>.<seq> ". nonce: 1-23 chars [A-Za-z0-9_-], fresh for each
 * client instance (vwa.py: random per Agent); seq: 1, 2, 3, ... increasing per nonce (gaps allowed).
 * Only mutating commands are recorded. Retention: the last RT_ENTRIES requests and RT_CLIENTS nonces of this
 * agent run, in RAM: nothing survives an agent restart (reboot), and the boot id in "hello" tells clients
 * when that happened.
 *
 * rt_begin outcomes:
 *   RT_EXECUTE        new request: run it, then rt_finish with its reply line
 *   RT_REPLAY         seen and finished: the stored reply is returned, the command is NOT run again
 *   RT_IN_PROGRESS    seen and still running (another session): poll "req <id>"
 *   RT_REUSE          seen with a different command text: refused
 *   RT_EVICTED        seq <= the highest seq seen for this nonce but no longer stored: refused, the outcome
 *                     of the earlier attempt is unknown to the agent
 *   RT_UNKNOWN_CLIENT the nonce is not known and seq != 1: the agent restarted (or forgot the client); the
 *                     outcome of any earlier attempt is unknown. A client starts a new nonce for new requests.
 *   RT_FULL           every entry is running: refused, nothing run
 *   RT_OTHER          seen, but recorded for another principal (key id + scopes, see dispatch.c): refused.
 *                     A stored reply can carry what only its requester may see (an ownership token) and the
 *                     sub-command scope checks ran for that requester only.
 * The one case the table cannot catch: a request whose entry AND client were both evicted (RT_ENTRIES newer
 * mutating requests and RT_CLIENTS newer clients in between) and that is retried with seq 1. */
#ifndef VWA_REQTAB_H
#define VWA_REQTAB_H
#include "pure.h"

#define RT_CLIENTS 16
#define RT_ENTRIES 64
#define RT_REPLY   240
#define RT_NONCE   24

enum { RT_EXECUTE = 0, RT_REPLAY, RT_IN_PROGRESS, RT_REUSE, RT_EVICTED, RT_UNKNOWN_CLIENT, RT_FULL, RT_OTHER };
enum { RT_S_DONE = 0, RT_S_RUNNING, RT_S_NEVER, RT_S_EVICTED, RT_S_UNKNOWN_CLIENT, RT_S_OTHER };

typedef struct {
  vwa_mutex_t m;
  struct { char nonce[RT_NONCE]; uint32_t high, used; int inuse; } c[RT_CLIENTS];
  struct { char nonce[RT_NONCE]; uint32_t seq, used; uint64_t hash, who; int state; char reply[RT_REPLY]; } e[RT_ENTRIES];
  uint32_t tick;
  uint32_t executed, replayed, in_progress, reused, evicted, unknown_client, full, entries_dropped, clients_dropped,
           other;
} ReqTab;

void rt_init(ReqTab *t);
/* "<nonce>.<seq>" -> 0, or -1 if malformed */
int rt_parse_id(const char *s, char *nonce, uint32_t *seq);
/* who: the requester's principal; a recorded request is replayed (or reported by rt_status) only to it */
int rt_begin(ReqTab *t, const char *nonce, uint32_t seq, uint64_t hash, uint64_t who, char *reply, int cap);
void rt_finish(ReqTab *t, const char *nonce, uint32_t seq, const char *reply);
/* status lookup for "req <id>"; RT_S_DONE copies the reply. A request recorded for another principal is
 * RT_S_OTHER (no reply). */
int rt_status(ReqTab *t, const char *nonce, uint32_t seq, uint64_t who, char *reply, int cap);
const char *rt_status_str(int s);

#endif

#ifndef VWA_AGENT_H
#define VWA_AGENT_H
#include <psp2/types.h>
#include "pure.h"
#include "lease.h"
#include "reqtab.h"
#include "owner.h"
#include "auth.h"
#include "dispatch.h"
#include "../common/vwagent.h"

int ftp_server(SceSize args, void *argp);
int ftp_sessions(void);
int cmd_server(SceSize args, void *argp);
int cmd_sessions(void);

/* Startup health: "healthy" (and the reset of the start counter) needs the network initialised, both
 * listeners bound and listening, and every thread started. */
typedef struct {
  int net_ret;                    /* net_start: 0 ok, <0 error */
  volatile int ftp_listening, cmd_listening;
  volatile int ftp_listen_err, cmd_listen_err;
  int threads_ok;
  volatile int healthy;
  volatile int ready;             /* all shared state initialised (servers may run) */
} Health;

/* Counters for overhead measurements (WP6): reset only at boot. */
typedef struct {
  vwa_mutex_t m;                  /* guards the 64-bit fields */
  uint64_t cmd_bytes_in, cmd_bytes_out, ftp_bytes_in, ftp_bytes_out;
  uint64_t ftp_control_in, ftp_control_out, ftp_payload_in, ftp_payload_out, ftp_listing_out;
  uint64_t ftp_hashed_bytes, ftp_published_bytes, ftp_resumed_bytes, ftp_publishes;
  uint64_t ftp_stor_us, ftp_hash_us, ftp_publish_us;  /* elapsed time summed over all workers and attempts */
  uint64_t clocks_cmd_sessions, clocks_ftp_sessions;   /* CPU time of finished session threads (us) */
  uint32_t cmd_sessions_total, cmd_lines, cmd_refused_sessions;
  uint32_t ftp_sessions_total, ftp_cmds, ftp_refused_sessions;
  uint32_t awake_ticks, touch_sweeps;
  int32_t net_state;                       /* last sceNetCtlInetGetState (3 = connected), or the error */
  uint32_t net_drops, net_wakes, tick_gaps; /* Wi-Fi losses, display-on wakes for them, late keep-awake ticks */
  SceUID thid_awake, thid_ftp, thid_cmd, thid_main;
} Stats;

extern Lease g_lease;
extern Keepawake g_keep;
extern ReqTab g_rt;
extern Owner g_own;
extern AuthStore g_auth;
extern AuthStore g_auth_scratch;   /* working copy for auth_change, initialised once with g_auth */
extern Health g_health;
extern Stats g_stats;
extern VwaKInfo g_kinfo;
extern char g_boot_id[17];
extern int g_allow_unvalidated;   /* ux0:data/vwagent/allow_unvalidated existed at start */
extern int g_auth_state;          /* 0 legacy default (no store), 1 loaded, -1 unreadable/malformed: failed closed,
                                    -2 ux0:data/vwagent not readable (card missing?): failed closed to observe */

int agent_kernel_ok(void);
void agent_touch(void);                            /* client activity (screen lease) */
int agent_random_hex(char *out, int nbytes);       /* 2*nbytes hex chars + NUL; 0 ok */
uint64_t agent_now(void);
void stats_add(uint64_t *field, uint64_t v);
uint64_t thread_clocks(SceUID thid);               /* CPU time of a thread in us, 0 if unknown */
/* Persist the auth store text (then load it into g_auth). 0 ok, <0 nothing changed. */
int auth_store_commit(const char *text, int len);

#define AUTH_DIR   "ux0:data/vwagent/auth"
#define AUTH_FILE  AUTH_DIR "/keys.txt"

#endif

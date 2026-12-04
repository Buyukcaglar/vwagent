/* Screen-on lease (power policy, see README "Power policy"). Pure: host-tested in tests/c.
 * The 64-bit deadline is read and written only under the mutex (the Vita is 32-bit: a plain 64-bit access
 * is two loads/stores and can tear). Leases only extend: no caller can shorten another's. */
#ifndef VWA_LEASE_H
#define VWA_LEASE_H
#include "pure.h"

#define LEASE_LEGACY_S   600    /* "keepawake 2" (0.2.x clients) */
#define LEASE_ACTIVITY_S 120    /* any command while a lease runs extends it to at least this */
#define LEASE_MAX_S      3600

typedef struct {
  vwa_mutex_t m;
  uint64_t until;        /* microsecond deadline, 0 = none */
  uint32_t extends, activity_extends;
} Lease;

void lease_init(Lease *l);
/* Extend to at least now + seconds (clamped to 0..LEASE_MAX_S). Returns seconds left afterwards. */
uint32_t lease_hold(Lease *l, uint64_t now, int64_t seconds);
/* Client activity: if a lease runs and ends sooner than now + LEASE_ACTIVITY_S, extend it to that. */
void lease_activity(Lease *l, uint64_t now);
int lease_active(Lease *l, uint64_t now);
uint32_t lease_left_s(Lease *l, uint64_t now);

/* Base power mode: 1 = no auto-suspend (default at every boot), 0 = normal power management (needs force,
 * never saved). keepawake 2 is a legacy alias for a LEASE_LEGACY_S lease. */
typedef struct { int mode; } Keepawake;
/* 0 ok, -1 refused (0 without force), -2 unknown mode */
int keepawake_set(Keepawake *k, Lease *l, uint64_t now, int mode, int force);

#endif

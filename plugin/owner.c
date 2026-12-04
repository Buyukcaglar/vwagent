#include "owner.h"

void own_init(Owner *o) {
  vwa_mutex_init(&o->m, "vwa_owner");
  o->token[0] = o->holder[0] = 0;
  o->until = o->since = 0;
  o->gen = 0;
  o->acquired = o->renewed = o->released = o->expired = o->broken = o->refused = 0;
}

static int teq(const char *a, const char *b) {   /* constant time for equal-length tokens */
  if (!a || !b) return 0;
  size_t n = strlen(a);
  if (n != strlen(b) || !n) return 0;
  unsigned char d = 0;
  for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
  return d == 0;
}

/* lazily drop a lapsed ownership; called with the lock held */
static int held_locked(Owner *o, uint64_t now) {
  if (!o->token[0]) return 0;
  if (now >= o->until) { o->token[0] = 0; o->holder[0] = 0; o->expired++; return 0; }
  return 1;
}

static void describe_locked(Owner *o, uint64_t now, JBuf *j) {
  if (!j) return;
  if (!held_locked(o, now)) { jb_add(j, "{\"held\":false,\"gen\":%u}", (unsigned)o->gen); return; }
  jb_add(j, "{\"held\":true,\"holder\":");
  jb_str(j, o->holder);
  jb_add(j, ",\"left_s\":%u,\"age_s\":%u,\"gen\":%u}", (unsigned)((o->until - now + 999999) / 1000000),
         (unsigned)((now - o->since) / 1000000), (unsigned)o->gen);
}

static uint32_t clamp_ttl(uint32_t ttl) {
  if (!ttl) return OWN_TTL_DEF;
  return ttl < OWN_TTL_MIN ? OWN_TTL_MIN : ttl > OWN_TTL_MAX ? OWN_TTL_MAX : ttl;
}

int own_acquire(Owner *o, uint64_t now, const char *holder, uint32_t ttl_s, const char *new_token, JBuf *info) {
  if (!holder || !*holder || strlen(holder) >= OWN_HOLDER || !new_token || strlen(new_token) != OWN_TOKEN - 1) return OWN_E_ARGS;
  vwa_lock(&o->m);
  int r;
  if (held_locked(o, now)) { o->refused++; describe_locked(o, now, info); r = OWN_E_HELD; }
  else {
    memcpy(o->token, new_token, OWN_TOKEN);
    memcpy(o->holder, holder, strlen(holder) + 1);
    o->since = now;
    o->until = now + (uint64_t)clamp_ttl(ttl_s) * 1000000ULL;
    o->gen++;
    o->acquired++;
    r = OWN_OK;
  }
  vwa_unlock(&o->m);
  return r;
}

int own_renew(Owner *o, uint64_t now, const char *token, uint32_t ttl_s) {
  vwa_lock(&o->m);
  int r = OWN_E_NOT_OWNER;
  if (held_locked(o, now) && teq(o->token, token)) {
    o->until = now + (uint64_t)clamp_ttl(ttl_s) * 1000000ULL;
    o->renewed++;
    r = OWN_OK;
  }
  vwa_unlock(&o->m);
  return r;
}

int own_release(Owner *o, uint64_t now, const char *token) {
  vwa_lock(&o->m);
  int r = OWN_E_NOT_OWNER;
  if (held_locked(o, now) && teq(o->token, token)) {
    o->token[0] = o->holder[0] = 0;
    o->released++;
    r = OWN_OK;
  }
  vwa_unlock(&o->m);
  return r;
}

int own_break(Owner *o, uint64_t now, char *prev, int cap) {
  vwa_lock(&o->m);
  int r = 0;
  if (prev && cap > 0) prev[0] = 0;
  if (held_locked(o, now)) {
    if (prev && cap > 0) {
      size_t n = strlen(o->holder);
      if ((int)n > cap - 1) n = cap - 1;
      memcpy(prev, o->holder, n);
      prev[n] = 0;
    }
    o->token[0] = o->holder[0] = 0;
    o->broken++;
    r = 1;
  }
  vwa_unlock(&o->m);
  return r;
}

int own_check(Owner *o, uint64_t now, const char *token, JBuf *info) {
  vwa_lock(&o->m);
  int ok = !held_locked(o, now) || teq(o->token, token);
  if (!ok) { o->refused++; describe_locked(o, now, info); }
  vwa_unlock(&o->m);
  return ok;
}

void own_status(Owner *o, uint64_t now, JBuf *j) {
  vwa_lock(&o->m);
  describe_locked(o, now, j);
  vwa_unlock(&o->m);
}

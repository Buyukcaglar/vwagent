/* Exercise the production session, file and socket loops against a private directory, with
 * deterministic data-channel, card, and rename failures. No listener or device is involved. */
#include "t.h"
#include <errno.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <ctype.h>
#include "../../plugin/ftp.c"

Stats g_stats;
Health g_health;
Owner g_own;
AuthStore g_auth;
static _Thread_local char replies[8192];
static const char *commands, *input;
static const char *drop_reply;
static int lose_byte, accept_error, recv_error, write_limit, write_error, fail_close, fail_rename, renames;
static int dir_index, dir_error, send_budget = -1, sends;
static char output[65536];
static int outlen;
static _Thread_local uint64_t tick;
static void (*after_open)(void), (*after_first_rename)(void);
static int truncate_after_stat;

void str_copy(char *dst, const char *src, size_t cap) { snprintf(dst, cap, "%s", src); }
void str_upper(char *s) { for (; *s; s++) *s = toupper((unsigned char)*s); }
int parse_u64_strict(const char *s, unsigned long long *n) { return sscanf(s, "%llu", n) == 1 ? 0 : -1; }
unsigned long long now_us(void) { return tick; }
void alog(const char *fmt, ...) {}
void sock_timeout(int s, int sec) {}
void stats_add(uint64_t *field, uint64_t v) { vwa_lock(&g_stats.m); *field += v; vwa_unlock(&g_stats.m); }
void agent_touch(void) {}
int agent_random_hex(char *out, int n) { return -1; }
uint64_t thread_clocks(SceUID tid) { return 1; }
static void *blocks[2];
void *block_alloc(SceUID *uid, unsigned size) { *uid = blocks[0] ? 1 : 0; return blocks[*uid] = calloc(1, size); }
void block_free(SceUID uid) { free(blocks[uid]); blocks[uid] = NULL; }
int tcp_listen(int port, int backlog, int *err) { abort(); }
int send_fmt(int s, const char *fmt, ...) { abort(); }
SceUID spawn(const char *name, int (*fn)(SceSize, void *), void *arg, int stack) { abort(); }

static int take(const char **s, void *buf, int cap) {
  int n = (int)strlen(*s);
  if (n > cap) n = cap;
  memcpy(buf, *s, n);
  *s += n;
  return n;
}
int net_recv_fn(void *ctx, void *buf, int cap) { return take(&commands, buf, cap); }
int sceNetAccept(int s, SceNetSockaddr *addr, unsigned *len) { return accept_error ? -1 : 3; }
int sceNetRecv(int s, void *buf, int cap, int flags) {
  tick += 13;
  return *input ? take(&input, buf, cap) : recv_error;
}
int sceNetSend(int s, const void *buf, int len, int flags) {
  if (s == 1) {
    if (drop_reply && !strncmp(buf, drop_reply, strlen(drop_reply))) return -1;
    size_t n = strlen(replies);
    if (n + len < sizeof(replies)) { memcpy(replies + n, buf, len); replies[n + len] = 0; }
  } else {
    sends++;
    if (!send_budget) return -1;
    if (send_budget > 0) {
      if (len > send_budget) len = send_budget;
      send_budget -= len;
    }
    if (outlen + len >= (int)sizeof(output)) abort();
    memcpy(output + outlen, buf, len);
    outlen += len;
    output[outlen] = 0;
  }
  return len;
}
int sceIoGetstat(const char *path, SceIoStat *s) {
  struct stat st;
  if (stat(path, &st) < 0) return errno == ENOENT ? (int)ERR_ENOENT : -1;
  memset(s, 0, sizeof(*s));
  s->st_size = st.st_size;
  s->st_mode = st.st_mode;
  return 0;
}
int sceIoGetstatByFd(int fd, SceIoStat *s) {
  struct stat st;
  if (after_open) {
    void (*hook)(void) = after_open;
    after_open = NULL;
    hook();
  }
  if (fstat(fd, &st) < 0) return -1;
  memset(s, 0, sizeof(*s));
  s->st_size = st.st_size;
  s->st_mode = st.st_mode;
  if (truncate_after_stat) s->st_size++;
  return 0;
}
int sceIoRead(int fd, void *buf, int len) {
  tick += 3;
  return read(fd, buf, len);
}
int sceIoWrite(int fd, const void *buf, int len) {
  tick += 5;
  if (write_limit) {
    if (len > write_limit) len = write_limit;
    write_limit = 0;
  } else if (write_error) return write_error == 1 ? 0 : write_error;
  if (lose_byte && len > 0) return write(fd, buf, len - 1) + 1;
  return write(fd, buf, len);
}
int sceIoClose(int fd) { tick += 7; int r = close(fd); return fail_close ? -1 : r; }
int sceIoRename(const char *from, const char *to) {
  tick += 11;
  renames++;
  if (fail_rename & (1 << renames)) return -1;
  int r = rename(from, to);
  if (!r && renames == 1 && after_first_rename) after_first_rename();
  return r;
}
int sceIoDread(int fd, SceIoDirent *entry) {
  if (dir_index == dir_error) return -5;
  if (dir_index == 100) return 0;
  snprintf(entry->d_name, sizeof(entry->d_name), "file%03d", dir_index++);
  return 1;
}

static void reset(void) {
  replies[0] = output[0] = 0;
  input = "";
  drop_reply = NULL;
  after_open = after_first_rename = NULL;
  truncate_after_stat = 0;
  lose_byte = renames = fail_rename = fail_close = accept_error = recv_error = write_limit = write_error = 0;
  sends = outlen = dir_index = 0;
  send_budget = dir_error = -1;
}
static void init(Ftp *f, char *buf) {
  memset(f, 0, sizeof(*f));
  f->scopes = SC_ALL;
  f->ctrl = 1;
  f->pasv = -1;
  f->buf = buf;
  f->buf_size = BUF_SIZE;
  strcpy(f->cwd, "/");
}
static void store(Ftp *f, const char *file, const char *data) {
  replies[0] = 0;
  input = data;
  f->pasv = 2;
  cmd_stor(f, file, 0);
}
static void put(const char *path, const char *data) {
  int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  CHECK(fd >= 0);
  CHECK_EQ(write(fd, data, strlen(data)), strlen(data));
  CHECK_EQ(close(fd), 0);
}
static void expect(const char *path, const char *data) {
  char buf[100] = {0};
  int fd = open(path, O_RDONLY);
  CHECK(fd >= 0);
  CHECK_EQ(read(fd, buf, sizeof(buf) - 1), strlen(data));
  CHECK_STR(buf, data);
  CHECK_EQ(close(fd), 0);
}
#define REPLY(s) CHECK(strstr(replies, s) != NULL)
#define SHA_ABC "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
#define ID "ba7816bf8f01cfea414140de"
#define DEST "ux0:/data/my file"
#define STAGE ID " /" DEST

static void test_raw(Ftp *a) {
  put(DEST, "original");
  reset(); accept_error = 1;
  store(a, DEST, "abc");
  REPLY("425 "); expect(DEST, "original");
  CHECK_EQ(g_stats.ftp_payload_in, 0);
  reset(); recv_error = -3;
  store(a, DEST, "abc");
  REPLY("426 "); expect(DEST, "original");
  CHECK_EQ(g_stats.ftp_payload_in, 3);
  reset(); write_limit = 2; write_error = ERR_ENOSPC;
  store(a, DEST, "abcd");
  REPLY("452 "); expect(DEST, "original");
  CHECK_EQ(g_stats.ftp_payload_in, 5);
  reset(); write_error = 1;
  store(a, DEST, "abc");
  REPLY("451 "); expect(DEST, "original");
  reset(); fail_close = 1;
  store(a, DEST, "abc");
  REPLY("451 "); expect(DEST, "original");
  reset(); lose_byte = 1;
  store(a, DEST, "abc");
  REPLY("451 "); expect(DEST, "original"); CHECK_EQ(renames, 0);
  reset(); fail_rename = 1 << 1;
  store(a, DEST, "abc");
  REPLY("550 "); expect(DEST, "original");
  reset(); fail_rename = 1 << 2;
  store(a, DEST, "abc");
  REPLY("550 "); expect(DEST, "original");
  reset(); write_limit = 1;
  store(a, DEST, "abcdef");
  REPLY("226 "); expect(DEST, "abcdef");
  put(a->pub.tmp, "preserve");
  reset(); store(a, DEST, "abc");
  REPLY("550 "); expect(DEST, "abcdef"); expect(a->pub.tmp, "preserve");
  unlink(a->pub.tmp);
  reset(); drop_reply = "226 ";
  store(a, DEST, "new"); expect(DEST, "new"); expect(a->pub.old, "abcdef");
  unlink(a->pub.old);
  reset(); store(a, DEST, "");
  REPLY("226 "); expect(DEST, "");
}

static void test_staged(Ftp *a, Ftp *b) {
  put(DEST, "original");
  reset(); site_stage(a, STAGE);
  REPLY("250 /ux0:/data/.vwa-"); CHECK(a->staged);
  char tmp[PATH_MAX_]; strcpy(tmp, a->pub.tmp);
  reset(); site_stage(b, "000000000000000000000000 /UX0:data/./MY FILE");
  REPLY("450 "); CHECK(!b->staged);
  reset(); CHECK(!reserve(b, "ux0:/data", NULL, NULL)); REPLY("450 ");
  reset(); store(b, tmp, "x"); REPLY("450 ");
  reset(); store(b, DEST, "x"); REPLY("450 ");
  reset(); site_stage(b, ID " /ux0:/data/other");
  CHECK(b->staged); CHECK(strcmp(tmp, b->pub.tmp)); release(b);
  reset(); write_limit = 2; write_error = ERR_ENOSPC;
  store(a, tmp, "abc");
  REPLY("452 "); expect(tmp, "ab"); expect(DEST, "original");
  release(a);
  reset(); site_stage(b, "000000000000000000000000 /" DEST);
  CHECK(b->staged); CHECK(strcmp(tmp, b->pub.tmp)); release(b);
  reset(); site_stage(a, STAGE); CHECK_STR(tmp, a->pub.tmp);
  a->rest_set = 1; a->rest = 1;
  store(a, tmp, "c"); REPLY("554 "); expect(tmp, "ab");
  a->rest_set = 1; a->rest = 2;
  store(a, tmp, "z"); REPLY("226 "); expect(tmp, "abz");
  CHECK_EQ(g_stats.ftp_resumed_bytes, 2);
  reset(); site_commit(a, SHA_ABC);
  REPLY("554 SHA-256 mismatch"); CHECK(a->staged); expect(DEST, "original");
  reset(); store(a, tmp, "abc"); REPLY("226 ");
  reset(); b->pasv = 2; cmd_retr(b, DEST); REPLY("226 "); CHECK_STR(output, "original");
  reset(); fail_rename = (1 << 2) | (1 << 3); site_commit(a, SHA_ABC);
  REPLY("550 Rename failed; recover"); expect(a->pub.old, "original"); expect(tmp, "abc");
  release(a);
  reset(); site_stage(b, STAGE); REPLY("550 Recover existing backup"); CHECK(!b->staged);
  CHECK_EQ(rename(a->pub.old, DEST), 0);
  reset(); site_stage(a, STAGE);
  uint64_t hashed = g_stats.ftp_hashed_bytes;
  site_commit(a, SHA_ABC);
  REPLY("250 " SHA_ABC); CHECK(!a->staged); expect(DEST, "abc");
  CHECK_EQ(g_stats.ftp_hashed_bytes - hashed, 3);
  CHECK_EQ(g_stats.ftp_publishes, 1); CHECK_EQ(g_stats.ftp_published_bytes, 3);
  CHECK(access(tmp, F_OK) != 0); CHECK(access(a->pub.old, F_OK) != 0);
  reset(); site_stage(a, STAGE); store(a, a->pub.tmp, "abc");
  drop_reply = "250 "; site_commit(a, SHA_ABC); CHECK(!a->staged);
  reset(); site_stage(b, STAGE); CHECK(b->staged); expect(DEST, "abc"); release(b);
  reset(); site_stage(a, ID " /ux0:/data/vwagent/auth/keys.txt"); REPLY("550 "); CHECK(!a->staged);
  reset(); site_stage(a, ID " /ux0:/data/vwagent/x");
  CHECK(a->staged);
  CHECK_EQ(own_acquire(&g_own, 0, "other", 60, "0123456789abcdef0123456789abcdef", NULL), OWN_OK);
  reset(); site_commit(a, SHA_ABC); REPLY("450 E_OWNED");
  release(a);
  CHECK_EQ(own_release(&g_own, 0, "0123456789abcdef0123456789abcdef"), OWN_OK);
  reset(); put("ux0:/data/x.part", "abc"); put("ux0:/data/x.vwaold", "keep");
  site_publish(a, "/ux0:/data/x.part /ux0:/data/x " SHA_ABC);
  REPLY("550 Recover"); expect("ux0:/data/x.vwaold", "keep");
  unlink("ux0:/data/x.vwaold");
  reset(); site_publish(a, "/ux0:/data/x.part /ux0:/data/x " SHA_ABC);
  REPLY("250 Published /ux0:/data/x"); expect("ux0:/data/x", "abc");
  unlink("ux0:/data/x");
}

static void test_phase_times(Ftp *a) {
  /* Scripted microseconds per operation let us assert exact phase boundaries
   * without relying on host scheduler or filesystem timing. */
  uint64_t stor = g_stats.ftp_stor_us, hash = g_stats.ftp_hash_us, pub = g_stats.ftp_publish_us;
  reset(); accept_error = 1;
  store(a, DEST, "abc"); REPLY("425 ");
  CHECK_EQ(g_stats.ftp_stor_us, stor);
  reset(); site_stage(a, STAGE);
  store(a, a->pub.tmp, "abc"); REPLY("226 ");
  CHECK_EQ(g_stats.ftp_stor_us - stor, 2 * 13 + 5 + 7);
  CHECK_EQ(g_stats.ftp_hash_us, hash);
  CHECK_EQ(g_stats.ftp_publish_us, pub);
  reset(); fail_close = 1; site_commit(a, SHA_ABC);
  REPLY("550 "); CHECK(a->staged);
  CHECK_EQ(g_stats.ftp_hash_us - hash, 3 + 7);
  CHECK_EQ(g_stats.ftp_publish_us, pub);
  reset(); fail_rename = 1 << 2;
  site_commit(a, SHA_ABC); REPLY("550 Rename failed"); CHECK(a->staged);
  CHECK_EQ(g_stats.ftp_hash_us - hash, 2 * (3 + 7));
  CHECK_EQ(g_stats.ftp_publish_us - pub, 3 * 11);   /* includes rollback */
  reset(); site_commit(a, SHA_ABC); REPLY("250 " SHA_ABC);
  CHECK_EQ(g_stats.ftp_stor_us - stor, 2 * 13 + 5 + 7);
  CHECK_EQ(g_stats.ftp_hash_us - hash, 3 * (3 + 7));
  CHECK_EQ(g_stats.ftp_publish_us - pub, 5 * 11);
  reset(); cmd_hash(a, DEST, 0, 2); REPLY("213 SHA-256 0-2 ");
  CHECK_EQ(g_stats.ftp_hash_us - hash, 4 * (3 + 7));
  CHECK_EQ(g_stats.ftp_publish_us - pub, 5 * 11);
}

static Ftp *publisher;
static void finish_commit(void) { site_commit(publisher, SHA_ABC); }

static void read_in_rename_gap(void) {
  int ctrl = 1;
  commands = "SIZE /" DEST "\r\nMDTM /" DEST "\r\nRETR /" DEST "\r\nHASH /" DEST "\r\n";
  sessions = 1;
  session(sizeof(ctrl), &ctrl);
  int temporary = 0;
  for (char *p = replies; (p = strstr(p, "450 Replacement in progress")); p++) temporary++;
  CHECK_EQ(temporary, 4);
  CHECK(!strstr(replies, "550 "));
}

static void test_readers(Ftp *a, Ftp *b) {
  put(DEST, "original");
  reset(); site_stage(a, STAGE);
  CHECK(a->staged);
  SceIoStat st;
  CHECK_EQ(read_lookup(a->pub.tmp, &st), (int)ERR_ENOENT);
  store(a, a->pub.tmp, "abc");
  /* The old file stays open while the writer swaps in a shorter version.
   * The restart marker is valid for the opened file only. */
  reset(); publisher = a; after_open = finish_commit; after_first_rename = read_in_rename_gap;
  b->rest = 4; b->rest_set = 1; b->pasv = 2; cmd_retr(b, DEST);
  REPLY("250 " SHA_ABC); REPLY("226 "); CHECK_STR(output, "inal");
  CHECK(!a->staged); CHECK_EQ(renames, 2);
  reset(); b->pasv = 2; cmd_retr(b, DEST);
  REPLY("226 "); CHECK_STR(output, "abc");
  reset(); cmd_hash(b, DEST, 0, 0); REPLY("213 SHA-256 0-3 " SHA_ABC);
  reset(); fail_close = 1; b->pasv = 2; cmd_retr(b, DEST);
  REPLY("451 "); CHECK(!strstr(replies, "226 "));
  reset(); truncate_after_stat = 1; b->pasv = 2; cmd_retr(b, DEST);
  REPLY("451 "); CHECK(!strstr(replies, "226 "));
  reset(); truncate_after_stat = 1; cmd_hash(b, DEST, 0, 0);
  REPLY("550 "); CHECK(!strstr(replies, "213 "));

  /* A new worker can reuse the verified stage after an interrupted rename
   * and successful rollback. The old file remains readable in the meantime. */
  reset(); put(DEST, "before"); site_stage(a, STAGE);
  store(a, a->pub.tmp, "abc");
  reset(); fail_rename = 1 << 2; site_commit(a, SHA_ABC);
  REPLY("550 Rename failed"); release(a); expect(DEST, "before");
  reset(); site_stage(b, STAGE); CHECK(b->staged); expect(b->pub.tmp, "abc");
  site_commit(b, SHA_ABC); REPLY("250 " SHA_ABC); expect(DEST, "abc");
}

static void test_list(Ftp *a) {
  reset(); dir_error = 20; a->pasv = 2; cmd_list(a, "/ux0:/data", 0);
  REPLY("451 "); CHECK(!strstr(replies, "226 "));
  reset(); send_budget = 12; a->pasv = 2; cmd_list(a, "/ux0:/data", 1);
  REPLY("426 "); CHECK_EQ(g_stats.ftp_listing_out, 12);
  reset(); a->pasv = 2; cmd_list(a, "/ux0:/data", 1);
  REPLY("226 "); CHECK_EQ(sends, 1); CHECK_EQ(outlen, 900);
  CHECK_EQ(g_stats.ftp_listing_out, 912);
  CHECK(strstr(output, "file000\r\n") && strstr(output, "file099\r\n"));
  reset(); a->buf_size = 640; a->pasv = 2; cmd_list(a, "/ux0:/data", 0);
  REPLY("226 "); CHECK(sends > 1 && sends < 100);
  CHECK(strstr(output, "file000\r\n") && strstr(output, "file099\r\n"));
  a->buf_size = BUF_SIZE;
  CHECK_EQ(g_stats.ftp_bytes_out, g_stats.ftp_control_out + g_stats.ftp_payload_out + g_stats.ftp_listing_out);
  CHECK_EQ(g_stats.ftp_bytes_in, g_stats.ftp_control_in + g_stats.ftp_payload_in);
}

static void test_paths_and_session(Ftp *a) {
  /* Installer recovery also derives this name without a live session. */
  strcpy(a->pub.dest, "ur0:/tai/vwagent.skprx");
  CHECK(sidecars(a, &a->pub));
  CHECK_STR(a->pub.old, "ur0:/tai/.vwa-c036294c587af44e10cd768d.old");
  for (int n = 245; n <= 246; n++) {
    char path[600] = ID " /ux0:/data/utf8 \xc3\xa9";
    int len = 25 + n;
    memset(path + strlen(path), 'x', len - strlen(path));
    path[len] = 0;
    reset(); site_stage(a, path);
    CHECK(a->staged); CHECK_EQ(strlen(a->pub.dest), n - 1);
    store(a, a->pub.tmp, "abc"); site_commit(a, SHA_ABC); REPLY("250 " SHA_ABC);
    expect(a->pub.dest, "abc"); unlink(a->pub.dest);
  }
  char path[600] = ID " /ux0:/data/";
  memset(path + strlen(path), 'a', 25 + 512 - strlen(path));
  path[25 + 512] = 0;
  reset(); site_stage(a, path); REPLY("501 "); CHECK(!a->staged);
  int ctrl = 1;
  commands = "FEAT\r\nSITE STAGE " STAGE "\r\n";
  size_t before = g_stats.ftp_control_in, len = strlen(commands);
  reset(); sessions = 1; session(sizeof(ctrl), &ctrl);
  REPLY(" SITE STAGE\r\n SITE COMMIT\r\n"); REPLY("250 /ux0:/data/.vwa-");
  CHECK_EQ(g_stats.ftp_control_in - before, len);
  CHECK_EQ(sessions, 0);
  reset(); site_stage(a, STAGE); CHECK(a->staged); release(a);
}

static atomic_int active, collisions, acquisitions;
static void *competitor(void *arg) {
  Ftp f;
  init(&f, NULL);
  for (int i = 0; i < 2000; i++) {
    if (!reserve(&f, arg, NULL, NULL)) continue;
    if (atomic_fetch_add(&active, 1)) atomic_fetch_add(&collisions, 1);
    atomic_fetch_add(&acquisitions, 1);
    atomic_fetch_sub(&active, 1);
    release(&f);
  }
  return NULL;
}

int main(void) {
  char dir[] = "/tmp/vwa-ftp-XXXXXX";
  if (!mkdtemp(dir) || chdir(dir) || mkdir("ux0:", 0700) || mkdir("ux0:/data", 0700)) return 1;
  vwa_mutex_init(&writers_m, "writers");
  vwa_mutex_init(&g_stats.m, "stats");
  own_init(&g_own);
  auth_init(&g_auth);
  static char buf1[BUF_SIZE], buf2[BUF_SIZE];
  Ftp a, b;
  init(&a, buf1); init(&b, buf2);
  test_raw(&a);
  test_staged(&a, &b);
  test_phase_times(&a);
  test_readers(&a, &b);
  test_list(&a);
  test_paths_and_session(&a);
  pthread_t workers[4];
  for (int i = 0; i < 4; i++)
    CHECK_EQ(pthread_create(&workers[i], NULL, competitor, i % 2 ? DEST : "UX0:DATA/My File"), 0);
  for (int i = 0; i < 4; i++) CHECK_EQ(pthread_join(workers[i], NULL), 0);
  CHECK_EQ(collisions, 0); CHECK(acquisitions > 0);
  CHECK_EQ(unlink(DEST), 0); CHECK_EQ(rmdir("ux0:/data"), 0); CHECK_EQ(rmdir("ux0:"), 0);
  CHECK_EQ(chdir("/tmp"), 0); CHECK_EQ(rmdir(dir), 0);
  DONE();
}

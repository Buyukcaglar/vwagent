/*
 * vwagent_ldr.skprx: A/B boot loader for vwagent, installed as ur0:tai/vwagent.skprx (*KERNEL).
 *
 * At boot (before SceShell starts and loads its *main plugins) it reads the update record
 * (common/ldrrec.h), decides which slot to boot, makes ur0:tai/vwagent.suprx a copy of that slot's plugin
 * and loads that slot's kernel module. A pending slot is tried for one boot; if nobody commits it (the host
 * does after checking identity, API and service health), the next boot rolls back to the active slot.
 * A pending slot whose files do not match the record, or whose kernel module fails to load, is rolled back
 * at once. This code does not change during updates, so recovery never depends on the new version.
 *
 * Kept small on purpose: no hooks, no threads, file I/O only on ur0:tai/vwagent/.
 */
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/io/fcntl.h>
#include <psp2kern/io/stat.h>
#include "../common/vwaldr.h"

#define ENTER_SYSCALL(state) do { \
    asm volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(state)); \
    asm volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state << 16) : "memory"); \
  } while (0)
#define EXIT_SYSCALL(state) do { asm volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state) : "memory"); } while (0)

static SceKernelFastMutex mtx;
static unsigned char buf[16 * 1024];
static VwaLdrInfo info;
static LdrRec rec;
static int have_rec;

static void path_of(char *out, char slot, const char *name) {   /* ur0:tai/vwagent/<slot>/<name> */
  const char *d = VWA_LDR_DIR "/";
  int n = 0;
  while (*d) out[n++] = *d++;
  out[n++] = slot;
  out[n++] = '/';
  while (*name) out[n++] = *name++;
  out[n] = 0;
}

/* size and CRC-32 of a file; <0 if it cannot be read */
static int file_sum(const char *path, uint32_t *size, uint32_t *crc) {
  SceUID fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
  if (fd < 0) return fd;
  uint32_t c = 0, n = 0;
  int r;
  while ((r = ksceIoRead(fd, buf, sizeof(buf))) > 0) { c = ldr_crc32_update(c, buf, (uint32_t)r); n += (uint32_t)r; }
  ksceIoClose(fd);
  if (r < 0) return r;
  *size = n;
  *crc = c;
  return 0;
}

static int slot_matches(char slot, const LdrSums *s) {
  char p[64];
  uint32_t sz, c;
  path_of(p, slot, "vwagent.skprx");
  if (file_sum(p, &sz, &c) < 0 || sz != s->ksize || c != s->kcrc) return 0;
  path_of(p, slot, "vwagent.suprx");
  if (file_sum(p, &sz, &c) < 0 || sz != s->usize || c != s->ucrc) return 0;
  return 1;
}

static int slot_exists(char slot) {
  char p[64];
  SceIoStat st;
  path_of(p, slot, "vwagent.skprx");
  if (ksceIoGetstat(p, &st) < 0) return 0;
  path_of(p, slot, "vwagent.suprx");
  return ksceIoGetstat(p, &st) >= 0;
}

static int read_rec(int i, LdrRec *r) {
  char p[48] = VWA_LDR_DIR "/rec0.txt";
  p[sizeof(VWA_LDR_DIR "/rec") - 1] = (char)('0' + i);
  SceUID fd = ksceIoOpen(p, SCE_O_RDONLY, 0);
  if (fd < 0) return -1;
  char t[LDR_REC_MAX];
  int n = ksceIoRead(fd, t, sizeof(t));
  ksceIoClose(fd);
  if (n <= 0 || n >= (int)sizeof(t)) return -1;
  return ldr_parse(t, n, r);
}

/* writes r with seq + 1 into rec<(seq+1) % 2>: the newest valid record is never the one overwritten */
static int write_rec(LdrRec *r) {
  LdrRec w = *r;
  w.seq = r->seq + 1;
  char t[LDR_REC_MAX];
  int n = ldr_format(&w, t, sizeof(t));
  if (n < 0) return -1;
  char p[48] = VWA_LDR_DIR "/rec0.txt";
  p[sizeof(VWA_LDR_DIR "/rec") - 1] = (char)('0' + (w.seq & 1));
  SceUID fd = ksceIoOpen(p, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
  if (fd < 0) return fd;
  int k = ksceIoWrite(fd, t, n);
  int c = ksceIoClose(fd);
  if (k != n) return k < 0 ? k : -1;
  if (c < 0) return c;
  LdrRec back;
  if (read_rec((int)(w.seq & 1), &back) < 0 || back.seq != w.seq) return -2;
  *r = w;
  return 0;
}

/* make ur0:tai/vwagent.suprx a copy of the slot's plugin. 0 equal already, 1 copied, <0 error */
static int sync_plugin(char slot) {
  char src[64];
  uint32_t ssz, sc, dsz, dc;
  path_of(src, slot, "vwagent.suprx");
  int r = file_sum(src, &ssz, &sc);
  if (r < 0) return r;
  if (file_sum(VWA_LDR_UPATH, &dsz, &dc) >= 0 && dsz == ssz && dc == sc) return 0;
  /* A crash while copying leaves a torn copy; the next boot finds it different and copies again, before
   * SceShell ever loads it. */
  SceUID in = ksceIoOpen(src, SCE_O_RDONLY, 0);
  if (in < 0) return in;
  SceUID out = ksceIoOpen(VWA_LDR_UPATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
  if (out < 0) { ksceIoClose(in); return out; }
  int n, ok = 1;
  while ((n = ksceIoRead(in, buf, sizeof(buf))) > 0)
    if (ksceIoWrite(out, buf, n) != n) { ok = 0; break; }
  if (n < 0) ok = 0;
  ksceIoClose(in);
  if (ksceIoClose(out) < 0) ok = 0;
  if (!ok) return -3;
  if (file_sum(VWA_LDR_UPATH, &dsz, &dc) < 0 || dsz != ssz || dc != sc) return -4;
  return 1;
}

static int load_slot(char slot) {
  char p[64];
  int status = 0;
  path_of(p, slot, "vwagent.skprx");
  SceUID m = ksceKernelLoadStartModule(p, 0, NULL, 0, NULL, &status);
  return m < 0 ? m : 0;
}

static void boot_log(void) {
  char t[160];
  int n = 0;
  const char *s = "boot seq=";
  while (*s) t[n++] = *s++;
  n = ldr_put_u(t, n, sizeof(t), info.seq, 0);
  const char *parts[] = {" booted=", " reason=", " load=", " sync=", " write=", "\n"};
  if (n < 0) return;
  n = ldr_put_s(t, n, sizeof(t), parts[0]); n = ldr_put_c(t, n, sizeof(t), info.booted ? info.booted : '-');
  n = ldr_put_s(t, n, sizeof(t), parts[1]); n = ldr_put_s(t, n, sizeof(t), ldr_reason_str(info.reason));
  n = ldr_put_s(t, n, sizeof(t), parts[2]); n = ldr_put_u(t, n, sizeof(t), (uint32_t)info.load_ret, 1);
  n = ldr_put_s(t, n, sizeof(t), parts[3]); n = ldr_put_u(t, n, sizeof(t), (uint32_t)info.sync_ret, 1);
  n = ldr_put_s(t, n, sizeof(t), parts[4]); n = ldr_put_u(t, n, sizeof(t), (uint32_t)info.write_ret, 1);
  n = ldr_put_s(t, n, sizeof(t), parts[5]);
  if (n < 0) return;
  SceIoStat st;
  int flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND;
  if (ksceIoGetstat(VWA_LDR_DIR "/boot.txt", &st) >= 0 && st.st_size > 8192) flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC;
  SceUID fd = ksceIoOpen(VWA_LDR_DIR "/boot.txt", flags, 0666);
  if (fd >= 0) { ksceIoWrite(fd, t, n); ksceIoClose(fd); }
}

static void fill_info(void) {
  info.size = sizeof(info);
  info.version = VWA_LDR_VERSION;
  info.rec_valid = have_rec;
  if (have_rec) {
    info.active = rec.active; info.pending = rec.pending; info.failed = rec.failed;
    info.tries = rec.tries; info.seq = rec.seq;
    info.slot[0] = rec.slot[0]; info.slot[1] = rec.slot[1];
  } else { info.active = info.pending = info.failed = '-'; }
}

static char usable(const int ok[2], char slot) {   /* slot if its files checked out, else 0 */
  int i = ldr_slot_index(slot);
  return i >= 0 && i < 2 && ok[i] ? slot : 0;
}

static void boot(void) {
  LdrRec recs[2];
  int valid[2];
  for (int i = 0; i < 2; i++) valid[i] = read_rec(i, &recs[i]) == 0;
  int k = ldr_pick(recs, valid);
  have_rec = k >= 0;
  if (have_rec) rec = recs[k];
  int ok[2];
  for (int i = 0; i < 2; i++) {
    char s = i ? 'b' : 'a';
    ok[i] = have_rec ? rec.slot[i].set && slot_matches(s, &rec.slot[i]) : slot_exists(s);
  }
  int write = 0, reason = 0;
  char slot = ldr_decide(&rec, have_rec, ok, &write, &reason);
  info.reason = reason;
  if (write) {
    info.write_ret = write_rec(&rec);
    if (info.write_ret < 0 && slot == rec.pending) {
      /* the try could not be recorded: trying anyway could repeat forever, so boot the active slot */
      rec.pending = '-';
      slot = usable(ok, rec.active);
    }
  }
  if (slot) {
    info.sync_ret = sync_plugin(slot);
    info.load_ret = info.sync_ret < 0 ? info.sync_ret : load_slot(slot);
    if (info.load_ret < 0 && have_rec && slot == rec.pending) {
      /* the new version failed here and now: back to the active slot for this very boot */
      ldr_fail_pending(&rec);
      info.write_ret = write_rec(&rec);
      info.reason = LDR_R_ROLLBACK_BADSLOT;
      slot = usable(ok, rec.active);
      if (slot) {
        info.sync_ret = sync_plugin(slot);
        info.load_ret = info.sync_ret < 0 ? info.sync_ret : load_slot(slot);
      }
    }
  }
  info.booted = slot;
  fill_info();
  boot_log();
}

int vwaLdrInfo(VwaLdrInfo *uout) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&mtx);
  int r = ksceKernelCopyToUser(uout, &info, sizeof(info));
  ksceKernelUnlockFastMutex(&mtx);
  EXIT_SYSCALL(state);
  return r < 0 ? r : 0;
}

int vwaLdrCommit(void) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&mtx);
  int r = -1;
  if (have_rec) {
    LdrRec t = rec;
    r = ldr_commit(&t, info.booted);
    if (r == 1) { info.write_ret = write_rec(&t); if (info.write_ret < 0) r = info.write_ret; else { rec = t; fill_info(); } }
  }
  ksceKernelUnlockFastMutex(&mtx);
  EXIT_SYSCALL(state);
  return r;
}

int vwaLdrRollback(void) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&mtx);
  int r = -1;
  if (have_rec) {
    LdrRec t = rec;
    r = ldr_rollback(&t);
    if (r == 1) { info.write_ret = write_rec(&t); if (info.write_ret < 0) r = info.write_ret; else { rec = t; fill_info(); } }
  }
  ksceKernelUnlockFastMutex(&mtx);
  EXIT_SYSCALL(state);
  return r;
}

int vwaLdrStage(unsigned int slot, const LdrSums *usums) {
  unsigned int state;
  ENTER_SYSCALL(state);
  ksceKernelLockFastMutex(&mtx);
  int r = -1;
  LdrSums s;
  if (have_rec && (slot == 'a' || slot == 'b') && ksceKernelCopyFromUser(&s, usums, sizeof(s)) >= 0) {
    if (!slot_matches((char)slot, &s)) r = -2;           /* the files on the card are not what the host sent */
    else {
      LdrRec t = rec;
      r = ldr_stage(&t, (char)slot, info.booted, &s);
      if (r == 1) { info.write_ret = write_rec(&t); if (info.write_ret < 0) r = info.write_ret; else { rec = t; fill_info(); } }
    }
  }
  ksceKernelUnlockFastMutex(&mtx);
  EXIT_SYSCALL(state);
  return r;
}

int _start(SceSize args, void *argp) __attribute__((weak, alias("module_start")));
int module_start(SceSize args, void *argp) {
  ksceKernelInitializeFastMutex(&mtx, "vwa_ldr", 0, NULL);
  boot();
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
  return SCE_KERNEL_STOP_CANCEL;
}

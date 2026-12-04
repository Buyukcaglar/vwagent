/* Portability layer for the plugin's pure logic (proto, lease, reqtab, owner, auth, sha256): the same
 * sources build into the SceShell plugin and, with -DVWA_HOST, into the host tests (tests/c). */
#ifndef VWA_PURE_H
#define VWA_PURE_H
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#ifdef VWA_HOST
#include <string.h>
#include <stdio.h>
#include <pthread.h>
typedef pthread_mutex_t vwa_mutex_t;
static inline void vwa_mutex_init(vwa_mutex_t *m, const char *name) { (void)name; pthread_mutex_init(m, NULL); }
#define vwa_lock(m)   pthread_mutex_lock(m)
#define vwa_unlock(m) pthread_mutex_unlock(m)
#else
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
typedef SceKernelLwMutexWork vwa_mutex_t;
static inline void vwa_mutex_init(vwa_mutex_t *m, const char *name) { sceKernelCreateLwMutex(m, name, 0, 0, NULL); }
#define vwa_lock(m)   sceKernelLockLwMutex((m), 1, NULL)
#define vwa_unlock(m) sceKernelUnlockLwMutex((m), 1)
/* tiny libc over sceClib (the plugin has no newlib); util.c defines the functions */
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
void *memmove(void *d, const void *s, size_t n);
size_t strlen(const char *s);
#define snprintf  sceClibSnprintf
#define vsnprintf sceClibVsnprintf
#define strncmp   sceClibStrncmp
#define strcmp    sceClibStrcmp
#define strchr    sceClibStrchr
#define strrchr   sceClibStrrchr
#endif

#endif

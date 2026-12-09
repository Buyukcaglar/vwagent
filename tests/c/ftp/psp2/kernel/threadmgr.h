#pragma once
static inline int sceKernelGetThreadId(void) { return 1; }
static inline int sceKernelExitDeleteThread(int status) { return status; }
static inline void sceKernelDelayThread(unsigned us) {}

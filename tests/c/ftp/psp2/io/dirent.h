#pragma once
typedef struct { char d_name[256]; SceIoStat d_stat; } SceIoDirent;
static inline int sceIoDopen(const char *path) { return 10; }
static inline int sceIoDclose(int fd) { return 0; }
int sceIoDread(int fd, SceIoDirent *entry);

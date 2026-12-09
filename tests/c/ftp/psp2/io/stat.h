#pragma once
#include <sys/stat.h>
#undef st_mtime
typedef struct { int year, month, day, hour, minute, second; } SceDateTime;
typedef struct { unsigned st_mode; long long st_size; SceDateTime st_mtime; } SceIoStat;
#define SCE_S_ISDIR S_ISDIR
int sceIoGetstat(const char *path, SceIoStat *s);
int sceIoGetstatByFd(int fd, SceIoStat *s);

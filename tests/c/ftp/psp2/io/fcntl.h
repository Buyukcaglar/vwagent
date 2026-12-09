#pragma once
#include <fcntl.h>
#include <unistd.h>
#define SCE_O_RDONLY O_RDONLY
#define SCE_O_WRONLY O_WRONLY
#define SCE_O_CREAT O_CREAT
#define SCE_O_EXCL O_EXCL
#define SCE_O_APPEND O_APPEND
#define SCE_O_TRUNC O_TRUNC
#define SCE_SEEK_SET SEEK_SET
#define sceIoOpen open
int sceIoRead(int fd, void *buf, int len);
#define sceIoLseek lseek
#define sceIoRemove unlink
#define sceIoRmdir rmdir
#define sceIoMkdir mkdir
int sceIoClose(int fd);
int sceIoWrite(int fd, const void *buf, int len);
int sceIoRename(const char *from, const char *to);

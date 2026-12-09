#pragma once
typedef struct { int sin_len, sin_family, sin_port; struct { unsigned s_addr; } sin_addr; } SceNetSockaddrIn;
typedef SceNetSockaddrIn SceNetSockaddr;
#define SCE_NET_AF_INET 2
#define SCE_NET_SOCK_STREAM 1
#define sceNetNtohs(p) (p)
static inline int sceNetSocket(const char *name, int family, int type, int proto) { return 2; }
static inline int sceNetBind(int s, SceNetSockaddr *addr, unsigned len) { return 0; }
static inline int sceNetListen(int s, int backlog) { return 0; }
static inline int sceNetGetsockname(int s, SceNetSockaddr *addr, unsigned *len) { memset(addr, 0, *len); return 0; }
static inline int sceNetGetpeername(int s, SceNetSockaddr *addr, unsigned *len) { return 0; }
static inline int sceNetSocketClose(int s) { return 0; }
int sceNetAccept(int s, SceNetSockaddr *addr, unsigned *len);
int sceNetRecv(int s, void *buf, int cap, int flags);
int sceNetSend(int s, const void *buf, int len, int flags);

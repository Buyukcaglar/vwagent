#ifndef VWA_AGENT_H
#define VWA_AGENT_H
#include <psp2/types.h>

int ftp_server(SceSize args, void *argp);
int ftp_sessions(void);
int cmd_server(SceSize args, void *argp);

/* main.c */
void agent_touch(void);          /* note client activity */
int agent_keepawake(void);       /* 0 off, 1 no auto-suspend, 2 also keep the screen on */
void agent_set_keepawake(int mode);
int agent_kernel_ok(void);       /* vwagent.skprx answered */

#endif

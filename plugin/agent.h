#ifndef VWA_AGENT_H
#define VWA_AGENT_H
#include <psp2/types.h>

int ftp_server(SceSize args, void *argp);
int ftp_sessions(void);
int cmd_server(SceSize args, void *argp);

/* main.c */
void agent_touch(void);          /* note client activity */
int agent_keepawake(void);       /* base mode: 1 no auto-suspend (default), 0 normal power management */
int agent_set_keepawake(int mode, int force);   /* 2 = legacy: a 600 s screen lease; 0 needs force */
int agent_screen_hold(int seconds);   /* extend the screen-on lease; returns seconds left */
int agent_screen_hold_left(void);
int agent_kernel_ok(void);       /* vwagent.skprx answered */

#endif

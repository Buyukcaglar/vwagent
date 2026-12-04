/* vwagent A/B loader (loader/, vwagent_ldr.skprx installed as ur0:tai/vwagent.skprx): syscall interface.
 * The plugin links these weakly: on an install without the loader they return an error. */
#ifndef VWALDR_H
#define VWALDR_H
#include "ldrrec.h"

#define VWA_LDR_VERSION 1

typedef struct VwaLdrInfo {
  unsigned int size;          /* sizeof(VwaLdrInfo), set by the caller */
  unsigned int version;       /* VWA_LDR_VERSION */
  char booted, active, pending, failed;   /* slot letters, '-' for none, booted 0 if nothing was loaded */
  unsigned int tries, seq;
  int rec_valid;              /* a valid record was found at boot */
  int reason;                 /* LDR_R_* */
  int load_ret;               /* ksceKernelLoadStartModule result for the booted slot */
  int sync_ret;               /* plugin copy: 0 already equal, 1 copied, <0 error */
  int write_ret;              /* last record write */
  LdrSums slot[2];
} VwaLdrInfo;

int vwaLdrInfo(VwaLdrInfo *out);
/* Make the booted slot the active one (only if it is the pending slot being tried). 1 done, 0 nothing to do. */
int vwaLdrCommit(void);
/* Drop the pending slot: the next boot uses the active one. 1 done, 0 nothing pending. */
int vwaLdrRollback(void);
/* Mark `slot` ('a'/'b') pending after checking its files against sums (computed on the console). */
int vwaLdrStage(unsigned int slot, const LdrSums *sums);

#define VWA_LDR_DIR   "ur0:tai/vwagent"
#define VWA_LDR_UPATH "ur0:tai/vwagent.suprx"

#endif

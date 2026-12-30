/* R: freeze log for silent bursts (test builds, make R_BURSTLOG=y) */
#ifndef _burstlog_r_h_
#define _burstlog_r_h_
#include <stdint.h>
void bl_assert(void);                   /* from ML's assert handler */
void st_burst_props(uint32_t *p);       /* silenttest_r.c: release counter, free shots, job state */
#endif

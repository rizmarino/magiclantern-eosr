/* R: freeze log for silent bursts (test builds, make R_BURSTLOG=y) */
#ifndef _burstlog_r_h_
#define _burstlog_r_h_
#include <stdint.h>
void bl_assert_entry(void);             /* Canon's assert handler pointer: keeps the registers, then my_assert_handler */
void bl_assert(void);                   /* from ML's assert handler */
const char *bl_first_msg(void);         /* for the crash log: the first assert's details, and the burst so far */
const char *bl_screen_msg(void);        /* the first assert, short */
const char *bl_text(int *len);
void bl_state(int at);                  /* note what Canon's go-on decision looks at (silentlv_r.c calls it from its steps) */
void bl_map_save(void);                 /* the pool map, if one is waiting */
void st_burst_props(uint32_t *p);       /* silenttest_r.c: release counter, free shots, job state */
#endif

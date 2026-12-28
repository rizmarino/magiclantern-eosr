/* EOS R: contrast AF during 4K raw uncropped (caf_r.c, v5.146) */
#ifndef _caf_r_h_
#define _caf_r_h_
int  caf_key(int param);            /* key while recording: 1 = taken */
void caf_wait_idle(void);
/* rectest_r.c */
#define RR_CAF_WAIT (-3)
int  rr_caf_live(void);             /* an uncropped clip is recording and AF is ON */
int  rr_caf_sample(uint32_t *last); /* centre contrast of a new frame; RR_CAF_WAIT = none yet, -1 no picture, -2 too dark */
int  rawrec_running(void);
#endif

/* EOS R: silent H burst without the live view restart between frames (silentlv_r.c) */
#ifndef _silentlv_r_h_
#define _silentlv_r_h_

#define SLV_FPS 900                     /* fps x 100 for seq 61: 8.84 measured, steady; 1000 only gives an uneven 9.17 */

enum { SLV_OFF = 0, SLV_NEVER, SLV_3RD, SLV_2ND, SLV_MODES };     /* saved in the config: 1 was "ON" in v5.151 */

int slv_set(int mode, int quiet);       /* 0, or a negative step number (then nothing is changed); quiet: no photo job */
int slv_stats(int *with, int *without, int *late); /* for the freeze log */
int slv_sync(int quiet);                /* poll: carries out a change that had to wait for the end of a burst */
int slv_again(void);                    /* romremap_again(), but never while Canon works through a step list of ours; 1 = done */

#endif

/* EOS R: silent H burst without the live view restart between frames (silentlv_r.c) */
#ifndef _silentlv_r_h_
#define _silentlv_r_h_

#define SLV_FPS 900                     /* fps x 100 for seq 61: 8.84 measured, steady; 1000 only gives an uneven 9.17 */

int slv_set(int on, int quiet);         /* 0, or a negative step number (then nothing is changed); quiet: no photo job */
int slv_sync(int quiet);                /* poll: carries out a change that had to wait for the end of a burst */

#endif

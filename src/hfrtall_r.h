/* EOS R taller HFR readout (hfrtall_r.c, v5.43) */
#ifndef HFRTALL_R_H
#define HFRTALL_R_H
int hfrtall_applied(void);              /* HFR rows setting applied (3 1080p, 4 full, 5 timing test) or 0 */
int hfrtall_rows(void);                 /* MEM1 rows of Canon's next / current HFR REC: 786 unless a tall set is applied */
int hfrtall_vd(void);                   /* SensorDrive VD of slot 10 (463 = Canon's 119.88) */
extern int hfrtall_shutter;             /* v5.140 research menu: 0 Canon's dial, 1/25, 1/30, 1/50, 1/60 (1:1 rows sets) */
int hfrtall_shutter_x10(int sel);       /* resulting 1/x * 10 for that rows setting, 0 = Canon's dial */
int hfrtall_fa28(void);                 /* v5.149: SensorDrive FA28 of the applied set (1/3 of a 20 ns tick each) */
int hfrtall_33(void);                   /* the applied set reads 3x3 rows */
const char *hfrtall_state(void);        /* menu text */
void hfrtall_hb_start(void);           /* v5.46: heartbeat log + card LED from the REC press */
extern int hfrtall_auto_force;          /* v5.142: 4K raw uncropped */
void hfrtall_canon_want(int want, int pick, int ready);   /* v5.142: status task */
enum { CSZ_NONE, CSZ_4K24, CSZ_FHD_RAW, CSZ_FHD };   /* 4K 23.98p (PAL 25p) / FHD at a rate raw records / FHD at any rate */
void hfrtall_canon_size(int want, int pick, int ready);   /* v5.144: status task; pick: counts mode picks in ML's menu */
int hfrtall_size_busy(void);            /* v5.144: a picked size is still to be set */
int hfrtall_auto_busy(void);            /* v5.60: Auto Canon HFR is still switching Canon's HFR for the chosen set */
int hfrtall_alt_ok(void);              /* v5.44: not in HFR standby, or its alt rows (+0x24) = hfrtall_rows() */
void hfrtall_tick(int sel, int ok, int idle, int lvok);
extern int hfrtall_view;                /* v5.50 menu: 1 = HFR REC screen with square pixels (Canon's HD 720p develop path) */
extern int hfrtall_auto;                /* v5.58 menu: ML toggles Canon's High Frame Rate (PROP_MOVIE_HFR) for taller sets */
extern int hfrtall_cen;                 /* v5.59 test (not saved): 0 off, 1 Opti origin y in output px, 2 in input px */
extern int hfrtall_tab;                 /* v5.56 menu: Hivshd tables for taller sets (0 Canon's HFR, 1 FHD V offset, 2 + FHD V grid) */
void hfrtall_rec_settled(void);         /* v5.50: after the HFR REC switch settled (clears develop rows the cut leaves) */
int hfrtall_band_rows(void);             /* v5.65: light-blue band rows (of 720) on the HFR REC screen now, 0 = none */
int hfrtall_band_bottom(void);           /* v5.65: BMP y below the band cover, 0 = not drawn */
void hfrtall_overlay_tick(int menu, int tick);   /* v5.65: draws / clears the band cover (status task, ~250 ms) */
void hfrtall_clip_done(int ok);          /* v5.65: ML HFR clip ended (ok = MLV without errors, frames > 0) */
extern int hfrtall_mp4;                  /* v5.65 menu: Canon MP4 (HFR): 0 Keep, 1 Delete after an OK ML clip */
#endif

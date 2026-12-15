/* EOS R: HFR raw without Canon's recording (hfrsolo_r.c, v5.103, v5.104 diagnostics) */
#ifndef _hfrsolo_r_h_
#define _hfrsolo_r_h_
const char *hfrsolo_gates(void);        /* 0 = ready for the switch, else a short reason (read-only) */
int hfrsolo_enter(const char **why);    /* 0 = HFR entry written + mode change posted; -1 = refused (nothing written) */
int hfrsolo_leave(int *ms_out);         /* 0 back by the event, 1 back by Canon HFR off/on, -1 not back; 0 if nothing held */
int hfrsolo_held(void);                 /* ML's HFR entry is written (enter .. leave) */
int hfrsolo_in8(void);
void hfrsolo_set_log(void (*fn)(const char *fmt, ...));   /* v5.104: state log (HFRREC.TXT), 0 = off */                  /* HFR standby: mode 8, slot 0/1, LiveView state machine idle */
#endif

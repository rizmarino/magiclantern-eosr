/* R: HFR raw without Canon's recording (EOS R 1.8.0, v5.103). Movie > HFR raw (R) > Canon recording: Raw only.
 *
 * Canon's HFR readout (m_SensorMode 9, slot 10/11, HD 900, MEM1 2304x786, 119.88 / 100 fps) normally runs only during
 * Canon's own HFR REC, which also writes a 1280x720 H.264 MP4 (~19 MiB/s on the card). Canon's REC start does the
 * 8 -> 9 switch as a plain LiveView mode change: GmtMovieState RecStart (FUN_e0308022) sets the movie LvCom entry of
 * the GMT struct (MEM(0x52C0)) to {rate = +0x5FC (10/11), scan 6} and posts GMT event 8. This file does the same from
 * ML (TaskClass_PostEvent 0xE054A98C, as Canon's FUN_e04b4d04 posts event 8), and the way back (standby values, event
 * 8 again = Canon's RecStop). No ROM patch, no recorder.
 * Camera-proven by the C1 research tool (src/hfrc1_r.c, v5.101 / v5.102, 2026-12-15): 4/4 switches in 123-213 ms,
 * 119.88 / 119.93 fps steady for 2 s and 10 s, no frame gap over one period, live screen, back in 84-209 ms.
 * Desk notes: ~/ml/ghidra/notes/hfr-canon-off-desk.md.
 */
#include "dryos.h"
#include "property.h"
#include "propvalues.h"
#include "hfrsolo_r.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define HS_GMTP     0x52C0              /* MEM = GMT struct (literal at 0xE0329474) */
#define HS_POST     0xE054A98Du         /* TaskClass_PostEvent(hTaskClass, obj, event, p1, p2), Thumb */
#define HS_STATE    0xef24              /* +0xc m_SensorMode */
#define HS_SDRV     0xcfd4              /* +0x70 fps slot, +0x78 HD */
#define G_RATE      0x5D8               /* LvCom frame-rate code: 0/1 standby, 10/11 HFR */
#define G_SCAN      0x5DC               /* scan mode: 6 = HFR */
#define G_HFRREQ    0x5FC               /* requested HFR rate when Canon HFR is Enabled (10 / 11) */
#define G_IDX       0x96C               /* LV entry index, 2 = movie */
#define G_A1C       0xA1C               /* must be 0 for HFR (RecStart's test) */
#define G_COND      0x408               /* 0x91 = all LV conditions ready */
#define G_PEND      0x98C               /* bit0 Mc pending, bit2 RecReady pending, bit3 RecStop pending */
#define HS_COOL_MS  3000                /* after a switch back, before the next switch (v5.101: one freeze, runs back to back) */

static int hs_held;                     /* ML's HFR values are written (between enter and leave) */
static uint32_t hs_s8, hs_s9, hs_req, hs_t_back, hs_t_enter;
static int hs_t_back_set;

static int hs_ram(uint32_t a) { return a >= 0x1000 && a < 0x40000000 && !(a & 3); }
static uint32_t hs_gmt(void) { return MEM(HS_GMTP); }
static int hs_cur(uint32_t objoff)
{
    uint32_t g = hs_gmt();
    if (!hs_ram(g)) return -1;
    uint32_t o = MEM(g + objoff);
    return hs_ram(o) ? (int)MEM(o + 0x1C) : -1;
}
static uint32_t hs_mode(void) { return MEM(HS_STATE + 0xc); }
static uint32_t hs_slot(void) { return MEM(HS_SDRV + 0x70); }
static uint32_t hs_hd(void) { return MEM(HS_SDRV + 0x78) & 0xFFFF; }
static uint32_t hs_post(uint32_t g)
{
    uint32_t (*post)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) = (uint32_t (*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))HS_POST;
    return post(MEM(g), g, 8, 0, 0);
}

int hfrsolo_held(void) { return hs_held; }
int hfrsolo_in8(void) { return hs_mode() == 8 && hs_slot() <= 1 && hs_cur(8) == 6; }

/* read-only; 0 = OK, else a short reason (screen) */
const char *hfrsolo_gates(void)
{
    if (hs_held) return "switch still held";
    if (hs_t_back_set && (int)(get_ms_clock() - hs_t_back) < HS_COOL_MS) return "wait 3 s after a clip";
    if (hs_mode() != 8) return "not in HFR standby";
    if (hs_slot() > 1) return "slot not 0/1";
    if (hs_hd() != 1210) return "HD not 1210";
    uint32_t g = hs_gmt();
    if (!hs_ram(g)) return "GMT struct missing";
    uint32_t o8 = MEM(g + 8), oc = MEM(g + 0xC);
    if (!hs_ram(o8) || MEM(o8 + 0x14) != 46 || MEM(o8 + 0x18) != 13) return "GMTState unexpected";
    if (!hs_ram(oc) || MEM(oc + 0x14) != 13 || MEM(oc + 0x18) != 10) return "GMTMovie unexpected";
    if (MEM(o8 + 0x1C) != 6) return "LiveView busy";
    if (MEM(oc + 0x1C) != 0) return "Canon is recording";
    if (MEM(g + G_IDX) != 2) return "LV entry not movie";
    if (MEM(g + G_A1C) != 0) return "GMT +A1C not 0";
    uint32_t req = MEM(g + G_HFRREQ);
    if (req != 10 && req != 11) return "Canon HFR not enabled";
    if (MEM(g + G_SCAN) != 6) return "scan not 6";
    if (MEM(g + G_RATE) != req - 10) return "rate not standby";
    if (MEM(g + G_COND) != 0x91) return "LiveView not ready";
    if (MEM(g + G_PEND) & 0xD) return "Canon change pending";
    if (RECORDING) return "recording";
    return 0;
}

/* writes the HFR entry and posts the mode change; returns 0 posted, else -1 (gates failed: nothing written).
 * The caller waits for mode 9 itself (rectest's HFR wait loop). */
int hfrsolo_enter(const char **why)
{
    const char *w = hfrsolo_gates();
    if (why) *why = w;
    if (w) return -1;
    uint32_t g = hs_gmt();
    hs_s8 = MEM(g + G_RATE); hs_s9 = MEM(g + G_SCAN); hs_req = MEM(g + G_HFRREQ);
    MEM(g + G_RATE) = hs_req;
    MEM(g + G_SCAN) = 6;
    hs_held = 1;
    hs_t_enter = get_ms_clock();
    hs_post(g);
    return 0;
}

/* standby values back + mode change back (unless Canon is already there); waits up to 3 s for mode 8, then the
 * fallback (Canon's High Frame Rate Disable -> Enable). Returns 0 back by the event, 1 back by the fallback, -1 not back.
 * Safe to call when nothing is held (returns 0). Runs in the caller's task (sleeps). */
int hfrsolo_leave(int *ms_out)
{
    if (!hs_held) return 0;
    uint32_t g = hs_gmt(), t0 = get_ms_clock();
    int r = -1;
    /* a stop right after the press (REC again, menu): let Canon finish the mode change it is on first (up to 2 s),
     * so the restore never races its handler and the way back always runs as a second, complete change */
    while ((int)(get_ms_clock() - hs_t_enter) < 2000 && (hs_cur(8) != 6 || hs_mode() != 9)) msleep(10);
    if (hs_ram(g))
    {
        if (MEM(g + G_RATE) == hs_req) MEM(g + G_RATE) = hs_s8;
        if (MEM(g + G_SCAN) != hs_s9) MEM(g + G_SCAN) = hs_s9;
        if (!hfrsolo_in8() || (MEM(g + G_PEND) & 1)) hs_post(g);
        for (int i = 0; i < 300 && !hfrsolo_in8(); i++) msleep(10);
        if (hfrsolo_in8()) r = 0;
    }
    if (r)
    {
        int x = 0; prop_request_change(PROP_MOVIE_HFR, &x, 4);
        msleep(2500);
        x = 1; prop_request_change(PROP_MOVIE_HFR, &x, 4);
        for (int i = 0; i < 400 && !hfrsolo_in8(); i++) msleep(10);
        r = hfrsolo_in8() ? 1 : -1;
    }
    if (ms_out) *ms_out = get_ms_clock() - t0;
    hs_held = 0;
    hs_t_back = get_ms_clock(); hs_t_back_set = 1;
    return r;
}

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
#include "notify_box.h"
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
#define G_MCBITS    0x40C               /* Mc-done bits, 0x13 = complete (v5.104 log only) */
#define G_PEND      0x98C               /* bit0 Mc pending, bit2 RecReady pending, bit3 RecStop pending */
#define HS_COOL_MS  3000                /* after a switch back, before the next switch (v5.101: one freeze, runs back to back) */

static int hs_held;                     /* ML's HFR values are written (between enter and leave) */
static void (*hs_log)(const char *fmt, ...);   /* v5.104: card log (rectest's HFRREC.TXT breadcrumbs), may be 0 */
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

/* v5.147: Canon's own AF never ends in the HFR readout (no dual-pixel data): a half-press / AF-ON during the clip left
 * GmtAfState at 2 for good, and Canon then puts the way back off for ever (battery pull; v5.143 and v5.146 logs). Taking the
 * key events doesn't help: the press reaches Canon's AF another way. Canon starts AF only with GMT +0x418 bits 0..2 all set
 * (FUN_e02ee43a). Bit 2 is cleared by Canon only when LiveView ends, so ML clears it while the clip runs and gives it back in
 * standby with Canon's own permit event (0x15, as FUN_e04aea60). A press meanwhile is only saved, its release cancels it. */
#define G_AFPERMIT  0x418
#define HS_AFEVENT  0xE02EE271          /* FUN_e02ee270 (gmt, event, p3, p4, line): GmtAfState event */
static volatile int hs_af_off, hs_af_again, hs_w_quiet;
static void hs_af_prohibit(uint32_t g)
{
    int old = cli();
    if (hs_held && !hs_w_quiet && (MEM(g + G_AFPERMIT) & 7) == 7) { MEM(g + G_AFPERMIT) &= ~4u; hs_af_off = 1; hs_af_again++; }
    sei(old);
}
static void hs_af_permit(uint32_t g)
{
    if (!hs_af_off) return;
    uint32_t (*post)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) = (uint32_t (*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))HS_POST;
    post(MEM(g), g, 0x15, 0, 4);
    int i = 0;
    for (; i < 50 && !(MEM(g + G_AFPERMIT) & 4); i++) msleep(10);
    if (i == 50) { int old = cli(); MEM(g + G_AFPERMIT) |= 4; sei(old); }
    if (hs_log) hs_log("t=%d solo: Canon AF allowed again%s, permit %x (blocked %d times)\n", get_ms_clock(), i == 50 ? " (event not taken, written)" : "",
                       (int)MEM(g + G_AFPERMIT), hs_af_again);
    hs_af_off = hs_af_again = 0;
}

int hfrsolo_held(void) { return hs_held; }
int hfrsolo_in8(void) { return hs_mode() == 8 && hs_slot() <= 1 && hs_cur(8) == 6; }

/* ---- v5.104 diagnostics (v5.103 camera: the way back failed once, after a 63 s clip, and the camera returned to
 * standby by itself within ~50 s; no state was logged). A low-priority watcher samples the switch state every 100 ms
 * from the press: during the clip changes go to a RAM ring only (no card writes while ML records), the ring is
 * written at the stop, every change during the way back is logged, and after a failed way back the watcher keeps
 * logging (200 ms) until Canon is in standby again or 180 s. */
struct hs_s { uint32_t t, mode, slot, hd, st8, stc, rate, scan, req, pend, cond, mc, idx; };
#define HS_RING 48
static struct hs_s *hs_ring;          /* v5.117: HS_RING entries, malloc'd at the first watch (was 2.5 KB of bss = Canon's heap) */
static int hs_ring_n, hs_ring_lost;
static volatile int hs_w_on, hs_w_post;
static uint32_t hs_t_fail;

void hfrsolo_set_log(void (*fn)(const char *fmt, ...)) { hs_log = fn; }

static void hs_take(struct hs_s *s)
{
    uint32_t g = hs_gmt(); int ok = hs_ram(g);
    s->t = get_ms_clock(); s->mode = hs_mode(); s->slot = hs_slot(); s->hd = hs_hd();
    s->st8 = hs_cur(8); s->stc = hs_cur(0xC);
    s->rate = ok ? MEM(g + G_RATE) : 0xEE; s->scan = ok ? MEM(g + G_SCAN) : 0xEE; s->req = ok ? MEM(g + G_HFRREQ) : 0xEE;
    s->pend = ok ? MEM(g + G_PEND) : 0xEE; s->cond = ok ? MEM(g + G_COND) : 0xEE; s->mc = ok ? MEM(g + G_MCBITS) : 0xEE;
    s->idx = ok ? MEM(g + G_IDX) : 0xEE;
}
static int hs_same(const struct hs_s *a, const struct hs_s *b) { return !memcmp(&a->mode, &b->mode, sizeof(*a) - sizeof(a->t)); }
static void hs_say(const char *tag, const struct hs_s *s)
{
    if (!hs_log) return;
    hs_log("t=%d solo %s: mode %d slot %d HD %d | GMTState %d GMTMovie %d | rate %d scan %d req %d | pend %x cond %x mc %x idx %d\n",
           (int)s->t, tag, (int)s->mode, (int)s->slot, (int)s->hd, (int)s->st8, (int)s->stc, (int)s->rate, (int)s->scan, (int)s->req,
           (int)s->pend, (int)s->cond, (int)s->mc, (int)s->idx);
}
static void hs_now(const char *tag) { struct hs_s s; hs_take(&s); hs_say(tag, &s); }

/* v5.138: Canon can put the mode change off instead of running it (FUN_e04b005a "McSave": pending bit 0 set, state
 * stays 6). Camera v5.137 / v5.130: all posts of a failed way back ended like that with GMTMovie 0 and conditions 0x91,
 * which leaves three reasons [decomp]: AfProc = GmtAfState (MEM(0x7B18) +0x1C) not 0 / 7, Instruct = 0x78DC +0x3C,
 * DelayReason = 0x78DC +0x94. Read-only. */
#define HS_AFOBJ    0x7B18
#define HS_INSTR    0x7918
#define HS_DELAY    0x7970
static int hs_af(void) { uint32_t o = MEM(HS_AFOBJ); return hs_ram(o) ? (int)MEM(o + 0x1C) : -1; }
static int hs_hold(void)                /* 0 = Canon would run the change now; bit0 AF, bit1 Instruct, bit2 DelayReason */
{
    int a = hs_af();
    return (a > 0 && a != 7 ? 1 : 0) | (MEM(HS_INSTR) ? 2 : 0) | (MEM(HS_DELAY) ? 4 : 0);
}
static void hs_hold_say(const char *tag)
{
    if (hs_log) hs_log("t=%d solo hold %s: %d (AF state %d, instruct %x, delay %x) | af_mode %x servo movie %d lv_af %x\n", get_ms_clock(), tag, hs_hold(),
                       hs_af(), (int)MEM(HS_INSTR), (int)MEM(HS_DELAY), af_mode, continuous_af_movie, lv_af_system);
}
static void hs_warn(void)
{
    if (hs_cur(8) == 6) NotifyBox(4000, "HFR: camera has NOT switched back yet.\nDon't change settings. Still here after\n30 s: power off and on.");
}

static void hs_wtask(void *unused)
{
    struct hs_s last, s;
    int hold = -1, posts = 0;
    uint32_t t_post = 0, t_warn = 0;
    hs_take(&last);
    if (hs_ring && hs_ring_n < HS_RING) hs_ring[hs_ring_n++] = last;
    while (hs_w_on)
    {
        msleep(hs_w_post ? 200 : hs_af_off ? 100 : 20);
        hs_take(&s);
        if (!hs_w_post && hs_held && s.mode == 9 && s.st8 == 6 && !(s.pend & 1) && hs_ram(hs_gmt())) hs_af_prohibit(hs_gmt());    /* v5.147 */
        int ch = !hs_same(&s, &last);
        if (ch) last = s;
        if (hs_w_post)
        {
            if (ch) hs_say("watch", &s);
            if (hs_hold() != hold) { hold = hs_hold(); hs_hold_say("watch"); }
            if (hfrsolo_in8()) NotifyBox(4000, "HFR: camera is back in standby.");
            if (hfrsolo_in8()) { if (hs_log) hs_log("t=%d solo: back in standby by itself %d ms after the failed way back\n", (int)s.t, (int)(s.t - hs_t_fail)); break; }
            if (!t_warn || (int)(s.t - t_warn) > 2000) { t_warn = s.t; hs_warn(); }
            /* v5.138: ask again once Canon's hold is over (same post as the way back; standby values must still be there) */
            if (!hold && s.mode == 9 && s.st8 == 6 && !s.stc && s.cond == 0x91 && (s.pend & 0xD) == 1 && s.rate == hs_s8 && s.scan == hs_s9
                && posts < 10 && (!t_post || (int)(s.t - t_post) > 2000))
            {
                t_post = s.t; posts++;
                if (hs_log) hs_log("t=%d solo: no hold, mode change posted again (%d)\n", (int)s.t, posts);
                hs_post(hs_gmt());
            }
            if ((int)(s.t - hs_t_fail) > 600000) { hs_say("still not back after 600 s", &s); break; }
        }
        else if (ch && !hs_w_quiet)
        {
            if (hs_ring && hs_ring_n < HS_RING) hs_ring[hs_ring_n++] = s; else hs_ring_lost++;
        }
    }
    hs_w_post = 0;
    hs_w_on = 0;
}
static void hs_watch_start(void)
{
    hs_w_post = 0;                                                  /* an old after-failure watcher stops at standby */
    for (int i = 0; i < 50 && hs_w_on; i++) msleep(10);
    if (hs_w_on) return;                                            /* still running: keep it, no ring for this clip */
    if (!hs_ring) hs_ring = malloc(HS_RING * sizeof(*hs_ring));     /* no ring if this fails: the watch still logs */
    hs_ring_n = 0; hs_ring_lost = 0; hs_w_quiet = 0;
    hs_w_on = 1;
    task_create("hfrsolo_w", 0x1f, 0x800, hs_wtask, 0);
}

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
    hs_watch_start();
    return 0;
}

/* standby values back + mode change back; up to 3 posts, 2 s each (v5.104: v5.103 had one, 3 s), then the fallback
 * (Canon's High Frame Rate Disable -> Enable). Returns 0 back by the event, 1 back by the fallback, -1 not back.
 * Safe to call when nothing is held (returns 0). Runs in the caller's task (sleeps). Logs every state change. */
int hfrsolo_leave(int *ms_out)
{
    if (!hs_held) return 0;
    uint32_t g = hs_gmt(), t0 = get_ms_clock();
    int r = -1, lines = 0;
    /* a stop right after the press (REC again, menu): let Canon finish the mode change it is on first (up to 2 s),
     * so the restore never races its handler and the way back always runs as a second, complete change */
    while ((int)(get_ms_clock() - hs_t_enter) < 2000 && (hs_cur(8) != 6 || hs_mode() != 9)) msleep(10);
    hs_w_quiet = 1;
    if (hs_log)
    {
        hs_log("t=%d solo: held %d ms; %d state changes during the clip%s (first = the press):\n", (int)t0, (int)(t0 - hs_t_enter),
               hs_ring_n, hs_ring_lost ? ", ring full" : "");
        for (int i = 0; i < hs_ring_n; i++) hs_say(i ? "clip" : "press", &hs_ring[i]);
        hs_log("t=%d solo: saved standby rate %d scan %d, HFR req %d\n", (int)t0, (int)hs_s8, (int)hs_s9, (int)hs_req);
    }
    hs_now("stop");
    hs_hold_say("stop");
    if (hs_ram(g))
    {
        uint32_t tw = get_ms_clock();       /* v5.138: let AF / Canon's hold finish first, up to 3 s */
        while (hs_hold() && (int)(get_ms_clock() - tw) < 3000)
        {
            if ((int)(get_ms_clock() - tw) > 1500) hs_warn();
            msleep(20);
        }
        if ((int)(get_ms_clock() - tw) >= 20) { if (hs_log) hs_log("t=%d solo: waited %d ms for the hold\n", get_ms_clock(), (int)(get_ms_clock() - tw)); hs_hold_say("after wait"); }
        /* v5.147: AF still stuck (pressed before ML could block it): end it as Canon does when LiveView closes (event 13) */
        int st = hs_af();
        if (st >= 1 && st <= 5 && hs_cur(8) == 6)
        {
            ((uint32_t (*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))HS_AFEVENT)(g, 13, 0, 0, 0x922);
            msleep(100);
            if (hs_log) hs_log("t=%d solo: Canon AF was stuck in state %d, ended: now %d\n", get_ms_clock(), st, hs_af());
        }
        for (int a = 1; a <= 3 && r; a++)
        {
            MEM(g + G_RATE) = hs_s8;                    /* unconditional (v5.103 only when still = req) */
            MEM(g + G_SCAN) = hs_s9;
            int posted = a == 1 ? !hfrsolo_in8() || (MEM(g + G_PEND) & 1)
                                : !hfrsolo_in8() && hs_cur(8) == 6;   /* repost only with Canon's state machine idle */
            if (posted) hs_post(g);
            if (hs_log) hs_log("t=%d solo: way back %d: standby values written, %s\n", get_ms_clock(), a, posted ? "mode change posted" : "already in standby");
            struct hs_s last, s; hs_take(&last);
            for (int i = 0; i < 200 && !hfrsolo_in8(); i++)
            {
                msleep(10);
                hs_take(&s);
                if (i >= 150 && i % 25 == 0) hs_warn();
                if (!hs_same(&s, &last)) { last = s; if (lines++ < 40) hs_say("back", &s); }
            }
            if (hfrsolo_in8()) r = 0;
            else { hs_now("not back"); hs_hold_say("not back"); }
        }
    }
    if (r)
    {
        int x = 0; prop_request_change(PROP_MOVIE_HFR, &x, 4);
        for (int i = 0; i < 5; i++) { hs_warn(); msleep(500); }
        hs_now("fallback: Canon HFR off");
        x = 1; prop_request_change(PROP_MOVIE_HFR, &x, 4);
        for (int i = 0; i < 400 && !hfrsolo_in8(); i++) { if (i % 50 == 0) hs_warn(); msleep(10); }
        r = hfrsolo_in8() ? 1 : -1;
        hs_now(r > 0 ? "fallback: back" : "fallback: NOT back");
    }
    if (ms_out) *ms_out = get_ms_clock() - t0;
    if (hs_ram(g)) hs_af_permit(g);     /* v5.147 */
    hs_held = 0;
    hs_t_back = get_ms_clock(); hs_t_back_set = 1;
    if (r < 0 && hs_w_on) { hs_t_fail = get_ms_clock(); hs_w_quiet = 0; hs_w_post = 1; }   /* keep watching */
    else hs_w_on = 0;
    return r;
}

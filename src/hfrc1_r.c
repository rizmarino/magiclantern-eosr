/* R: Debug > HFR C1 stage / HFR C1 run (EOS R 1.8.0, v5.101, v5.102). Personal research tool, R_TESTS builds only, not for upstream.
 *
 * Question (desk stage C1, ~/ml/ghidra/notes/hfr-canon-off-desk.md C1.4/C1.5): can LiveView run Canon's HFR readout
 * (m_SensorMode 9, SensorDrive slot 10/11, HD 900, MEM1 2304x786, 119.88 / 100 fps) WITHOUT Canon's movie recorder?
 * Canon's own HFR REC does the 8 -> 9 switch in GmtMovieState RecStart (FUN_e0308022): it sets the movie LvCom entry
 * of the GMT struct (MEM(0x52C0)) to {rate = +0x5FC (10/11), scan 6} and posts GMT event 8 (mode change). The desk
 * found nothing in the per-frame chain that waits for the encoder. This tool does only that mode change from an ML
 * task (TaskClass_PostEvent 0xE054A98C, exactly as Canon's FUN_e04b4d04 posts event 8), holds it, then writes the
 * standby values back and posts event 8 again (what Canon's RecStop does). Nothing in ROM is touched; no recorder.
 *
 * Stages (plain int, OFF at every power-on): 1 control (same path, nothing written), 2 mode 9 for 2 s, 3 mode 9 for
 * 10 s. Fallback if Canon does not return to mode 8 within 3 s: PROP_MOVIE_HFR Disable -> Enable (proven v5.58).
 * Opening the ML menu during the hold ends it early. Log: ML/LOGS/HFRC1.TXT (breadcrumbs + heartbeat lines on the
 * card during the switches, the 10 ms RAM series written after the run). Card LED blinks during the run, by design
 * it stops when the run ends.
 *
 * v5.102 (after the v5.101 camera round: mode 9 / slot 10 / HD 900 / 786 rows reached and left cleanly 4/4, 2 s and
 * 10 s, but 0 IRQs even in standby, because ML's raw tap was off and port 3 never completes without it): turns Canon's
 * raw tap on for the run (lv_save_raw, as hfrprobe_r / crxtest_r) and hashes 3 rows of the LV YUV buffer per sample
 * (does the screen keep updating in mode 9?). Result line now gives fps and screen changes for mode 8 and mode 9.
 */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "gui.h"
#include "mem.h"
#include "timer.h"
#include "propvalues.h"
#include "property.h"
#include "config.h"
#include "hfrtall_r.h"
#include "vram.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define C1_VER      "v5.102"
#define C1_LOG      "ML/LOGS/HFRC1.TXT"
#define C1_GMTP     0x52C0              /* MEM = GMT struct (literal at 0xE0329474) */
#define C1_POST     0xE054A98Du         /* TaskClass_PostEvent(hTaskClass, obj, event, p1, p2), Thumb */
#define C1_STATE    0xef24              /* +0xc m_SensorMode */
#define C1_SDRV     0xcfd4              /* +0x70 fps slot, +0x78 HD */
#define C1_PATH     0x133CC             /* Mem1Path: +0x14 rows (lags), +0x1c rows (current), +0x50 port-3 CBR registered */
#define C1_TAPF     (0x1311C + 4)       /* Canon raw tap (lv_save_raw) on: without it port 3 never fires (v5.101: 0 IRQs) */
#define C1_CBRTAB   0x73DE8             /* {cbr, ctx} per EDMAC port */
#define C1_PORT     3
#define C1_CBR_CANON 0xE0638681u
#define C1_NS       1500                /* series samples (change-triggered + every 100 ms) */
#define C1_SERB     (C1_NS * 96)        /* series text buffer */
#define C1_DT(a, b) (((a) - (b)) & 0xFFFFF)

/* GMT struct fields (desk C1.1; movie entry idx 2 at +0x51C + 2 * 0x5C) */
#define G_RATE      0x5D8               /* LvCom frame-rate code: 0/1 standby (59.94/50), 10/11 HFR (119.88/100) */
#define G_SCAN      0x5DC               /* scan mode: 6 = HFR */
#define G_HFRREQ    0x5FC               /* requested HFR rate when Canon HFR is Enabled (10 / 11) */
#define G_IDX       0x96C               /* LV entry index, 2 = movie */
#define G_A1C       0xA1C               /* must be 0 for HFR (RecStart's test) */
#define G_COND      0x408               /* 0x91 = all LV conditions ready */
#define G_MCBITS    0x40C               /* Mc-done bits, 0x13 = complete */
#define G_PEND      0x98C               /* bit0 Mc pending, bit2 RecReady pending, bit3 RecStop pending */

static int c1_stage;                    /* menu, plain int: 0 OFF, 1 control, 2 mode 9 2 s, 3 mode 9 10 s */
static volatile int c1_alive, c1_led_run, c1_cancel;
static char c1_result[48];

struct c1_s { uint32_t ms; uint8_t mode, slot, gs, ms_; uint16_t hd, h14, h1c, irqs; uint32_t rate, mc, pend, maxdt, vh, va; };
static struct c1_s *c1_s;
static int c1_n;

static volatile uint32_t c1_nirq, c1_last_t, c1_maxdt, c1_orig;
static volatile int c1_hooks;

static uint32_t c1_gmt(void) { return MEM(C1_GMTP); }
static int c1_ram(uint32_t a) { return a >= 0x1000 && a < 0x40000000 && !(a & 3); }
static uint32_t c1_g(uint32_t off) { uint32_t g = c1_gmt(); return c1_ram(g) ? MEM(g + off) : 0xFFFFFFFF; }
static int c1_cur(uint32_t objoff)      /* current state of a GMT state object (+0x1C), -1 if unreadable */
{
    uint32_t g = c1_gmt();
    if (!c1_ram(g)) return -1;
    uint32_t o = MEM(g + objoff);
    return c1_ram(o) ? (int)MEM(o + 0x1C) : -1;
}
static uint32_t c1_mode(void) { return MEM(C1_STATE + 0xc); }
static uint32_t c1_slot(void) { return MEM(C1_SDRV + 0x70); }
static uint32_t c1_hd(void) { return MEM(C1_SDRV + 0x78) & 0xFFFF; }

/* v5.102 screen check: hash of 3 rows of the LV YUV buffer ML draws over (changes when the picture moves) + its address */
static uint32_t c1_vaddr;
static uint32_t c1_vhash(void)
{
    struct vram_info *v = get_yuv422_vram();
    if (!v || !v->vram || v->pitch <= 0 || v->height < 16) { c1_vaddr = 0; return 0; }
    c1_vaddr = (uint32_t)v->vram;
    uint32_t h = 0x811C9DC5;
    for (int r = 1; r <= 3; r++)
    {
        const volatile uint32_t *p = (const volatile uint32_t *)(v->vram + (v->height * r / 4) * v->pitch);
        for (int i = 0; i < v->pitch / 4; i += 7) h = (h ^ p[i]) * 0x01000193;
    }
    return h;
}

static void c1_isr(void *ctx)
{
    uint32_t t = GET_DIGIC_TIMER();
    uint32_t dt = C1_DT(t, c1_last_t);
    if (c1_nirq && dt > c1_maxdt) c1_maxdt = dt;
    c1_last_t = t;
    c1_nirq++;
    ((void (*)(void *))c1_orig)(ctx);
}

/* hook only over Canon's own CBR (Canon re-registers it at every 8 <-> 9 switch) */
static void c1_hook_check(void)
{
    uint32_t e = C1_CBRTAB + C1_PORT * 8;
    if (MEM(e) == (uint32_t)&c1_isr) return;
    if (MEM(e) == C1_CBR_CANON && MEM(C1_PATH + 0x50) == 1)
    {
        c1_orig = C1_CBR_CANON;
        asm volatile("dmb" ::: "memory");
        MEM(e) = (uint32_t)&c1_isr;
        c1_hooks++;
    }
}

static void c1_unhook(void)
{
    uint32_t e = C1_CBRTAB + C1_PORT * 8;
    if (MEM(e) == (uint32_t)&c1_isr) MEM(e) = C1_CBR_CANON;
}

static void c1_log(const char *fmt, ...)
{
    char b[200];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    FILE *f = FIO_CreateFileOrAppend(C1_LOG);
    if (f) { FIO_WriteFile(f, b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1); FIO_CloseFile(f); }
}

static void c1_hb(uint32_t t0, const char *tag)
{
    c1_log("hb %s +%d mode %d slot %d HD %d rows %d/%d GMT %d/%d mc %x pend %x rate %d irq %d\n", tag,
           (int)(get_ms_clock() - t0), (int)c1_mode(), (int)c1_slot(), (int)c1_hd(), (int)MEM(C1_PATH + 0x14),
           (int)MEM(C1_PATH + 0x1c), c1_cur(8), c1_cur(0xC), (int)c1_g(G_MCBITS), (int)c1_g(G_PEND), (int)c1_g(G_RATE),
           (int)c1_nirq);
}

static uint32_t c1_last_key, c1_last_irq, c1_last_ms;
static void c1_sample(int force)
{
    uint32_t now = get_ms_clock();
    uint32_t key = c1_mode() | c1_slot() << 8 | (uint32_t)(c1_cur(8) & 0xFF) << 16 | (uint32_t)(c1_cur(0xC) & 0xFF) << 24;
    key ^= c1_hd() * 7 ^ MEM(C1_PATH + 0x1c) * 131 ^ MEM(C1_PATH + 0x14) * 1031 ^ c1_g(G_MCBITS) * 65537 ^ c1_g(G_PEND) * 3 ^ c1_g(G_RATE) * 5;
    if (!force && key == c1_last_key && (int)(now - c1_last_ms) < 100) return;
    if (!c1_s || c1_n >= C1_NS) return;
    struct c1_s *s = &c1_s[c1_n++];
    s->ms = now; s->mode = c1_mode(); s->slot = c1_slot(); s->hd = c1_hd();
    s->h14 = MEM(C1_PATH + 0x14); s->h1c = MEM(C1_PATH + 0x1c);
    s->gs = c1_cur(8); s->ms_ = c1_cur(0xC);
    s->rate = c1_g(G_RATE); s->mc = c1_g(G_MCBITS); s->pend = c1_g(G_PEND);
    uint32_t ni = c1_nirq;
    s->irqs = ni - c1_last_irq; c1_last_irq = ni;
    s->maxdt = c1_maxdt; c1_maxdt = 0;
    s->vh = c1_vhash(); s->va = c1_vaddr;
    c1_last_key = key; c1_last_ms = now;
}

/* poll every 10 ms until pred() holds or ms passed; heartbeat card lines every 100 ms for the first hb_ms */
static int c1_wait(int (*pred)(void), int ms, int hb_ms, uint32_t t0, const char *tag)
{
    uint32_t ts = get_ms_clock(), next_hb = 0;
    while ((int)(get_ms_clock() - ts) < ms)
    {
        c1_hook_check();
        c1_sample(0);
        if (pred && pred()) return 1;
        int el = get_ms_clock() - ts;
        if (el < hb_ms && (uint32_t)el >= next_hb) { c1_hb(t0, tag); next_hb = el + 100; }
        msleep(10);
    }
    return 0;
}

static int c1_in9(void) { return c1_mode() == 9 && (c1_slot() == 10 || c1_slot() == 11) && c1_hd() == 900 && c1_cur(8) == 6; }
static int c1_in8(void) { return c1_mode() == 8 && c1_slot() <= 1 && c1_cur(8) == 6; }
static int c1_menu_open(void) { return gui_menu_shown() || c1_cancel; }

/* all read-only; NULL = OK, else the failed check (short, for the screen) */
static const char *c1_gates(void)
{
    if (get_config_var("r.rawrec.rec") || get_config_var("r.rawrec.hfrraw") || get_config_var("t4.mode"))
        return "RAW/HFR raw/4K tall is ON";
    if (hfrtall_applied()) return "taller HFR set applied";
    if (c1_mode() != 8) return "not in HFR standby";
    if (c1_slot() > 1) return "slot not 0/1";
    if (c1_hd() != 1210) return "HD not 1210";
    uint32_t g = c1_gmt();
    if (!c1_ram(g)) return "GMT struct missing";
    uint32_t o8 = MEM(g + 8), oc = MEM(g + 0xC);
    if (!c1_ram(o8) || MEM(o8 + 0x14) != 46 || MEM(o8 + 0x18) != 13) return "GMTState obj unexpected";
    if (!c1_ram(oc) || MEM(oc + 0x14) != 13 || MEM(oc + 0x18) != 10) return "GMTMovie obj unexpected";
    if (MEM(o8 + 0x1C) != 6) return "GMT not running (state)";
    if (MEM(oc + 0x1C) != 0) return "Canon is recording";
    if (MEM(g + G_IDX) != 2) return "LV entry not movie";
    if (MEM(g + G_A1C) != 0) return "GMT +A1C not 0";
    uint32_t req = MEM(g + G_HFRREQ);
    if (req != 10 && req != 11) return "Canon HFR not enabled";
    if (MEM(g + G_SCAN) != 6) return "scan not 6";
    if (MEM(g + G_RATE) != req - 10) return "rate not standby";
    if (MEM(g + G_COND) != 0x91) return "LV not ready";
    if (MEM(g + G_PEND) & 0xD) return "Canon change pending";
    if (CURRENT_GUI_MODE != 0) return "Canon dialog open";
    if (RECORDING) return "recording";
    return 0;
}

static void c1_write_series(uint32_t t0)
{
    FILE *f = FIO_CreateFileOrAppend(C1_LOG);
    char *b = f ? fio_malloc(C1_SERB) : 0;
    if (b)
    {
        int n = snprintf(b, 220, "# series: +ms mode slot HD rows14 rows1c GMTState GMTMovie mcbits pend rate irqs maxdt_us vram_hash vram_addr\n");
        for (int i = 0; i < c1_n && n < C1_SERB - 120; i++)
        {
            struct c1_s *s = &c1_s[i];
            n += snprintf(b + n, 120, "%d %d %d %d %d %d %d %d %x %x %d %d %d %08x %x\n", (int)(s->ms - t0), s->mode, s->slot, s->hd,
                          s->h14, s->h1c, (int)(int8_t)s->gs, (int)(int8_t)s->ms_, (int)s->mc, (int)s->pend, (int)s->rate,
                          s->irqs, (int)s->maxdt, (unsigned)s->vh, (unsigned)s->va);
        }
        FIO_WriteFile(f, b, n);
        fio_free(b);
    }
    if (f) FIO_CloseFile(f);
}

static void c1_led_task(void *unused)
{
    for (int i = 0; i < 600 && c1_led_run; i++) { if (i & 1) info_led_off(); else info_led_on(); msleep(100); }
    info_led_off();
    c1_led_run = 0;
}

/* mode 9 statistics from the series: samples in mode 9 / slot 10-11, IRQs and the span they cover */
static void c1_stats(int mode, int *n9, int *irq9, int *ms9, int *maxdt9, int *vchg)
{
    *n9 = *irq9 = *ms9 = *maxdt9 = *vchg = 0;
    for (int i = 1; i < c1_n; i++)
        if (c1_s[i].mode == mode && c1_s[i - 1].mode == mode)
        {
            (*n9)++; *irq9 += c1_s[i].irqs; *ms9 += c1_s[i].ms - c1_s[i - 1].ms;
            if ((int)c1_s[i].maxdt > *maxdt9) *maxdt9 = c1_s[i].maxdt;
            if (c1_s[i].vh != c1_s[i - 1].vh) (*vchg)++;
        }
}

static void c1_task(void *unused)
{
    int stage = c1_stage;
    int hold = stage == 3 ? 10000 : 2000;
    c1_result[0] = 0;
    snprintf(c1_result, sizeof(c1_result), "waiting: close the ML menu");
    /* run only with the menus closed: wait up to 60 s for the ML menu to close, then 2 s settle */
    for (int i = 0; i < 600 && gui_menu_shown(); i++) msleep(100);
    if (gui_menu_shown()) { snprintf(c1_result, sizeof(c1_result), "cancelled: menu stayed open"); goto out0; }
    msleep(2000);
    if (c1_cancel) { snprintf(c1_result, sizeof(c1_result), "cancelled"); goto out0; }

    uint32_t t0 = get_ms_clock();
    c1_log("\n# HFR without Canon REC (C1) " C1_VER ", stage %d (%s), hold %d ms\n", stage,
           stage == 1 ? "control: nothing written" : "mode change to HFR", hold);
    const char *why = c1_gates();
    uint32_t g = c1_gmt();
    c1_log("plan: gmt %x mode %d slot %d HD %d rows %d/%d alt %d GMT %d/%d idx %d a1c %d req %d scan %d rate %d cond %x pend %x cbr %x init %d\n",
           (int)g, (int)c1_mode(), (int)c1_slot(), (int)c1_hd(), (int)MEM(C1_PATH + 0x14), (int)MEM(C1_PATH + 0x1c),
           (int)MEM(C1_PATH + 0x24),
           c1_cur(8), c1_cur(0xC), (int)c1_g(G_IDX), (int)c1_g(G_A1C), (int)c1_g(G_HFRREQ), (int)c1_g(G_SCAN),
           (int)c1_g(G_RATE), (int)c1_g(G_COND), (int)c1_g(G_PEND), (int)MEM(C1_CBRTAB + C1_PORT * 8), (int)MEM(C1_PATH + 0x50));
    if (why)
    {
        c1_log("REFUSED: %s\n", why);
        snprintf(c1_result, sizeof(c1_result), "refused: %s", why);
        goto out0;
    }

    c1_s = fio_malloc(C1_NS * sizeof(struct c1_s));
    if (!c1_s) { c1_log("REFUSED: no memory for the series\n"); snprintf(c1_result, sizeof(c1_result), "refused: no memory"); goto out0; }
    c1_n = 0; c1_nirq = 0; c1_maxdt = 0; c1_hooks = 0; c1_last_irq = 0; c1_last_key = 0; c1_last_ms = 0;
    c1_led_run = 1; task_create("hfrc1led", 0x1f, 0x400, c1_led_task, 0);

    /* v5.102: Canon's raw tap on (as hfrprobe_r / crxtest_r), else port 3 never completes and nothing is counted */
    int tap_on = 0;
    if (!MEM(C1_TAPF)) { call("lv_save_raw", 1); tap_on = 1; msleep(600); }
    c1_log("raw tap: was %s, now %d, Mem1Path rows %d/%d init %d\n", tap_on ? "off (ML turned it on)" : "on",
           (int)MEM(C1_TAPF), (int)MEM(C1_PATH + 0x14), (int)MEM(C1_PATH + 0x1c), (int)MEM(C1_PATH + 0x50));

    /* 1 s baseline in standby (IRQ rate at 59.94 / 50) */
    c1_hook_check();
    c1_wait(0, 1000, 0, t0, "base");
    c1_sample(1);

    uint32_t s8 = MEM(g + G_RATE), s9 = MEM(g + G_SCAN), req = MEM(g + G_HFRREQ);
    int reached9 = 0, back8 = 0, early = 0, fallback = 0, t9 = -1, t8 = -1;
    uint32_t (*post)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) = (uint32_t (*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))C1_POST;
    uint32_t rc = 0;

    if (stage >= 2)
    {
        c1_log("apply: rate %d -> %d, scan %d -> 6, posting GMT event 8\n", (int)s8, (int)req, (int)s9);
        MEM(g + G_RATE) = req;
        MEM(g + G_SCAN) = 6;
        rc = post(MEM(g), g, 8, 0, 0);
        c1_log("posted ev8: rc %x, rate now %d\n", rc, (int)MEM(g + G_RATE));
        c1_sample(1);
        uint32_t ta = get_ms_clock();
        reached9 = c1_wait(c1_in9, 3000, 1500, t0, "to9");
        t9 = reached9 ? (int)(get_ms_clock() - ta) : -1;
        c1_hb(t0, reached9 ? "in9" : "no9");
        if (reached9)
        {
            /* hold; the ML menu opening ends it early */
            uint32_t th = get_ms_clock();
            while ((int)(get_ms_clock() - th) < hold)
            {
                c1_wait(c1_menu_open, 100, 0, t0, "hold");
                if (c1_menu_open()) { early = 1; c1_log("hold ended early: menu opened at +%d\n", (int)(get_ms_clock() - t0)); break; }
                if (c1_mode() != 9) { c1_log("left mode 9 by itself at +%d: mode %d slot %d rate %d\n", (int)(get_ms_clock() - t0), (int)c1_mode(), (int)c1_slot(), (int)c1_g(G_RATE)); break; }
            }
            c1_hb(t0, "endhold");
        }
        /* restore: standby values back, then the mode change back (= Canon's RecStop) unless Canon is already there */
        uint32_t rnow = MEM(g + G_RATE);
        if (rnow == req) MEM(g + G_RATE) = s8;
        if (MEM(g + G_SCAN) != s9) MEM(g + G_SCAN) = s9;
        c1_log("restore: rate %d -> %d (Canon had %d), mode %d\n", (int)rnow, (int)MEM(g + G_RATE), (int)rnow, (int)c1_mode());
        uint32_t tr = get_ms_clock();
        if (!c1_in8() || MEM(g + G_PEND) & 1)
        {
            rc = post(MEM(g), g, 8, 0, 0);
            c1_log("posted ev8 (back): rc %x\n", rc);
        }
        back8 = c1_wait(c1_in8, 3000, 1500, t0, "to8");
        t8 = back8 ? (int)(get_ms_clock() - tr) : -1;
        if (!back8)
        {
            fallback = 1;
            c1_log("NOT back in mode 8: fallback PROP_MOVIE_HFR Disable -> Enable\n");
            int x = 0; prop_request_change(PROP_MOVIE_HFR, &x, 4);
            c1_wait(0, 2500, 2500, t0, "hfr0");
            x = 1; prop_request_change(PROP_MOVIE_HFR, &x, 4);
            back8 = c1_wait(c1_in8, 4000, 2000, t0, "hfr1");
        }
    }
    else
    {
        c1_log("control: nothing written, same %d ms series\n", hold);
        c1_wait(c1_menu_open, 3000 + hold, 1500, t0, "ctl");
        back8 = c1_in8();
    }
    c1_wait(0, 300, 0, t0, "end");
    c1_sample(1);
    c1_unhook();
    if (tap_on) call("lv_save_raw", 0);
    c1_led_run = 0;

    int n9, irq9, ms9, maxdt9, v9, n8, irq8, ms8, maxdt8, v8;
    c1_stats(9, &n9, &irq9, &ms9, &maxdt9, &v9);
    c1_stats(8, &n8, &irq8, &ms8, &maxdt8, &v8);
    int fps100 = ms9 ? irq9 * 100000 / ms9 : 0;
    int fps8 = ms8 ? irq8 * 100000 / ms8 : 0;
    c1_log("result: stage %d reached9 %d (+%d ms) back8 %d (+%d ms) early %d fallback %d; mode 9: %d ms, %d IRQs = %d.%02d fps, max gap %d us, screen changed %d/%d samples; mode 8: %d ms, %d.%02d fps, screen changed %d/%d; hooks %d, samples %d\n",
           stage, reached9, t9, back8, t8, early, fallback, ms9, irq9, fps100 / 100, fps100 % 100, maxdt9, v9, n9,
           ms8, fps8 / 100, fps8 % 100, v8, n8, c1_hooks, c1_n);
    c1_log("final: mode %d slot %d HD %d GMT %d/%d rate %d scan %d pend %x\n", (int)c1_mode(), (int)c1_slot(), (int)c1_hd(),
           c1_cur(8), c1_cur(0xC), (int)c1_g(G_RATE), (int)c1_g(G_SCAN), (int)c1_g(G_PEND));
    c1_write_series(t0);
    fio_free(c1_s); c1_s = 0;

    if (stage == 1) snprintf(c1_result, sizeof(c1_result), back8 ? "control OK, %d.%02d fps" : "control: not in mode 8?", fps8 / 100, fps8 % 100);
    else if (!back8) snprintf(c1_result, sizeof(c1_result), "FAIL: not back, power-cycle");
    else if (!reached9) snprintf(c1_result, sizeof(c1_result), "no mode 9 (Canon refused)");
    else snprintf(c1_result, sizeof(c1_result), "OK: mode 9 %d.%02d fps, back", fps100 / 100, fps100 % 100);
out0:
    c1_alive = 0;
    NotifyBox(8000, "C1: %s", c1_result);
}

static void c1_run_select(void *priv, int delta)
{
    if (c1_alive) { c1_cancel = 1; NotifyBox(3000, "C1: stopping"); return; }
    if (!c1_stage) { NotifyBox(3000, "C1: choose a stage first"); return; }
    c1_alive = 1; c1_cancel = 0;
    task_create("hfrc1", 0x1e, 0x2000, c1_task, 0);
    NotifyBox(5000, "C1 armed: close the ML menu");
}

static MENU_UPDATE_FUNC(c1_run_update)
{
    MENU_SET_VALUE("%s", c1_result[0] ? c1_result : (c1_alive ? "armed" : "idle"));
    if (!c1_stage) MENU_SET_WARNING(MENU_WARN_ADVICE, "Choose a stage above first.");
}

static struct menu_entry c1_menu[] = {
    {
        .name   = "HFR C1 stage",
        .priv   = &c1_stage,
        .max    = 3,
        .choices = CHOICES("OFF", "1 control", "2 mode 9, 2 s", "3 mode 9, 10 s"),
        .help   = "Research: Canon's 120/100 fps readout with no Canon recording (desk C1).",
        .help2  = "1: nothing written. 2/3: mode change to HFR, hold, back. OFF at power-on.",
    },
    {
        .name   = "HFR C1 run",
        .select = c1_run_select,
        .update = c1_run_update,
        .help   = "SET arms the stage; it runs 2 s after you close the ML menu (HFR standby).",
        .help2  = "Log: ML/LOGS/HFRC1.TXT. Opening the ML menu ends a hold early.",
    },
};

static void c1_init(void *unused)
{
    menu_add("Debug", c1_menu, COUNT(c1_menu));
}

INIT_FUNC("hfrc1_r", c1_init);

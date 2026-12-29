/* R: Movie > RAW video (R) / 4K tall/wide (R) > Fast readout (EOS R 1.8.0, v5.119; card t_6215ae9b stage E).
 *
 * Canon's 4K movie line (SensorDrive mode 11, HD 1444 = 28.88 us per 2 rows) carries 167 units of dual-pixel AF data.
 * With the AF data off the line runs shorter: research kits v5.108-v5.112 (src/afoff4k_r.c, R_TESTS) proved the AF-off
 * list words clean (stages 1-3) and the line down to HD 1270 (v5.110: one ~10 s hold, survey 12.85 us/row = 2160 rows
 * in 27.7 ms instead of 30.9, frame 41.69 ms, raw frame coherent, OB as control); 1240 froze twice (cause unknown,
 * readout-desk.md section 13). This file ships exactly the set that ran at 1270 (logged in diag/v5.110-afoff4k-sweep:
 * HD 1270 VD 1642 RPS 1602 FA28 230, AE 25400 ns, TG 4f5, 0x51 1440227a, d3 34c00008 d4 35004809 + the 20 AF-off
 * words + the DAF flag code halfword), 23.98p only, lens on MF only (Canon's AF code would read data that no longer
 * exists; the ON state with AF was never tried).
 *
 * Everything is written while magnify runs (mode 13, own lists) and taken by Canon's 13 -> 12 rebuild; put back the
 * same way (never under a running 4K path), or at once when LV has left the 4K path (as tall4k_r.c).
 *   - Normal 4K (RAW video (R) ON, 4K tall/wide OFF): fro_tick() (rectest's status loop, no task of its own) starts
 *     fr_task after 2 s of idle 4K 23.98p movie LV with the lens on MF; the task asks Canon for magnify x5 and back
 *     (PROP_LV_DISPSIZE via tall4k_zoom), holds while the setting stays on, and ends the same way. MENU / PLAY / Q
 *     end it first (key re-sent after), as the taller frame does.
 *   - 4K tall/wide 16:9 / Tall / Open gate: tall4k_r.c calls fro_plan / fro_apply / fro_verify / fro_restore inside
 *     its own switch (same magnify, same cpu1 check), so the taller frame and the fast line come up together. Not in
 *     Wide / Wide 16:9 (their line is already lengthened for the extra width).
 * Crash marker ML/SETTINGS/FASTRO.PND while a switch runs: found at boot = Fast readout OFF + message. Log:
 * ML/LOGS/FASTRO.TXT (appended, closed per line). Nothing touches ROM or flash; a power cycle clears everything. */
#include "dryos.h"
#include "logtext.h"
#include "menu.h"
#include "fio-ml.h"
#include "gui.h"
#include "propvalues.h"
#include "property.h"
#include "config.h"
#include "vram.h"
#include "focus.h"
#include "romremap_r.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define FR_LOG      "ML/LOGS/FASTRO.TXT"
#define FR_PND      "ML/SETTINGS/FASTRO.PND"
#define FR_STATE    0xef24              /* ImageSequence: +0xc m_SensorMode (12 = 4K movie, 13 = magnify), +0x40 DAF flag */
#define FR_FLAG     (FR_STATE + 0x40)
#define FR_SDRV     0xcfd4              /* +0x6c SensorDrive table pointer, +0x70 fps slot, +0x78 HD */
#define FR_LVCP     0x5825c             /* LvCtrlParam {VD, ROD, RPS} */
#define FR_FROM     0xE1C60000u
#define FR_SDTBL    0xE1C75CE0u
#define FR_FLAGFN   0xE06C2844u         /* FUN_e06c2842: cmp r0,#9 (Thumb 0x2809) -> cmp r0,#12 (0x280C): mode 12 gets DAF flag 0 */
#define FR_FLAG_OLD 0x2809
#define FR_FLAG_NEW 0x280C
#define FR_P2FN     0xE06C284Cu         /* the next cmp (#11, 0x280b) must be Canon's too */
#define FR_224C     0xE1C68994u         /* D041224C: h+1 with AF data, floor((h+1)/2) without; tall4k adds its rows */
#define FR_SETP     0xE1C7600Eu         /* kept: SetP 969 */
#define FR_ROD      0xE1C76216u         /* kept: ROD 1110 (tall4k sets its own) */
#define FR_AELINE   0x022EDEF8u         /* AE line time ns, mode 11 (RAM-code data, ROM 0xE139A1B4) */
#define FR_AELINE_ROM 0xE139A1B4u
#define FR_HD       1270
#define FR_VD       1642
#define FR_RPS      1602

CONFIG_INT("fro.on", fro_on, 0);

/* {ROM address, Canon value [ROM], value at HD 1270}: afoff4k_r.c a4_tab (replayed vs ROM0 by
 * ghidra/notes/readout/d2/afoff4k_src_replay.py) with the clock rows as logged at HD 1270 in v5.110 */
static const struct { uint32_t rom, old, nw; } fr_tab[] = {
    { 0xE1C62070, 0x18010154, 0x18000FFF },   /* sensor 0x60: A slot off */
    { 0xE1C689AC, 0x000000A7, 0x00000000 },   /* D0411188 blank */
    { 0xE1C684BC, 0x00000151, 0x00000000 },   /* D0510B34 */
    { 0xE1C67A84, 0x0000015C, 0x00000000 },   /* D0510820 */
    { 0xE1C67A8C, 0x0000015C, 0x00000000 },   /* D0510824 */
    { 0xE1C67A94, 0x0000015C, 0x00000000 },   /* D0510828 */
    { 0xE1C67A9C, 0x0000015C, 0x00000000 },   /* D051082C */
    { 0xE1C6899C, 0x00018000, 0x00008000 },   /* D041111C: bit 16 = A enable */
    { 0xE1C689B4, 0x00018000, 0x00008000 },   /* D04111B4 */
    { FR_224C,    0x000008A7, 0x00000453 },   /* D041224C (fr_old / fr_new add the taller rows) */
    { 0xE1C6205C, 0x14C102BE, 0x14C001EC },   /* 0x53 */
    { 0xE1C62064, 0x16CB610F, 0x16FFFFFF },   /* 0x5b: slot B off */
    { 0xE1C62068, 0x1713E0B2, 0x170D517F },   /* 0x5c */
    { 0xE1C6206C, 0x174868B0, 0x177FF97D },   /* 0x5d */
    { 0xE1C62108, 0x368EFA06, 0x36BFFFFF },   /* 0xda: slot B off */
    { 0xE1C6210C, 0x373FFFFF, 0x37086934 },   /* 0xdc */
    { 0xE1C62110, 0x378EFA06, 0x37BFFFFF },   /* 0xde: slot B off */
    { 0xE1C62114, 0x380EFA06, 0x38086934 },   /* 0xe0 */
    { 0xE1C62128, 0x3F9149DA, 0x3FBFFFFF },   /* 0xfe */
    { 0xE1C62144, 0x49D15AB2, 0x49FFFFFF },   /* 0x127: slot-B last pulse off */
    { 0xE1C62058, 0x144022D1, 0x1440227A },   /* 0x51: 0x2000 | (HD/2 - 1) */
    { 0xE1C620FC, 0x34C00007, 0x34C00008 },   /* 0xd3: settle count 8 */
    { 0xE1C62100, 0x35004008, 0x35004809 },   /* 0xd4 */
    { 0xE1C672EC, 0x000005A3, 0x000004F5 },   /* TG 0xD0406198 (idx 8): HD-1 */
    { 0xE1C672F4, 0x000005A3, 0x000004F5 },   /* TG 0xD040619C */
};
#define FR_N ((int)(sizeof(fr_tab) / sizeof(fr_tab[0])))
/* SensorDrive mode 11 (4K) fps slot 4 (23.98) u16: frame = VD * HD + FA28 / 3 ticks of 20 ns = 1001/24000 s */
static const struct { uint32_t rom; uint16_t old, nw; } fr_sd[] = {
    { 0xE1C76626, 1444, FR_HD  },   /* HD */
    { 0xE1C75E06, 1444, FR_VD  },   /* VD */
    { 0xE1C7641E, 1409, FR_RPS },   /* RPS */
    { 0xE1C7682E,  842, 230    },   /* FA28 */
};
#define FR_NSD 4

static uint32_t fr_base;
static int fr_drows, fr_planned;
static volatile int fr_applied, fr_flag_on;
static char fr_why[32];                 /* last plan's refusal ("" = ok) */

static void fr_log_(const char *fmt, ...)
{
    char b[200];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), lt_get(fmt), ap);
    va_end(ap);
    if (n <= 0) return;
    FILE *f = FIO_CreateFileOrAppend(FR_LOG);
    if (f) { FIO_WriteFile(f, b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1); FIO_CloseFile(f); }
}
#define fr_log(fmt, ...) fr_log_(LT(fmt), ##__VA_ARGS__)   /* text in ML/data/logtext.bin */

static int fr_ram_ok(uint32_t a) { return a >= 0x40001000 && a < 0x7f000000 && !(a & 3); }
static int fr_mode(void) { return MEM(FR_STATE + 0xc); }
static int fr_hd(void) { return MEM(FR_SDRV + 0x78) & 0xFFFF; }
static uint32_t fr_ram(uint32_t rom) { return MEM(fr_base + (rom - FR_FROM)); }
static uint16_t fr_ram16(uint32_t rom) { return *(volatile uint16_t *)(fr_base + (rom - FR_FROM)); }
static uint32_t fr_old(int i) { return fr_tab[i].rom == FR_224C ? 0x8A7 + (uint32_t)fr_drows : fr_tab[i].old; }
static uint32_t fr_new(int i) { return fr_tab[i].rom == FR_224C ? (0x8A7 + (uint32_t)fr_drows) / 2 : fr_tab[i].nw; }

/* through the cached alias, cleaned, so cached and uncached readers both see it (afoff4k_r.c / tall4k_r.c) */
static void fr_put32(uint32_t rom, uint32_t v)
{
    volatile uint32_t *unc = (volatile uint32_t *)(fr_base + (rom - FR_FROM));
    uint32_t *c = (uint32_t *)((uint32_t)unc & ~0x40000000);
    *c = v; romremap_flush(c, 4);
    if (*unc != v) *unc = v;
}
static void fr_put16(uint32_t rom, uint16_t v)
{
    volatile uint16_t *unc = (volatile uint16_t *)(fr_base + (rom - FR_FROM));
    uint16_t *c = (uint16_t *)((uint32_t)unc & ~0x40000000);
    *c = v; romremap_flush(c, 2);
    if (*unc != v) *unc = v;
}
static void fr_put_ae(uint32_t v) { uint32_t *c = (uint32_t *)FR_AELINE; *c = v; romremap_flush(c, 4); }

/* DAF flag code halfword, checked from cpu1 (up to 3 probes: the first can read stale) */
static int fr_flagfn(int on)
{
    uint8_t *r = romremap_ram(FR_FLAGFN);
    if (!r) return -1;
    uint16_t want = on ? FR_FLAG_NEW : FR_FLAG_OLD;
    int rc = -1, cpu = -1, calls = 0; uint32_t seen = 0;
    for (int k = 0; k < 3; k++)
    {
        if (*(volatile uint16_t *)r != want) { *(volatile uint16_t *)r = want; romremap_flush(r, 2); }
        _sync_caches();
        rc = romremap_cpu1(FR_FLAGFN, &cpu, &seen, &calls);
        fr_log(" flag %x try %d: cpu0 %x cpu1 %x rc %x\n", want, k, *(volatile uint16_t *)FR_FLAGFN, (int)(seen & 0xFFFF), rc);
        if (!rc && (uint16_t)seen == want && *(volatile uint16_t *)FR_FLAGFN == want) return 0;
        msleep(20);
    }
    return -2;
}

/* read-only checks in running 4K (mode 12), before tall4k or fr_task writes anything. drows = taller rows (0 = normal
 * 4K). NULL = ok, else a short reason (menu / NotifyBox) */
const char *fro_plan(int drows)
{
    fr_planned = 0; fr_drows = drows;
    uint32_t sd = MEM(FR_SDRV + 0x6c);
    int slot = MEM(FR_SDRV + 0x70), m = fr_mode(), bad = 0, rod = 1110 + drows / 2;
    const char *why = 0;
    fr_base = sd - (FR_SDTBL - FR_FROM);
    fr_log("plan +%d: mode %d slot %d HD %d af %x\n", drows, m, slot, fr_hd(), af_mode);
    if (!is_manual_focus()) why = "lens on AF";
    else if (m != 12 || slot != 4) why = "needs 4K 23.98p";
    else if (!fr_ram_ok(sd) || !fr_ram_ok(fr_base)) why = "SensorDrive pointer";
    else
    {
        for (int i = 0; i < 16; i++) if (MEM(sd + i * 4) != MEM(FR_SDTBL + i * 4)) bad++;
        for (int i = 0; i < FR_N; i++)
            if (fr_ram(fr_tab[i].rom) != fr_tab[i].old || MEM(fr_tab[i].rom) != fr_tab[i].old)
            { bad++; fr_log(" %x %x\n", (int)fr_tab[i].rom, (int)fr_ram(fr_tab[i].rom)); }
        for (int i = 0; i < FR_NSD; i++)
            if (fr_ram16(fr_sd[i].rom) != fr_sd[i].old || *(volatile uint16_t *)fr_sd[i].rom != fr_sd[i].old)
            { bad++; fr_log(" %x %d\n", (int)fr_sd[i].rom, fr_ram16(fr_sd[i].rom)); }
        if (fr_ram16(FR_SETP) != 969 || fr_ram16(FR_ROD) != 1110 || fr_hd() != 1444) bad++;
        if (MEM(FR_AELINE) != 28880 || MEM(FR_AELINE_ROM) != 28880) bad++;
        if (*(volatile uint16_t *)FR_FLAGFN != FR_FLAG_OLD || *(volatile uint16_t *)FR_P2FN != 0x280B) bad++;
        if (bad) why = "Canon values differ";
        else if (FR_VD - rod < 45 || rod > FR_RPS - 10) why = "frame too tall";
        else if (romremap_init()) why = "ROM remap failed";
        else if (!romremap_ram(FR_FLAGFN)) why = "remap page missing";
    }
    fr_log("plan: %s (%d differ), ROD %d\n", why ? why : "ok", bad, rod);
    snprintf(fr_why, sizeof(fr_why), "%s", why ? why : "");
    if (!why) fr_planned = 1;
    return why;
}

/* magnify active only. Plain stores of fixed values, safe to repeat (tall4k re-applies a lost write) */
void fro_apply(void)
{
    if (!fr_planned) return;
    uint8_t *r = romremap_ram(FR_FLAGFN);
    if (r) { *(volatile uint16_t *)r = FR_FLAG_NEW; romremap_flush(r, 2); }
    fr_flag_on = fr_applied = 1;
    for (int i = 0; i < FR_N; i++) fr_put32(fr_tab[i].rom, fr_new(i));
    for (int i = 0; i < FR_NSD; i++) fr_put16(fr_sd[i].rom, fr_sd[i].nw);
    fr_put_ae(20 * FR_HD);
    _sync_caches();
}

/* after fro_apply, still in magnify: 0 = every word as planned and cpu1 runs the flag patch */
int fro_verify(void)
{
    int bad = 0;
    for (int i = 0; i < FR_N; i++) if (fr_ram(fr_tab[i].rom) != fr_new(i)) bad++;
    for (int i = 0; i < FR_NSD; i++) if (fr_ram16(fr_sd[i].rom) != fr_sd[i].nw) bad++;
    if (MEM(FR_AELINE) != 20 * FR_HD) bad++;
    int fl = fr_flagfn(1);
    fr_log(" applied: %d differ, flag %d; 224C %x HD %d VD %d AE %d\n", bad, fl, (int)fr_ram(FR_224C), fr_ram16(0xE1C76626), fr_ram16(0xE1C75E06), (int)MEM(FR_AELINE));
    return bad || fl;
}

/* magnify active, or the 4K path not running. Returns the number of words not back at Canon's (or tall4k's) value */
int fro_restore(void)
{
    if (!fr_applied && !fr_flag_on) return 0;
    for (int i = 0; i < FR_NSD; i++) fr_put16(fr_sd[i].rom, fr_sd[i].old);
    fr_put_ae(28880);
    for (int i = FR_N - 1; i >= 0; i--) fr_put32(fr_tab[i].rom, fr_old(i));
    int fl = fr_flagfn(0);
    int bad = 0;
    for (int i = 0; i < FR_N; i++) if (fr_ram(fr_tab[i].rom) != fr_old(i)) bad++;
    for (int i = 0; i < FR_NSD; i++) if (fr_ram16(fr_sd[i].rom) != fr_sd[i].old) bad++;
    if (MEM(FR_AELINE) != 28880) bad++;
    fr_applied = fr_flag_on = 0;
    fr_log(" restored: %d differ, flag %d\n", bad, fl);
    return bad + (fl != 0);
}

void fro_marker(int on)
{
    if (on) { FILE *f = FIO_CreateFile(FR_PND); if (f) { FIO_WriteFile(f, "fr", 2); FIO_CloseFile(f); } }
    else FIO_RemoveFile(FR_PND);
}

/* ---- normal 4K (RAW video (R)): switch, hold, end ---- */
extern int tall4k_zoom(int z);          /* tall4k_r.c: PROP_LV_DISPSIZE request, -1 = property not seen yet */
extern const char *tall4k_nomag(void);  /* tall4k_r.c: why Canon didn't magnify (logged to TALL4K.TXT) */
extern int tall4k_fast_held(void);
extern int tall4k_busy(void);
extern int t4_pmode;
extern int rawvideo_on(void);           /* rectest_r.c: RAW video (R) ON */
extern int rawrec_running(void);
extern int ml_started;

static volatile int fr_running, fr_held, fr_soon, fr_suspend, fr_key_pend;
static char fr_result[32];

static uint32_t fr_vhash(void)          /* LV picture hash: changes while the screen updates (afoff4k_r.c) */
{
    struct vram_info *v = get_yuv422_vram();
    if (!v || !v->vram || v->pitch <= 0 || v->height < 16) return 0;
    uint32_t h = 0x811C9DC5;
    for (int r = 1; r <= 3; r++)
    {
        const volatile uint32_t *p = (const volatile uint32_t *)(v->vram + (v->height * r / 4) * v->pitch);
        for (int i = 0; i < v->pitch / 4; i += 7) h = (h ^ p[i]) * 0x01000193;
    }
    return h;
}
static int fr_wait_mode(int want, int ms)
{
    for (int t = 0; t < ms; t += 20) { if (fr_mode() == want) return 1; msleep(20); }
    return fr_mode() == want;
}
/* magnify x5, settle, act (apply / restore), magnify off. 0 done, 1 no magnify (nothing written), 2 act failed (Canon's
 * values back), 3 no return to 4K (values handled in magnify) */
static int fr_detour(int on)
{
    for (int k = 0; k < 2 && fr_mode() != 13; k++) { if (tall4k_zoom(5)) return 1; fr_wait_mode(13, 3000); }
    if (fr_mode() != 13) return 1;
    msleep(200);
    if (fr_mode() != 13) return 1;
    int bad = 0;
    if (on) { fro_apply(); bad = fro_verify(); if (bad) fro_restore(); }
    else fro_restore();
    msleep(700);
    for (int k = 0; k < 2 && fr_mode() != 12; k++) { tall4k_zoom(1); fr_wait_mode(12, 3000); }
    if (fr_mode() != 12) return 3;
    return bad ? 2 : 0;
}

static void fr_task(void *unused)
{
    int rc, chg = 0;
    uint32_t tstop = 0, tslot = 0, tretry = 0;
    int afwarn = 0, ending = 0;
    fr_result[0] = 0;
    fr_log("=== fast readout v5.120 at %d ms\n", (int)get_ms_clock());
    const char *why = fro_plan(0);
    if (why) { snprintf(fr_result, sizeof(fr_result), "%s", why); fr_suspend = 1; goto out; }
    {
        int c = -1, n = 0; uint32_t v = 0;
        int r = romremap_cpu1(FR_FLAGFN, &c, &v, &n);
        fr_log("cpu1 remap: rc %x cpu %d flag %x\n", r, c, (int)(v & 0xFFFF));
        if (r || (uint16_t)v != FR_FLAG_OLD) { snprintf(fr_result, sizeof(fr_result), "cpu1 switch failed"); fr_suspend = 1; goto out; }
    }
    fro_marker(1);
    NotifyBox(3000, "Fast readout: switching...");
    rc = fr_detour(1);
    fr_log("switch: rc %d mode %d HD %d flag %d LvCtrl %d/%d/%d\n", rc, fr_mode(), fr_hd(), (int)MEM(FR_FLAG),
           (int)MEM(FR_LVCP), (int)MEM(FR_LVCP + 4), (int)MEM(FR_LVCP + 8));
    if (rc == 3 && fr_applied) fro_restore();   /* still in magnify */
    if (rc)
    {
        snprintf(fr_result, sizeof(fr_result), "%s", rc == 1 ? tall4k_nomag() : rc == 2 ? "check failed" : "magnify stuck");
        if (rc == 1 && lv_dispsize != 1) tall4k_zoom(1);   /* a late magnify: nothing was written, back to x1 */
        fro_marker(0); fr_suspend = 1; goto out;
    }
    {   /* the rebuilt 4K path: picture still updating, Canon took the line */
        uint32_t h0 = fr_vhash();
        for (int i = 1; i <= 20; i++)
        {
            msleep(100);
            uint32_t h = fr_vhash();
            if (h != h0) { chg++; h0 = h; }
            if (i % 10 == 0) fr_log(" +%d ms: mode %d HD %d flag %d, picture %d\n", i * 100, fr_mode(), fr_hd(), (int)MEM(FR_FLAG), chg);
        }
    }
    if (fr_hd() != FR_HD || MEM(FR_FLAG) != 0 || !chg)
    {
        fr_log("came up wrong: ending\n");
        snprintf(fr_result, sizeof(fr_result), "came up wrong");
        fr_suspend = 1; ending = 1;
    }
    else
    {
        fro_marker(0);
        fr_held = 1;
        fr_log("HOLD\n");
        NotifyBox(4000, "Fast readout ON: manual focus only");
    }
    while (1)
    {
        msleep(50);
        uint32_t now = get_ms_clock();
        int m = fr_mode();
        if (!lv || (m != 12 && m != 13))
        {   /* the 4K path is not running: Canon's values can go back at once */
            if (!tstop) tstop = now;
            else if (now - tstop > 300)
            {
                fro_restore(); fro_marker(0);
                fr_log("LV left 4K (%d %d): restored\n", lv, m);
                snprintf(fr_result, sizeof(fr_result), "LV left 4K");
                break;
            }
            continue;
        }
        tstop = 0;
        if (m == 13) continue;          /* magnify (focus check): Canon rebuilds 4K from the patched lists on exit */
        int busy = RECORDING || rawrec_running();
        if (!ending)
        {
            if (MEM(FR_SDRV + 0x70) != 4) { if (!tslot) tslot = now; else if (now - tslot > 300 && !busy) { fr_log("slot %d\n", (int)MEM(FR_SDRV + 0x70)); ending = 1; } }
            else tslot = 0;
            if (!is_manual_focus())
            {
                if (!busy) { fr_log("lens AF %x\n", af_mode); ending = 1; }
                else if (!afwarn) { afwarn = 1; fr_log("lens AF %x in REC\n", af_mode); NotifyBox(5000, "Lens on AF: fast readout ends after REC"); }
            }
            if (!busy && !gui_menu_shown())
            {
                if (!fro_on || !rawvideo_on() || t4_pmode) { fr_log("setting\n"); ending = 1; }
                else if (CURRENT_GUI_MODE) { fr_log("Canon screen %d\n", (int)CURRENT_GUI_MODE); ending = 1; }
                else if (fr_key_pend) { fr_log("key %x\n", fr_key_pend); ending = 1; }
            }
            if (ending) fr_held = 0;    /* keys are held back from here (switching) */
        }
        if (!ending || busy || gui_menu_shown() || now < tretry) continue;
        fro_marker(1);
        NotifyBox(3000, "Fast readout: normal 4K...");
        rc = fr_detour(0);
        fr_log("end: rc %d mode %d HD %d flag %d applied %d\n", rc, fr_mode(), fr_hd(), (int)MEM(FR_FLAG), fr_applied);
        fro_marker(0);
        if (!fr_applied) break;
        tretry = get_ms_clock() + 5000;   /* Canon refused magnify: values stay, try again */
        NotifyBox(5000, "Fast readout: can't end yet (%s)", tall4k_nomag());
    }
out:
    fr_held = 0;
    fr_log("end: %s\n", fr_result[0] ? fr_result : "normal 4K");
    if (fr_suspend) NotifyBox(8000, "Fast readout paused: %s", fr_result);
    else if (!fr_key_pend) NotifyBox(3000, "Fast readout off: normal 4K, AF back");
    fr_running = 0;
    if (fr_key_pend)
    {
        int k = fr_key_pend; fr_key_pend = 0;
        msleep(300);
        fake_simple_button(k);
    }
}

/* rectest's status loop, every 250 ms. Starts fr_task after 2 s of idle 4K 23.98p movie LV (RAW video ON, lens MF) */
void fro_tick(void)
{
    static int booted, last_on, last_mf, lastwhy = -1;
    static uint32_t t_start, idle_since, t_end;
    if (!ml_started) return;
    uint32_t now = get_ms_clock();
    if (!t_start) { t_start = now; return; }
    if (!booted)
    {
        if (now - t_start < 2000) return;
        booted = 1;
        uint32_t sz = 0;
        if (FIO_GetFileSize(FR_PND, &sz) == 0)
        {
            fr_log("=== boot: crash marker: Fast readout OFF\n");
            FIO_RemoveFile(FR_PND);
            fro_on = 0;
            NotifyBox(10000, "Fast readout OFF: froze at last switch");
        }
        last_on = fro_on; last_mf = is_manual_focus();
    }
    if (fro_on != last_on || is_manual_focus() != last_mf) { last_on = fro_on; last_mf = is_manual_focus(); fr_suspend = 0; idle_since = 0; }
    fr_soon = 0;
    if (fr_running) { t_end = now; idle_since = 0; return; }
    if (!fro_on || !rawvideo_on() || t4_pmode || fr_suspend || tall4k_busy()) { idle_since = 0; return; }
    if (now - t_end < 1000) { idle_since = 0; return; }
    int m = fr_mode(), slot = MEM(FR_SDRV + 0x70);
    int why = !lv ? 1 : m != 12 ? 2 : slot != 4 ? 3 : !is_manual_focus() ? 4 : gui_menu_shown() ? 5
              : CURRENT_GUI_MODE ? 100 + CURRENT_GUI_MODE : (rawrec_running() || RECORDING) ? 6 : lv_dispsize != 1 ? 7 : 0;
    if (why)
    {
        if (why != lastwhy && why != 6 && why != 5) fr_log("wait %d\n", why);   /* 5 menu, 6 recording: no card writes */
        lastwhy = why; idle_since = 0; return;
    }
    lastwhy = 0;
    fr_soon = 1;
    if (!idle_since) { idle_since = now; return; }
    if (now - idle_since < 2000) return;
    idle_since = 0;
    fr_running = 1; fr_key_pend = 0;
    task_create("fastro", 0x1d, 0x1000, fr_task, 0);
}

int fro_busy(void) { return fr_running; }
int fro_switching(void) { return fr_running && !fr_held; }   /* v5.124: the magnify detour only, not the hold (overlays, rawlv) */

/* rectest's key handler, before anything else: Canon screens and REC wait for a switch; MENU / PLAY / Q end the hold
 * first (re-sent afterwards), as tall4k_keys */
int fro_keys(int k)
{
    if (gui_menu_shown()) return 1;
    int canon = k == BGMT_MENU || k == BGMT_PLAY || k == BGMT_PRESS_SET;
    if (fr_running && !fr_held && (canon || k == 0x20)) { NotifyBox(2000, "Fast readout: switching, wait"); return 0; }
    if (k == 0x20 && !fr_running && fr_soon) { NotifyBox(2000, "Fast readout: switching, wait"); return 0; }
    if (!fr_held || !canon) return 1;
    if (rawrec_running() || RECORDING) { NotifyBox(2000, "Stop recording first"); return 0; }
    if (!fr_key_pend) { fr_key_pend = k; NotifyBox(3000, "Fast readout: normal 4K first..."); }
    return 0;
}

int fro_held(void) { return fr_held || tall4k_fast_held(); }

MENU_UPDATE_FUNC(fro_menu_update)
{
    if (!fro_on) return;
    if (fro_held()) { MENU_SET_VALUE("ON, active"); MENU_SET_RINFO("MF only"); }
    if (!is_manual_focus()) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Lens on AF (af_mode %d): set the lens to MF.", af_mode);
    else if (t4_pmode == 3 || t4_pmode == 4) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not in Wide: its line is already longer.");
    else if (fr_suspend) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Paused: %s. OFF and ON retries.", fr_result);
    else if (!fro_held() && fr_why[0]) MENU_SET_WARNING(MENU_WARN_ADVICE, "Last try: %s.", fr_why);
    else MENU_SET_WARNING(MENU_WARN_ADVICE, "%s", "4K 23.98p, MF only. ~12% less rolling shutter.");   /* v5.120: % in the arg, not the format */
}

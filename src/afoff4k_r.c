/* R: Debug > 4K AF-off stage / 4K AF-off test (EOS R 1.8.0, v5.108). Personal research tool, R_TESTS builds only,
 * not for upstream.
 *
 * Card t_6215ae9b, stage C (desk ~/ml/ghidra/notes/readout-d2-desk.md sections 3 and 7). Question: does Canon's 4K
 * movie readout (m_SensorMode 12, SensorDrive mode 11, HD 1444 = 28.88 us per 2 rows) run cleanly with the dual-pixel
 * AF data switched OFF? The 4K line carries 167 units of AF sub-pixel data (23 %); switching it off is the first step
 * towards a faster 4K line (stage D: HD 1444 -> 1110, ~24 ms picture instead of 31.2 ms, NOT in this tool). This tool
 * changes no clock, no size, no frame rate: only which data the sensor sends per line and what the receiver expects.
 * Dual-pixel AF is dead while applied (lens on MF): Canon's AF code reads data that no longer exists.
 *
 * Stages (plain int, OFF = 0 at every power-on; one stage per power-on):
 *   0 control: the magnify detour, nothing written.
 *   1 AF flag only: one code halfword of FUN_e06c2842 (0xE06C2844 cmp r0,#9 -> cmp r0,#12, through the ROM remap page,
 *     checked from cpu1): m_SensorMode 12 gets ImageSequence DAF flag 0 (as HFR / flicker modes), so LV_MdChg2A does
 *     not send the DAF receiver list. While patched only HFR REC (mode 9) loses its flag 0 (never reached from 4K).
 *   2 C-core: + the 10 list words that turn the A sub-pixel output off (sensor 0x60, D0411188, D0510B34, D0510820-82C,
 *     D041111C / D04111B4 bit 16, D041224C no-A rule floor((h+1)/2) = 0x453).
 *   3 C: C-core + the 10 single-slot pulse-schedule words (sensor 0x53, 0x5b-0x5d, 0xda-0xe0, 0xfe, 0x127; Canon's
 *     still list as the template). Only after stage 2 was clean.
 * Every patched list is used by m_SensorMode 12 only [ROM, desk section 4]; written into the RAM list blob while
 * magnify (mode 13, its own list indices) runs, sent by Canon's own 13 -> 12 mode change (as the camera-proven 4K
 * HD 1460/1500 changes), and put back only in magnify. Never written live.
 *
 * Run: 4K 23.98p movie LV, lens on MF, RAW video / HFR raw / 4K tall/wide OFF, not recording. Debug > 4K AF-off test
 * SET arms (checks only: RAM lists == ROM, remap up). Press MAGNIFY: the stage is applied; leave magnify: Canon
 * rebuilds 4K with it. Heartbeat lines every 50 ms for 2 s, then every 1 s (mode, flag, SensorDrive, LvCtrlParam,
 * MEM1, LV picture hash = is the screen still updating), card LED blinks for 40 s (if it stops blinking in a freeze,
 * the whole body hung; if it keeps blinking, only Canon's LV path stuck). ~5 s after the rebuild one raw frame of
 * the 4K readout (every 4th row, 14-bit, ML/LOGS/AF4K<stage>_nn.BIN, TL4K header for ghidra/scripts/t4dump.py) for
 * the split / black-level check. SET again + MAGNIFY ends it (values back in magnify). LV stopping / another sensor
 * mode for 0.3 s restores at once. Log: ML/LOGS/AFOFF4K.TXT (appended and closed at every line). Nothing touches ROM
 * or flash; a power cycle clears everything. */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "gui.h"
#include "mem.h"
#include "propvalues.h"
#include "property.h"
#include "config.h"
#include "vram.h"
#include "romremap_r.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define A4_LOG      "ML/LOGS/AFOFF4K.TXT"
#define A4_STATE    0xef24              /* ImageSequence: +0xc m_SensorMode (12 = 4K movie, 13 = magnify), +0x14, +0x3c, +0x40 DAF flag */
#define A4_FLAG     (A4_STATE + 0x40)
#define A4_SDRV     0xcfd4              /* +0x6c SensorDrive table pointer, +0x70 fps slot, +0x78 HD, +0x8c */
#define A4_LVCP     0x5825c             /* LvCtrlParam {VD, ROD, RPS} (desk D2 section 7) */
#define A4_PATH     0x133CC             /* Mem1Path: +0x10 w, +0x14 h, +0x1c, +0x40 tap, +0x58 buffer, +0x64.. pack cfg */
#define A4_BUF      0x28EEA940          /* MEM1 buffer (rectest_r.c RT_BUF) */
#define A4_FROM     0xE1C60000u
#define A4_SDTBL    0xE1C75CE0u
#define A4_FLAGFN   0xE06C2844u         /* FUN_e06c2842: cmp r0,#9 (Thumb 0x2809) -> cmp r0,#12 (0x280C) */
#define A4_FLAG_OLD 0x2809
#define A4_FLAG_NEW 0x280C
#define A4_P2FN     0xE06C284Cu         /* fhdfast_r.c's site (cmp #0xb, 0x280b): must be Canon's too */

/* {ROM address, Canon value [ROM], stage-C value}: desk D2 replay readout/d2/replay_4k_afoff.py "all 31 match";
 * this table is replayed against ROM0 by ghidra/notes/readout/d2/afoff4k_src_replay.py (parses this file) */
struct a4_w { uint32_t rom, old, nw; };
static const struct a4_w a4_tab[] = {
    /* core (stage 2): A sub-pixel data off */
    { 0xE1C62070, 0x18010154, 0x18000FFF },   /* S1  sensor 0x60 (k5 w18): A slot off */
    { 0xE1C689AC, 0x000000A7, 0x00000000 },   /* E1  D0411188 (D0411 idx 8): blank 0 */
    { 0xE1C684BC, 0x00000151, 0x00000000 },   /* E2  D0510B34 (idx 8) */
    { 0xE1C67A84, 0x0000015C, 0x00000000 },   /* E3a D0510820 (idx 8) */
    { 0xE1C67A8C, 0x0000015C, 0x00000000 },   /* E3b D0510824 */
    { 0xE1C67A94, 0x0000015C, 0x00000000 },   /* E3c D0510828 */
    { 0xE1C67A9C, 0x0000015C, 0x00000000 },   /* E3d D051082C */
    { 0xE1C6899C, 0x00018000, 0x00008000 },   /* E4a D041111C: bit 16 = A enable */
    { 0xE1C689B4, 0x00018000, 0x00008000 },   /* E4b D04111B4 */
    { 0xE1C68994, 0x000008A7, 0x00000453 },   /* E5  D041224C: no-A rule floor((h+1)/2), h+1 = 2215 (h+1 with A off hung in P2 stage 5) */
    /* schedule (stage 3): single-slot 1:1 pulses, Canon's still list as the template */
    { 0xE1C6205C, 0x14C102BE, 0x14C001EC },   /* S2  0x53 */
    { 0xE1C62064, 0x16CB610F, 0x16FFFFFF },   /* S3  0x5b: slot B off */
    { 0xE1C62068, 0x1713E0B2, 0x170D517F },   /* S4  0x5c */
    { 0xE1C6206C, 0x174868B0, 0x177FF97D },   /* S5  0x5d */
    { 0xE1C62108, 0x368EFA06, 0x36BFFFFF },   /* S6  0xda: slot B off */
    { 0xE1C6210C, 0x373FFFFF, 0x37086934 },   /* S7  0xdc */
    { 0xE1C62110, 0x378EFA06, 0x37BFFFFF },   /* S8  0xde: slot B off */
    { 0xE1C62114, 0x380EFA06, 0x38086934 },   /* S9  0xe0 */
    { 0xE1C62128, 0x3F9149DA, 0x3FBFFFFF },   /* S10 0xfe */
    { 0xE1C62144, 0x49D15AB2, 0x49FFFFFF },   /* S11 0x127: slot-B last pulse off */
};
#define A4_NCORE 10
#define A4_N ((int)(sizeof(a4_tab) / sizeof(a4_tab[0])))
#define A4_TG_ROM 0xE1C672ECu           /* TG 0xD0406198 idx 8 (HD-1 0x5A3): logged, not written (no clock change) */

static volatile int a4_state;           /* 0 idle, 1 armed (wait magnify), 2 applied (wait 4K), 3 held, 4 ending (wait magnify), 5 restored (wait 4K) */
static volatile int a4_req_end, a4_alive, a4_flag_on, a4_applied, a4_led_run;
static int a4_stage = 0;                /* plain int: 0 at every power-on */
static char a4_result[48];
static uint32_t a4_base;
static int a4_nw;                       /* words written by the running stage */
extern int t4_pmode;                    /* tall4k_r.c: 4K tall/wide (R) (CONFIG_INT t4.mode) */
extern int tall4k_active(void);

static void a4_log(const char *fmt, ...)
{
    char b[320];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    FILE *f = FIO_CreateFileOrAppend(A4_LOG);
    if (f) { FIO_WriteFile(f, b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1); FIO_CloseFile(f); }
}

static int a4_ram_ok(uint32_t a) { return a >= 0x40001000 && a < 0x7f000000 && !(a & 3); }
static uint32_t a4_mode(void) { return MEM(A4_STATE + 0xc); }
static uint32_t a4_ram(uint32_t rom) { return MEM(a4_base + (rom - A4_FROM)); }

/* write one word through the cached alias and clean it, so cached and uncached readers both see it (as fhdfast_r.c) */
static void a4_put32(uint32_t rom, uint32_t v)
{
    volatile uint32_t *unc = (volatile uint32_t *)(a4_base + (rom - A4_FROM));
    uint32_t *c = (uint32_t *)((uint32_t)unc & ~0x40000000);
    *c = v;
    romremap_flush(c, 4);
    if (*unc != v) *unc = v;
}

/* LV picture hash (hfrc1_r.c v5.102): changes while the screen updates */
static uint32_t a4_vhash(void)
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

/* F1: DAF flag. FUN_e06c2842 (every sensor mode change) stores ImageSequence+0x40 = 0 for modes 9/10/11, 1 otherwise;
 * LV_MdChg2A sends the DAF receiver list only when it is 1. cmp #9 -> cmp #12: mode 12 takes the 0 branch, mode 9
 * (HFR REC) loses it while patched. cpu1 probe with up to 2 re-probes (v5.68 lesson: the first probe can read stale). */
static int a4_flagfn(int on)
{
    uint8_t *r = romremap_ram(A4_FLAGFN);
    if (!r) return -1;
    uint16_t want = on ? A4_FLAG_NEW : A4_FLAG_OLD;
    int rc = -1, cpu = -1, calls = 0; uint32_t seen = 0;
    for (int k = 0; k < 3; k++)
    {
        if (*(volatile uint16_t *)r != want) { *(volatile uint16_t *)r = want; romremap_flush(r, 2); }
        _sync_caches();
        rc = romremap_cpu1(A4_FLAGFN, &cpu, &seen, &calls);
        a4_log("  F1 flag fn %s, probe %d: cpu0 view %x, cpu1 rc %x cpu %d calls %d view %x, flag now %d\n", on ? "ON" : "off", k,
               *(volatile uint16_t *)A4_FLAGFN, rc, cpu, calls, (int)(seen & 0xFFFF), (int)MEM(A4_FLAG));
        if (!rc && (uint16_t)seen == want && *(volatile uint16_t *)A4_FLAGFN == want) return 0;
        msleep(20);
    }
    return -2;
}

/* checks only, no writes: 0 = ok */
static int a4_check(void)
{
    uint32_t sd = MEM(A4_SDRV + 0x6c);
    a4_base = sd - (A4_SDTBL - A4_FROM);
    a4_log("  sdrv table ptr %x -> list blob base %x (camera-known 414ff800), mode %d slot %d HD %d, MEM1 %dx%d\n", (int)sd, (int)a4_base,
           (int)a4_mode(), (int)MEM(A4_SDRV + 0x70), (int)MEM(A4_SDRV + 0x78), (int)MEM(A4_PATH + 0x10), (int)MEM(A4_PATH + 0x14));
    if (!a4_ram_ok(sd) || !a4_ram_ok(a4_base)) { snprintf(a4_result, sizeof(a4_result), "sdrv ptr %x unexpected", (int)sd); return -1; }
    for (int i = 0; i < 16; i++)
        if (MEM(sd + i * 4) != MEM(A4_SDTBL + i * 4)) { snprintf(a4_result, sizeof(a4_result), "sdrv table != ROM at %d", i); return -2; }
    int bad = 0;
    for (int i = 0; i < A4_N; i++)
    {
        uint32_t v = a4_ram(a4_tab[i].rom);
        if (v != a4_tab[i].old || MEM(a4_tab[i].rom) != a4_tab[i].old)
        { bad++; a4_log("  CHECK %x: RAM %x, ROM %x, expected %x\n", (int)a4_tab[i].rom, (int)v, (int)MEM(a4_tab[i].rom), (int)a4_tab[i].old); }
    }
    if ((MEM(A4_SDRV + 0x78) & 0xFFFF) != 1444) { bad++; a4_log("  CHECK HD %d, expected 1444 (4K movie)\n", (int)MEM(A4_SDRV + 0x78)); }
    if (a4_ram(A4_TG_ROM) != 0x5A3) { bad++; a4_log("  CHECK TG %x, expected 5a3\n", (int)a4_ram(A4_TG_ROM)); }
    if (*(volatile uint16_t *)A4_FLAGFN != A4_FLAG_OLD) { bad++; a4_log("  CHECK flag fn halfword %x, expected %x\n", *(volatile uint16_t *)A4_FLAGFN, A4_FLAG_OLD); }
    if (*(volatile uint16_t *)A4_P2FN != 0x280b) { bad++; a4_log("  CHECK P2 flag site %x, expected 280b (FHD fast test active?)\n", *(volatile uint16_t *)A4_P2FN); }
    if (bad) { snprintf(a4_result, sizeof(a4_result), "%d values differ (see log)", bad); return -3; }
    if (romremap_init()) { snprintf(a4_result, sizeof(a4_result), "ROM remap: %s", romremap_stage()); a4_log("  romremap failed: %s\n", romremap_stage()); return -4; }
    if (!romremap_ram(A4_FLAGFN)) { snprintf(a4_result, sizeof(a4_result), "remap lacks flag fn page"); return -5; }
    return 0;
}

static void a4_restore(void)
{
    if (!a4_applied && !a4_flag_on) return;
    if (a4_applied) for (int i = a4_nw - 1; i >= 0; i--) a4_put32(a4_tab[i].rom, a4_tab[i].old);
    if (a4_flag_on) { if (a4_flagfn(0)) a4_log("  F1 restore: cpu1 check failed (value written anyway)\n"); a4_flag_on = 0; }
    int bad = 0;
    for (int i = 0; i < A4_N; i++) if (a4_ram(a4_tab[i].rom) != a4_tab[i].old) bad++;
    a4_applied = 0;
    a4_led_run = 0;
    a4_log("  restored: %d words back, %d differ from Canon's, flag fn %x, D041224C %x, 0x60 %x\n", a4_nw, bad,
           *(volatile uint16_t *)A4_FLAGFN, (int)a4_ram(0xE1C68994), (int)a4_ram(0xE1C62070));
}

static void a4_led_task(void *unused)
{
    for (int i = 0; i < 400 && a4_led_run; i++) { if (i & 1) info_led_off(); else info_led_on(); msleep(100); }
    info_led_off();
    a4_led_run = 0;
}

static int a4_apply(void)
{
    a4_log("  apply stage %d: about to write\n", a4_stage);
    a4_led_run = 1; task_create("af4kled", 0x1f, 0x400, a4_led_task, 0);
    if (a4_stage == 0) { a4_log("  stage 0: nothing written (control)\n"); a4_nw = 0; return 0; }
    /* F1 first: if cpu1 can't see it, nothing else is written */
    if (a4_flagfn(1)) { a4_flagfn(0); a4_log("  F1 failed: nothing applied\n"); return -1; }
    a4_flag_on = 1;
    if (a4_stage == 1) { a4_log("  stage 1: flag fn only\n"); a4_nw = 0; return 0; }
    a4_nw = a4_stage >= 3 ? A4_N : A4_NCORE;
    a4_applied = 1;
    for (int i = 0; i < a4_nw; i++) a4_put32(a4_tab[i].rom, a4_tab[i].nw);
    for (int i = 0; i < a4_nw; i++)
        if (a4_ram(a4_tab[i].rom) != a4_tab[i].nw)
        { a4_log("  VERIFY %x: %x != %x\n", (int)a4_tab[i].rom, (int)a4_ram(a4_tab[i].rom), (int)a4_tab[i].nw); a4_restore(); return -2; }
    a4_log("  applied %d list words + flag fn (stage %d), clock untouched (HD %d)\n", a4_nw, a4_stage, (int)MEM(A4_SDRV + 0x78));
    return 0;
}

static uint32_t a4_vh_last; static int a4_vh_chg;
static void a4_hb(const char *tag, int n, uint32_t t0)
{
    uint32_t vh = a4_vhash();
    if (vh != a4_vh_last) a4_vh_chg++;
    a4_vh_last = vh;
    a4_log("  %s %d: +%d ms mode %d slot %d HD %d +8c %d flag %d +3c %x +14 %x LvCtrl %d/%d/%d MEM1 %dx%d +1c %d tap %d "
           "D0510820 %x TG %x 0x60 %x vhash %x (%d changes)\n", tag, n, (int)(get_ms_clock() - t0), (int)a4_mode(), (int)MEM(A4_SDRV + 0x70),
           (int)(MEM(A4_SDRV + 0x78) & 0xFFFF), (int)MEM(A4_SDRV + 0x8c), (int)MEM(A4_FLAG), (int)MEM(A4_STATE + 0x3c), (int)MEM(A4_STATE + 0x14),
           (int)MEM(A4_LVCP), (int)MEM(A4_LVCP + 4), (int)MEM(A4_LVCP + 8), (int)MEM(A4_PATH + 0x10), (int)MEM(A4_PATH + 0x14),
           (int)MEM(A4_PATH + 0x1c), (int)MEM(A4_PATH + 0x40), (int)a4_ram(0xE1C67A84), (int)a4_ram(A4_TG_ROM), (int)a4_ram(0xE1C62070),
           (int)vh, a4_vh_chg);
}

/* one frozen raw frame of the readout: tap on (if off), 600 ms, tap off, 250 ms (buffer stops changing, crxtest_r.c),
 * every 4th row of MEM1 at Canon's tap depth, TL4K header (ghidra/scripts/t4dump.py: nsp sparse rows, step 4) */
static int a4_dumps;
static void a4_dump(void)
{
    int tap_was = MEM(A4_PATH + 0x40);
    if (!tap_was) { call("lv_save_raw", 1); msleep(600); }
    uint32_t w = MEM(A4_PATH + 0x10), h = MEM(A4_PATH + 0x14), a = MEM(A4_PATH + 0x58), pk = MEM(A4_PATH + 0x64 + 8);
    uint32_t bpp = pk == 2 ? 14 : pk == 1 ? 12 : pk == 0 ? 10 : 0, pitch = w * bpp / 8;
    call("lv_save_raw", 0);
    msleep(250);
    if (w != 4256 || h != 2214 || !bpp || (a & ~0x40000000) != A4_BUF || pitch * h > 0xFB9D90)
    {
        a4_log("  raw dump: MEM1 %dx%d %d-bit at %x not the 4K frame: not saved\n", (int)w, (int)h, (int)bpp, (int)a);
        if (tap_was) call("lv_save_raw", 1);
        return;
    }
    char fn[32]; uint32_t fsz = 0;
    for (int k = 0; k < 100; k++)
    {
        snprintf(fn, sizeof(fn), "ML/LOGS/AF4K%d_%02d.BIN", a4_stage, (a4_dumps + k) % 100);
        if (FIO_GetFileSize(fn, &fsz) != 0) { a4_dumps += k + 1; break; }
    }
    uint8_t *buf = fio_malloc(0x10000);
    FILE *f = buf ? FIO_CreateFile(fn) : 0;
    if (!f) { a4_log("  raw dump: no buffer or file\n"); if (buf) fio_free(buf); if (tap_was) call("lv_save_raw", 1); return; }
    uint32_t step = 4, nsp = (h + step - 1) / step;
    uint32_t hd[16] = { 0x4b344c54 /* "TL4K" */, w, h, bpp, pitch, 0, step, nsp, h, 0, 0x34464641 /* "AFF4" */, (uint32_t)a4_stage,
                        MEM(A4_FLAG), MEM(A4_SDRV + 0x78), a4_ram(0xE1C62070), a4_ram(0xE1C68994) };
    uint32_t t0 = get_ms_clock();
    int ok = FIO_WriteFile(f, hd, sizeof(hd)) == sizeof(hd), tot = sizeof(hd);
    uint32_t src = (a & ~0x40000000) | 0x40000000;   /* uncached */
    for (uint32_t r = 0; r < h && ok; r += step)
    {   /* rows are 7448 B: pack several rows per 64 KB write */
        uint32_t *d = (uint32_t *)buf; int n = 0;
        for (; r < h && n + (int)pitch <= 0x10000; r += step)
        {
            volatile uint32_t *sp = (volatile uint32_t *)(src + r * pitch);
            for (uint32_t i = 0; i < pitch / 4; i++) d[n / 4 + i] = sp[i];
            n += pitch;
        }
        r -= step;
        ok = FIO_WriteFile(f, buf, n) == n;
        tot += n;
    }
    FIO_CloseFile(f);
    fio_free(buf);
    if (tap_was) call("lv_save_raw", 1);
    a4_log("  raw dump %s: %dx%d %d-bit, %d rows (every %d), %d B in %d ms%s\n", fn, (int)w, (int)h, (int)bpp, (int)nsp, (int)step, tot,
           (int)(get_ms_clock() - t0), ok ? "" : ", WRITE ERROR");
    NotifyBox(4000, "4K AF-off: raw frame saved");
}

static void a4_task(void *unused)
{
    uint32_t t0 = get_ms_clock(), tstop = 0, lastm = 12, t12 = 0, tsec = 0;
    int dumped = 0, nsec = 0;
    a4_log("=== 4K AF-off test (card t_6215ae9b stage C) v5.108 stage %d at %d ms\n", a4_stage, (int)t0);
    a4_result[0] = 0; a4_vh_chg = 0; a4_vh_last = 0;
    for (int k = 0; k < 100 && gui_menu_shown(); k++) msleep(100);
    if (gui_menu_shown() || !lv) { snprintf(a4_result, sizeof(a4_result), "menu open or no LV"); goto out; }
    if (t4_pmode || tall4k_active()) { snprintf(a4_result, sizeof(a4_result), "4K tall/wide must be OFF"); goto out; }
    if (a4_mode() != 12 || RECORDING) { snprintf(a4_result, sizeof(a4_result), "needs 4K movie LV, not rec (mode %d)", (int)a4_mode()); goto out; }
    if (a4_check()) { a4_log("  checks failed: %s\n", a4_result); goto out; }
    a4_log("  checks ok (%d words, HD 1444, TG 5a3, flag fn %x): armed, waiting for magnify\n", A4_N, A4_FLAG_OLD);
    a4_hb("pre", 0, t0);
    snprintf(a4_result, sizeof(a4_result), "ARMED: press MAGNIFY");
    NotifyBox(6000, "4K AF-off %d: press MAGNIFY, then leave it", a4_stage);
    a4_state = 1;
    t0 = get_ms_clock();
    while (1)
    {
        uint32_t m = a4_mode();
        if (m != lastm && a4_state >= 2)
            a4_log("  mode %d -> %d at +%d ms (state %d, slot %d, HD %d, flag %d)\n", (int)lastm, (int)m, (int)(get_ms_clock() - t0), (int)a4_state,
                   (int)MEM(A4_SDRV + 0x70), (int)(MEM(A4_SDRV + 0x78) & 0xFFFF), (int)MEM(A4_FLAG));
        lastm = m;
        if (RECORDING && a4_state >= 2 && a4_state <= 3) { a4_log("  Canon REC started: ending\n"); a4_req_end = 1; }
        if (a4_state == 1)
        {
            if ((int)(get_ms_clock() - t0) > 120000) { snprintf(a4_result, sizeof(a4_result), "no magnify in 120 s"); a4_log("  no magnify in 120 s\n"); goto out; }
            if (m == 13)
            {
                msleep(200);
                if (a4_mode() != 13) { a4_log("  magnify left within 200 ms: not applied\n"); continue; }
                a4_log("  magnify active at +%d ms: applying\n", (int)(get_ms_clock() - t0));
                if (a4_apply()) { snprintf(a4_result, sizeof(a4_result), "apply failed (see log)"); NotifyBox(6000, "4K AF-off: apply failed"); goto out; }
                snprintf(a4_result, sizeof(a4_result), "APPLIED: leave magnify");
                NotifyBox(6000, "4K AF-off %d: leave magnify (MF only)", a4_stage);
                a4_state = 2;
            }
        }
        else if (a4_state == 2)
        {
            if (m == 12)
            {   /* heartbeat: if the body locks up, the last line shows how long this task still ran */
                t12 = get_ms_clock();
                for (int hb = 0; hb < 40; hb++) { msleep(50); a4_hb("hb", hb, t0); }
                a4_state = 3; tsec = get_ms_clock();
                a4_log("  back in 4K at +%d ms: DAF flag %d (0 = AF receiver list not sent), HD %d\n", (int)(get_ms_clock() - t0), (int)MEM(A4_FLAG),
                       (int)(MEM(A4_SDRV + 0x78) & 0xFFFF));
                snprintf(a4_result, sizeof(a4_result), "ON stage %d, flag %d: MF only", a4_stage, (int)MEM(A4_FLAG));
                NotifyBox(6000, "4K AF-off %d held: flag %d, MF only", a4_stage, (int)MEM(A4_FLAG));
            }
        }
        else if (a4_state == 3)
        {
            if (m != 12 && m != 13)          /* LV stopped / another sensor mode: the 4K path is not running */
            {
                if (!tstop) tstop = get_ms_clock();
                else if (get_ms_clock() - tstop > 300) { a4_log("  4K path stopped while held (lv %d, mode %d): restoring\n", lv, (int)m); a4_restore(); snprintf(a4_result, sizeof(a4_result), "LV stopped: restored"); goto out; }
            }
            else tstop = 0;
            if (m == 12 && get_ms_clock() - tsec >= 1000 && nsec < 120) { tsec = get_ms_clock(); a4_hb("sec", ++nsec, t0); }
            if (m == 12 && !dumped && get_ms_clock() - t12 > 5000 && !gui_menu_shown()) { dumped = 1; a4_dump(); }
            if (a4_req_end) { a4_log("  end requested: waiting for magnify\n"); a4_state = 4; a4_req_end = 0; t0 = get_ms_clock(); snprintf(a4_result, sizeof(a4_result), "ENDING: press MAGNIFY"); NotifyBox(6000, "4K AF-off: press MAGNIFY to end"); }
        }
        else if (a4_state == 4)
        {
            if (m != 12 && m != 13)
            {
                if (!tstop) tstop = get_ms_clock();
                else if (get_ms_clock() - tstop > 300) { a4_log("  LV stopped while ending (mode %d): restoring\n", (int)m); a4_restore(); snprintf(a4_result, sizeof(a4_result), "LV stopped: restored"); goto out; }
            }
            else tstop = 0;
            if (m == 13)
            {
                msleep(200);
                if (a4_mode() != 13) continue;
                a4_restore();
                a4_state = 5;
                snprintf(a4_result, sizeof(a4_result), "restored: leave magnify");
                NotifyBox(6000, "4K AF-off: restored, leave magnify");
            }
        }
        else if (a4_state == 5)
        {
            if (m == 12)
            {
                for (int hb = 0; hb < 10; hb++) { msleep(100); a4_hb("back", hb, t0); }
                a4_log("  back in normal 4K: flag %d HD %d\n", (int)MEM(A4_FLAG), (int)(MEM(A4_SDRV + 0x78) & 0xFFFF));
                snprintf(a4_result, sizeof(a4_result), "done stage %d, normal 4K", a4_stage);
                NotifyBox(5000, "4K AF-off: normal 4K, AF back");
                goto out;
            }
        }
        msleep(50);
    }
out:
    a4_log("  end: %s\n", a4_result);
    a4_state = 0;
    a4_alive = 0;
    a4_req_end = 0;
}

static void a4_select(void *priv, int delta)
{
    if (a4_alive)
    {
        if (a4_state == 1) { a4_log("  disarmed before applying\n"); a4_state = 0; snprintf(a4_result, sizeof(a4_result), "disarmed"); a4_alive = 0; return; }
        a4_req_end = 1;
        NotifyBox(3000, "4K AF-off: ending (MAGNIFY to restore)");
        return;
    }
    a4_alive = 1;
    task_create("afoff4k", 0x1e, 0x2000, a4_task, 0);
}

static MENU_UPDATE_FUNC(a4_update)
{
    MENU_SET_VALUE("%s", a4_result[0] ? a4_result : (a4_alive ? "running" : "idle"));
    if (a4_state == 3) MENU_SET_WARNING(MENU_WARN_ADVICE, "AF data off: manual focus only. SET + MAGNIFY ends it.");
}

static struct menu_entry a4_menu[] = {
    {
        .name    = "4K AF-off stage",
        .priv    = &a4_stage,
        .max     = 3,
        .choices = CHOICES("0 control", "1 AF flag only", "2 C-core (AF data off)", "3 C (+ pulse schedule)"),
        .help    = "0 nothing, 1 AF flag, 2 AF data off, 3 + pulse schedule.",
        .help2   = "One stage per power-on. 3 only after 2 was clean. 0 at power-on.",
    },
    {
        .name    = "4K AF-off test",
        .select  = a4_select,
        .update  = a4_update,
        .help    = "4K 23.98p, lens MF, ML video modes OFF. SET, MAGNIFY in, out.",
        .help2   = "SET + MAGNIFY ends. Log ML/LOGS/AFOFF4K.TXT, AF4K*.BIN.",
    },
};

static void a4_init(void *unused)
{
    menu_add("Debug", a4_menu, COUNT(a4_menu));
}

INIT_FUNC("afoff4k_r", a4_init);

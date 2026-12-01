/* R: Debug > FHD fast fps (P2 test) (EOS R 1.8.0, v5.36). Personal research tool, R_TESTS builds only, not for upstream.
 *
 * Route 2A of ~/ml/ghidra/notes/hfr-desk.md section 6a, first real step ("P2"): stay in Canon's FHD movie mode
 * (m_SensorMode 7, 2304x1290, SensorDrive mode 5 slot 0 = 59.94p, 3-of-3 row pattern, HD 1210 = 24.2 us line) and give it
 * the line set Canon ships for High Frame Rate (HD 900 = 18.0 us, dual-pixel AF readout off). VD stays 689, so the
 * frame becomes 689 x 900 x 20 ns = 12.40 ms = 80.6 fps (59.94 before) with the same 2304x1290 picture. Nothing about
 * sizes, buffers or the 3/3 row pattern changes. Dual-pixel AF is OFF in this mode (manual focus: no half-press AF, no
 * AF-ON, no touch AF): Canon's AF code reads data that no longer exists.
 *
 * Words (all verified against the ROM dump by the generator that wrote the table below; Canon's FHD value -> HFR's value):
 *   sensor list k0 (FHD) + live per-frame list lv2: 0x51 0x53 0x5b-0x5d 0x60 0x6c 0xa9 0xd3 0xd4 0xda-0xe0 0x119 0x125 0x127
 *   DIGIC: TG HD-1 (2), D0510820-82C (4), D0510B34, D0411188, D041111C / D04111B4, D041224C
 *   SensorDrive table mode 5 slot 0: HD 1210 -> 900, Cartridge / Setter us for a 12402 us frame
 *   F1: ImageSequence DAF flag 0 for FHD (LV_MdChg2A FUN_e06cbce4 then never sends the AF receiver list, as in HFR): one
 *       halfword of FUN_e06c2842 (0xE06C284C, cmp #0xb -> cmp #7) through a ROM remap page, seen by cpu1 (romremap_cpu1).
 *       The flag is logged after the FHD rebuild (ML/LOGS/FHDFAST.TXT: "back in FHD ... flag").
 * Not touched: AE line time (RAM 0x022EDE68, so exposure runs 18.0 / 24.2 = 0.74x: a second number that shows the clock
 * changed), AE frame_us table, sizes, row pattern, A window words (don't care with A off), RPS, SetP, FA28.
 *
 * Run (the rules from taller 4K, which froze once when values changed under a running path): movie mode, FHD 59.94p,
 * Canon's own AF off or manual focus, NOT recording. Debug > "FHD fast fps (P2 test)" SET arms it: only checks run (the
 * RAM lists must equal the ROM, the remap must come up). Press Canon's MAGNIFY button: while magnify is active
 * (m_SensorMode 13) the values are written, cpu1 is probed, then leave magnify: Canon rebuilds FHD with the new set.
 * Check ML/LOGS/FHDFAST.TXT (breadcrumbs appended and closed at every step) and measure the frame interval with Debug >
 * HFR tap probe (fps per mode/slot tag in ML/LOGS/HFRP.TXT; expect ~12.4 ms). SET again ends it: magnify in, the values
 * go back while magnify is active, magnify out. LV stopping (photo mode, power off) restores at once. Nothing touches
 * ROM or flash; a power cycle clears everything. */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "gui.h"
#include "mem.h"
#include "propvalues.h"
#include "property.h"
#include "config.h"
#include "romremap_r.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define F2_LOG      "ML/LOGS/FHDFAST.TXT"
#define F2_STATE    0xef24              /* +0xc m_SensorMode (7 = FHD, 13 = magnify) */
#define F2_SDRV     0xcfd4              /* +0x6c SensorDrive table pointer, +0x70 fps slot, +0x78 HD */
#define F2_FROM     0xE1C60000u
#define F2_SDTBL    0xE1C75CE0u
#define F2_FLAGFN   0xE06C284Cu         /* FUN_e06c2842: cmp r0,#0xb (Thumb 0x280b) -> cmp r0,#7 (0x2807): FHD gets DAF flag 0 like HFR */
#define F2_FLAG     0xef64              /* ImageSequence DAF flag = F2_STATE + 0x40 */
#define F2_HD_ROM   0xE1C76582u         /* SensorDrive mode 5 slot 0 HD (u16) */

struct f2_w { uint32_t rom, old, nw; };
static const struct f2_w f2_tab[] = {
    { 0xE1C61720, 0x1440225C, 0x144021C1 },
    { 0xE1C61724, 0x14C1025C, 0x14C001C1 },
    { 0xE1C6172C, 0x16CA40AE, 0x16FFFFFF },
    { 0xE1C61730, 0x171220CA, 0x170D48C1 },
    { 0xE1C61734, 0x174560C8, 0x177FF8BF },
    { 0xE1C61738, 0x1801021E, 0x18000FFF },
    { 0xE1C61758, 0x1B0A331D, 0x1B09331D },
    { 0xE1C62584, 0x1B0A331D, 0x1B09331D },
    { 0xE1C617B4, 0x2A4B9972, 0x2A4508A0 },
    { 0xE1C617C4, 0x34C00009, 0x34C0000D },
    { 0xE1C617C8, 0x3500500A, 0x3500700E },
    { 0xE1C617D0, 0x368DD9E2, 0x36BFFFFF },
    { 0xE1C617D4, 0x373FFFFF, 0x3707991A },
    { 0xE1C617D8, 0x378DD9E2, 0x37BFFFFF },
    { 0xE1C617DC, 0x3807991A, 0x3807982C },
    { 0xE1C61800, 0x465029B6, 0x467FFFFF },
    { 0xE1C61808, 0x4949F9A9, 0x4949F826 },
    { 0xE1C6180C, 0x49D03826, 0x49FFFFFF },
    { 0xE1C67184, 0x000004B9, 0x00000383 },
    { 0xE1C6718C, 0x000004B9, 0x00000383 },
    { 0xE1C67854, 0x00000226, 0x00000000 },
    { 0xE1C6785C, 0x00000226, 0x00000000 },
    { 0xE1C67864, 0x00000226, 0x00000000 },
    { 0xE1C6786C, 0x00000226, 0x00000000 },
    { 0xE1C683A4, 0x0000021B, 0x00000000 },
    { 0xE1C68704, 0x0000010C, 0x00000000 },
    { 0xE1C686F4, 0x00018000, 0x00008000 },
    { 0xE1C6870C, 0x00018000, 0x00008000 },
    { 0xE1C686EC, 0x0000050B, 0x00000285 },   /* h/2 rule (1290 / 2), no HFR source */
    { 0xE1C76C1C, 16184, 11903 },             /* SensorDrive Cartridge us: 12402 us frame - 499 */
    { 0xE1C7702C, 16584, 12303 },             /* SensorDrive Setter us: frame - 99 */
    /* stage 3 only (v5.38): the rest of what differs between Canon's FHD and HFR lists, apart from the row-count words (reg
     * 0x0b/0x10/0x11/0x14/0x1f/0x20/0x25 follow VD/height, kept) and the row pattern (0x64/0x65, kept): full list 0x1a
     * (w24/25), A window 0x6e-0x73 (w27-32), live list lv2 0x1a (w30/31), A window (w32/33), reg 0x03 (w39, 1 -> 3) */
    { 0xE1C61750, 0x1A0000D4, 0x1A0000D1 },
    { 0xE1C61754, 0x1A400842, 0x1A400847 },
    { 0xE1C6175C, 0x1B800124, 0x1B800100 },
    { 0xE1C61760, 0x1BC02311, 0x1BC02335 },
    { 0xE1C61764, 0x1C000124, 0x1C000100 },
    { 0xE1C61768, 0x1C402311, 0x1C402335 },
    { 0xE1C6176C, 0x1C800124, 0x1C800100 },
    { 0xE1C61770, 0x1CC02311, 0x1CC02335 },
    { 0xE1C625A8, 0x1A0000D4, 0x1A0000D1 },
    { 0xE1C625AC, 0x1A400842, 0x1A400847 },
    { 0xE1C625B0, 0x1C000124, 0x1C000100 },
    { 0xE1C625B4, 0x1C402311, 0x1C402335 },
    { 0xE1C625CC, 0x03040001, 0x03040003 },
};
#define F2_N2 31
#define F2_N ((int)(sizeof(f2_tab) / sizeof(f2_tab[0])))

static volatile int f2_state;           /* 0 idle, 1 armed (wait magnify), 2 applied (wait magnify out), 3 held (fast), 4 ending (wait magnify),
                                         * 5 restored (wait magnify out) */
static volatile int f2_req_end, f2_alive, f2_daf_on, f2_applied, f2_led_run;
static int f2_stage = 0;   /* v5.37 bisect: 0 control (remap + magnify detour, nothing written), 1 AF flag only, 2 full (as v5.36) */
static char f2_result[48];
static uint32_t f2_base;

static void f2_log(const char *fmt, ...)
{
    char b[200];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    FILE *f = FIO_CreateFileOrAppend(F2_LOG);
    if (f) { FIO_WriteFile(f, b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1); FIO_CloseFile(f); }
}

static int f2_ram_ok(uint32_t a) { return a >= 0x40001000 && a < 0x7f000000 && !(a & 3); }
static uint32_t f2_mode(void) { return MEM(F2_STATE + 0xc); }

/* write one word through the cached alias and clean it, so cached and uncached readers both see it (as tall4k_r.c) */
static void f2_put32(volatile uint32_t *unc, uint32_t v)
{
    uint32_t *c = (uint32_t *)((uint32_t)unc & ~0x40000000);
    *c = v;
    romremap_flush(c, 4);
    if (*unc != v) *unc = v;
}

static void f2_put16(volatile uint16_t *unc, uint32_t v)
{
    uint16_t *c = (uint16_t *)((uint32_t)unc & ~0x40000000);
    *c = v;
    romremap_flush(c, 2);
    if (*unc != (uint16_t)v) *unc = v;
}

static void f2_set(int i, uint32_t v)
{
    uint32_t a = f2_base + (f2_tab[i].rom - F2_FROM);
    f2_put32((volatile uint32_t *)a, v);
}

/* HD is a u16 field: separate path (not in the u32 table) */
static void f2_set_hd(uint32_t v)
{
    f2_put16((volatile uint16_t *)(f2_base + (F2_HD_ROM - F2_FROM)), v);
}

static uint32_t f2_get_hd(void)
{
    return *(volatile uint16_t *)(f2_base + (F2_HD_ROM - F2_FROM));
}

/* F1: DAF flag. FUN_e06c2842 (called at every sensor mode change) sets the flag (0xef24+0x40) to 0 for modes 9/10/11, 1
 * otherwise, and LV_MdChg2A sends the DAF receiver list only when it is 1. The flag fn index route (0 -> 4) is wrong:
 * FUN_e03c605e asserts for an index > 3 whenever the flag is 1. So one halfword of FUN_e06c2842 goes through the ROM
 * remap page: mode 7 (FHD) takes the "0" branch, mode 11 loses it (not used meanwhile). 0 = ok */
static int f2_flagfn(int on)
{
    uint8_t *r = romremap_ram(F2_FLAGFN);
    if (!r) return -1;
    uint16_t want = on ? 0x2807 : 0x280b;
    *(volatile uint16_t *)r = want;
    romremap_flush(r, 2);
    _sync_caches();
    int cpu = -1, calls = 0; uint32_t seen = 0;
    int rc = romremap_cpu1(F2_FLAGFN & ~3, &cpu, &seen, &calls);
    f2_log("  F1 flag fn %s: cpu0 view %x, cpu1 rc %x cpu %d calls %d view %x, flag now %d\n", on ? "ON" : "off", *(volatile uint16_t *)F2_FLAGFN,
           rc, cpu, calls, (int)seen, (int)MEM(F2_FLAG));
    if (rc || (uint16_t)seen != want || *(volatile uint16_t *)F2_FLAGFN != want) return -2;
    return 0;
}

/* checks only, no writes: 0 = ok */
static int f2_check(void)
{
    uint32_t sd = MEM(F2_SDRV + 0x6c);
    f2_base = sd - (F2_SDTBL - F2_FROM);
    f2_log("  sdrv table ptr %x -> FROM blob base %x, m_SensorMode %d slot %d HD %d\n", (int)sd, (int)f2_base, (int)f2_mode(),
           (int)MEM(F2_SDRV + 0x70), (int)MEM(F2_SDRV + 0x78));
    if (!f2_ram_ok(sd) || !f2_ram_ok(f2_base)) { snprintf(f2_result, sizeof(f2_result), "sdrv ptr %x unexpected", (int)sd); return -1; }
    for (int i = 0; i < 16; i++)
        if (MEM(sd + i * 4) != MEM(F2_SDTBL + i * 4)) { snprintf(f2_result, sizeof(f2_result), "sdrv table != ROM at %d", i); return -2; }
    int bad = 0;
    for (int i = 0; i < F2_N; i++)
    {
        uint32_t v = MEM(f2_base + (f2_tab[i].rom - F2_FROM));
        if (v != f2_tab[i].old) { bad++; f2_log("  CHECK %x: RAM %x, expected %x\n", (int)f2_tab[i].rom, (int)v, (int)f2_tab[i].old); }
    }
    if (f2_get_hd() != 1210) { bad++; f2_log("  CHECK HD %d, expected 1210\n", (int)f2_get_hd()); }
    if (*(volatile uint16_t *)F2_FLAGFN != 0x280b) { bad++; f2_log("  CHECK flag fn halfword %x, expected 280b\n", *(volatile uint16_t *)F2_FLAGFN); }
    if (bad) { snprintf(f2_result, sizeof(f2_result), "%d values differ (see log)", bad); return -3; }
    if (romremap_init()) { snprintf(f2_result, sizeof(f2_result), "ROM remap: %s", romremap_stage()); f2_log("  romremap failed: %s\n", romremap_stage()); return -4; }
    if (!romremap_ram(F2_FLAGFN)) { snprintf(f2_result, sizeof(f2_result), "remap lacks flag fn page"); return -5; }
    return 0;
}

static void f2_restore(void)
{
    if (!f2_applied && !f2_daf_on) return;
    if (f2_applied) { for (int i = F2_N - 1; i >= 0; i--) f2_set(i, f2_tab[i].old); f2_set_hd(1210); }
    if (f2_daf_on) { if (f2_flagfn(0)) f2_log("  F1 restore: cpu1 check failed (value written anyway)\n"); f2_daf_on = 0; }
    f2_applied = 0;
    f2_led_run = 0;
    f2_log("  restored: HD %d, TG %x, 0x6c %x\n", (int)f2_get_hd(), (int)MEM(f2_base + (0xE1C67184 - F2_FROM)), (int)MEM(f2_base + (0xE1C61758 - F2_FROM)));
}

/* v5.39: card LED blinker (own task, no card or Canon service): if it keeps blinking after a freeze, ML's scheduler is alive
 * and only Canon's LV/UI path is stuck; if the LED stops (lit or dark), the whole body hung. */
static void f2_led_task(void *unused)
{
    for (int i = 0; i < 400 && f2_led_run; i++) { if (i & 1) info_led_off(); else info_led_on(); msleep(100); }
    info_led_off();
    f2_led_run = 0;
}

/* v5.40 stages (all start from the 44 words of stage 3):
 *   4: line clock stays HD 1210 (skip TG HD-1, Cartridge/Setter us, SensorDrive HD)  [camera v5.39: no freeze, picture split across the middle]
 *   5: as 4 and also keep D041224C at FHD's 0x50B (my "h/2 rule" value 0x285 = 645 = half of 1290: prime suspect for the split picture)
 *   6: as 5 + HD 900 + TG HD-1 (the clock itself; Cartridge/Setter us stay)
 *   7: as 6 + Cartridge/Setter us (the full set with D041224C kept) */
static int f2_skip(uint32_t rom)
{
    int timing = rom == 0xE1C67184 || rom == 0xE1C6718C, cs = rom == 0xE1C76C1C || rom == 0xE1C7702C, e5 = rom == 0xE1C686EC;
    switch (f2_stage)
    {
        case 4: return timing || cs;
        case 5: return timing || cs || e5;
        case 6: return cs || e5;
        case 7: return e5;
        default: return 0;
    }
}
static int f2_hd_on(void) { return f2_stage == 2 || f2_stage == 3 || f2_stage >= 6; }

static int f2_apply(void)
{
    f2_log("  apply stage %d: about to write\n", f2_stage);
    if (f2_stage == 0) { f2_log("  stage 0: nothing written (control)\n"); return 0; }
    /* F1 first: if cpu1 can't see it, nothing else is written */
    if (f2_flagfn(1)) { f2_flagfn(0); f2_log("  F1 failed: nothing applied\n"); return -1; }
    f2_daf_on = 1;
    if (f2_stage == 1) { f2_log("  stage 1: flag fn only written\n"); return 0; }
    if (f2_stage >= 2) f2_log("  (stage %d: %d words)\n", f2_stage, f2_stage >= 3 ? F2_N : F2_N2);
    f2_applied = 1;
    int nact = f2_stage >= 3 ? F2_N : F2_N2;
    f2_led_run = 1; task_create("fhdled", 0x1f, 0x400, f2_led_task, 0);
    for (int i = 0; i < nact; i++) if (!f2_skip(f2_tab[i].rom)) f2_set(i, f2_tab[i].nw);
    if (f2_hd_on()) f2_set_hd(900);
    for (int i = 0; i < nact; i++)
        if (f2_skip(f2_tab[i].rom)) continue;
        else if (MEM(f2_base + (f2_tab[i].rom - F2_FROM)) != f2_tab[i].nw) { f2_log("  VERIFY %x: %x != %x\n", (int)f2_tab[i].rom, (int)MEM(f2_base + (f2_tab[i].rom - F2_FROM)), (int)f2_tab[i].nw); f2_restore(); return -2; }
    f2_log("  applied %d words (some skipped by stage %d)%s + flag fn\n", nact, f2_stage, f2_hd_on() ? " + HD 900" : ", HD 1210");
    return 0;
}

static void f2_task(void *unused)
{
    uint32_t t0 = get_ms_clock(), tstop = 0, lastm = 7;
    f2_log("=== FHD fast fps (P2) v5.40 stage %d at %d ms\n", f2_stage, (int)t0);
    f2_result[0] = 0;
    for (int k = 0; k < 100 && gui_menu_shown(); k++) msleep(100);
    if (gui_menu_shown() || !lv) { snprintf(f2_result, sizeof(f2_result), "menu open or no LV"); goto out; }
    if (f2_mode() != 7 || RECORDING) { snprintf(f2_result, sizeof(f2_result), "needs FHD LV, not recording (mode %d)", (int)f2_mode()); goto out; }
    if (f2_check()) { f2_log("  checks failed: %s\n", f2_result); goto out; }
    f2_log("  checks ok (%d words + HD + flag fn): armed, waiting for magnify\n", F2_N);
    snprintf(f2_result, sizeof(f2_result), "ARMED: press magnify");
    NotifyBox(6000, "FHD fast: press MAGNIFY, then leave it");
    f2_state = 1;
    t0 = get_ms_clock();
    while (1)
    {
        uint32_t m = f2_mode();
        if (m != lastm && f2_state >= 2) { f2_log("  mode %d -> %d at +%d ms (state %d, slot %d, HD %d, flag %d)\n", (int)lastm, (int)m, (int)(get_ms_clock() - t0), (int)f2_state, (int)MEM(F2_SDRV + 0x70), (int)MEM(F2_SDRV + 0x78), (int)MEM(F2_FLAG)); }
        lastm = m;
        if (RECORDING && f2_state != 1) { f2_log("  RECORDING started: ending\n"); f2_req_end = 1; }
        if (f2_state == 1)
        {
            if ((int)(get_ms_clock() - t0) > 120000) { snprintf(f2_result, sizeof(f2_result), "no magnify in 120 s"); f2_log("  no magnify in 120 s\n"); goto out; }
            if (m == 13)
            {
                msleep(200);
                if (f2_mode() != 13) { f2_log("  magnify left within 200 ms: not applied\n"); continue; }
                f2_log("  magnify active at +%d ms: applying\n", (int)(get_ms_clock() - t0));
                if (f2_apply()) { snprintf(f2_result, sizeof(f2_result), "apply failed (see log)"); NotifyBox(6000, "FHD fast: apply failed"); goto out; }
                snprintf(f2_result, sizeof(f2_result), "APPLIED: leave magnify");
                NotifyBox(6000, "FHD fast: leave magnify, MF only");
                f2_state = 2;
            }
        }
        else if (f2_state == 2)
        {
            if (m == 7)
            {   /* v5.38 heartbeat: if the body locks up, the last line shows how long this task still ran */
                for (int hb = 0; hb < 40; hb++) { msleep(50); f2_log("  hb %d: +%d ms mode %d slot %d HD %d flag %d\n", hb, (int)(get_ms_clock() - t0), (int)f2_mode(), (int)MEM(F2_SDRV + 0x70), (int)MEM(F2_SDRV + 0x78), (int)MEM(F2_FLAG)); }
                f2_state = 3; f2_log("  back in FHD at +%d ms: mode 7 slot %d HD %d TG %x\n", (int)(get_ms_clock() - t0), (int)MEM(F2_SDRV + 0x70),
                                                          (int)MEM(F2_SDRV + 0x78), (int)MEM(f2_base + (0xE1C67184 - F2_FROM)));
                         f2_log("  DAF flag after rebuild: %d (0 = AF receiver list not sent)\n", (int)MEM(F2_FLAG));
                         snprintf(f2_result, sizeof(f2_result), "FAST (HD %d): run HFR tap probe", (int)MEM(F2_SDRV + 0x78)); NotifyBox(6000, "FHD fast: HD %d, MF only", (int)MEM(F2_SDRV + 0x78)); }
        }
        else if (f2_state == 3)
        {
            if (m != 7 && m != 13)           /* LV stopped / another sensor mode: the FHD path is not running */
            {
                if (!tstop) tstop = get_ms_clock();
                else if (get_ms_clock() - tstop > 300) { f2_log("  FHD path stopped while held (lv %d, mode %d): restoring\n", lv, (int)m); f2_restore(); snprintf(f2_result, sizeof(f2_result), "LV stopped: restored"); goto out; }
            }
            else tstop = 0;
            if (f2_req_end) { f2_log("  end requested: waiting for magnify\n"); f2_state = 4; f2_req_end = 0; t0 = get_ms_clock(); snprintf(f2_result, sizeof(f2_result), "ENDING: press magnify"); NotifyBox(6000, "FHD fast: press MAGNIFY to end"); }
        }
        else if (f2_state == 4)
        {
            if (m != 7 && m != 13)           /* LV stopped / another sensor mode */
            {
                if (!tstop) tstop = get_ms_clock();
                else if (get_ms_clock() - tstop > 300) { f2_log("  LV stopped while ending (mode %d): restoring\n", (int)m); f2_restore(); snprintf(f2_result, sizeof(f2_result), "LV stopped: restored"); goto out; }
            }
            else tstop = 0;
            if (m == 13)
            {
                msleep(200);
                if (f2_mode() != 13) continue;
                f2_restore();
                f2_state = 5;
                snprintf(f2_result, sizeof(f2_result), "restored: leave magnify");
                NotifyBox(6000, "FHD fast: restored, leave magnify");
            }
        }
        else if (f2_state == 5)
        {
            if (m == 7) { f2_log("  back in normal FHD: slot %d HD %d\n", (int)MEM(F2_SDRV + 0x70), (int)MEM(F2_SDRV + 0x78)); snprintf(f2_result, sizeof(f2_result), "done, normal FHD"); goto out; }
        }
        msleep(50);
    }
out:
    f2_log("  end: %s\n", f2_result);
    f2_state = 0;
    f2_alive = 0;
    f2_req_end = 0;
}

static void f2_select(void *priv, int delta)
{
    if (f2_alive)
    {
        if (f2_state == 1) { f2_log("  disarmed before applying\n"); f2_state = 0; snprintf(f2_result, sizeof(f2_result), "disarmed"); f2_alive = 0; return; }
        f2_req_end = 1;
        NotifyBox(3000, "FHD fast: ending (magnify to restore)");
        return;
    }
    f2_alive = 1;
    task_create("fhdfast", 0x1e, 0x2000, f2_task, 0);
}

static MENU_UPDATE_FUNC(f2_update)
{
    MENU_SET_VALUE("%s", f2_result[0] ? f2_result : (f2_alive ? "running" : "idle"));
    if (f2_state == 3) MENU_SET_WARNING(MENU_WARN_ADVICE, "FHD at HD 900: manual focus only, no REC. SET ends it.");
}

static struct menu_entry f2_menu[] = {
    {
        .name   = "FHD fast: stage",
        .priv   = &f2_stage,
        .max    = 7,
        .choices = CHOICES("0 control", "1 AF off only", "2 full (froze)", "3 full+ (froze)", "4 lists, 1210 (split pic)", "5 lists no D41224C, 1210", "6 5 + HD 900/TG", "7 6 + Cart/Setter"),
        .help   = "Bisect: 0 nothing written, 1 AF flag patch only, 2 line set (froze), 3 line set + 13 more HFR words (froze), 4 44 words, clock HD 1210 (split picture), 5 without D041224C, 6 + HD 900/TG, 7 + Cart/Setter.",
    },
    {
        .name   = "FHD fast fps (P2 test)",
        .select = f2_select,
        .update = f2_update,
        .help   = "Research: FHD with Canon's HFR line clock (HD 900), ~80 fps frame. Manual focus; no REC while on.",
        .help2  = "SET arms; press MAGNIFY (values applied), leave it. SET + MAGNIFY ends. Log: ML/LOGS/FHDFAST.TXT",
    },
};

static void f2_init(void *unused)
{
    menu_add("Debug", f2_menu, COUNT(f2_menu));
}

INIT_FUNC("fhdfast_r", f2_init);

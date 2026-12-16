/* R: Debug > 4K AF-off stage / 4K AF-off test (EOS R 1.8.0, v5.108; stage 4 = D since v5.109). Personal research
 * tool, R_TESTS builds only, not for upstream.
 *
 * Card t_6215ae9b, stages C and D (desk ~/ml/ghidra/notes/readout-d2-desk.md sections 3, 6 and 7). Question: does
 * Canon's 4K movie readout (m_SensorMode 12, SensorDrive mode 11, HD 1444 = 28.88 us per 2 rows) run cleanly with the
 * dual-pixel AF data switched OFF, and then with the shorter line that this frees (stage 4)? The 4K line carries 167
 * units of AF sub-pixel data (23 %). Stages 0-3 change no clock, no size, no frame rate: only which data the sensor
 * sends per line and what the receiver expects (camera v5.108: all clean, no freeze). Stage 4 also shortens the line
 * (HD 1444 -> 1110 = 22.2 us per 2 rows, 2160 rows in 24.0 ms instead of 31.2 ms) at exactly 23.976p (VD 1444 -> 1878).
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
 *   4 D: C + the clock (desk column D, 23.98p / fps slot 4 only, refused otherwise): sensor 0x51 = 0x2000|(HD/2-1),
 *     0xd3 / 0xd4 (settle pulses >= 202 us), TG 0xD0406198/619C = HD-1 (idx 8), SensorDrive mode 11 slot 4 HD 1110,
 *     VD 1878, RPS 1833 (VD-45), FA28 2510 (frame = VD*HD + FA28/3 ticks = 1001/24000 s exactly), AE line time 22200
 *     ns (exposure unchanged). Kept (asserted): SetP 969, ROD 1110, Cartridge / Setter, AE frame_us. Canon's same
 *     route carried the camera-proven 4K HD 1460 / 1500 clock changes (tall4k_r.c v4.96-v5.03). If the fps slot
 *     leaves 4 while held, everything is put back at once.
 *     v5.109 camera: HD 1110 froze at the first frame (all values in Canon's state, LV picture never updated, body
 *     hung ~220 ms later, LED solid). v5.110: Debug > 4K AF-off line picks the HD for stage 4 (1400 / 1330 / 1270 /
 *     1200 / 1110, or 1444 = Canon's values written through the same path); every clock value is computed from it
 *     at exactly 23.976p (a4_clk_calc; reproduces the table's 1110 column and Canon's 1444 values, checked at arm).
 *     v5.110 camera: 1400 / 1330 / 1270 ran (measured 13.86 / 13.38 / 12.85 us/row), 1200 froze. Canon keeps HD/2 >=
 *     sensor 0x8e/0x90 lo + 55 in every list (HFR 395 + 55 = 450); 4K 547 -> HD >= 1204 [fit]. v5.111: 1240 / 1220 /
 *     1210 (margin 73 / 63 / 58) to confirm it.
 *     v5.111 camera: 1240 froze. The split is not the margin but sensor 0xd3 (d3 n, settle count): every line with
 *     n = 8 ran (1400 / 1330 / 1270), every one with n >= 9 froze (1240 / 1200 = 9, 1110 = 10). v5.112: Debug > 4K
 *     AF-off d3 holds n at 8 (default) or Canon's 7, or the formula (auto), independent of the line.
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
 * or flash; a power cycle clears everything.
 * v5.109 readout survey (all stages, before arming and ~5 s into the hold): raw tap on, MEM1 rows 60 and 2150 sampled
 * every 1 ms for 1 s (HPTimer, as rectest_r.c's survey): frame period = interval between bottom-row changes, readout =
 * top-row change -> next bottom-row change over 2090 rows. Predicted: 41.7 ms; 30.2 ms (14.44 us/row) at HD 1444,
 * 23.2 ms (11.10 us/row) in stage 4. */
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
#include "timer.h"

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
    /* clock (stage 4 = D): HD 1444 -> 1110 */
    { 0xE1C62058, 0x144022D1, 0x1440222A },   /* S12 0x51 (k5 w12): 0x2000 | (HD/2 - 1) */
    { 0xE1C620FC, 0x34C00007, 0x34C0000A },   /* S13 0xd3 (w53): smallest n with n * line >= 202 us */
    { 0xE1C62100, 0x35004008, 0x3500580B },   /* S14 0xd4 (w54): (n+1) << 11 | (n+1) */
    { 0xE1C672EC, 0x000005A3, 0x00000455 },   /* T1  TG 0xD0406198 (idx 8): HD-1 */
    { 0xE1C672F4, 0x000005A3, 0x00000455 },   /* T2  TG 0xD040619C */
};
#define A4_NCORE 10
#define A4_NC    20                     /* stage 3 */
#define A4_N ((int)(sizeof(a4_tab) / sizeof(a4_tab[0])))
#define A4_TG_ROM 0xE1C672ECu           /* TG 0xD0406198 idx 8 (HD-1 0x5A3) */
/* stage 4 SensorDrive u16 values, mode 11 (4K) fps slot 4 (23.98) [ROM; desk D1-D4; tall4k_r.c t4_sdw fields
 * 0 / 0x618 / 0x820 / 0xa28]: {ROM address, Canon, D} */
struct a4_h { uint32_t rom; uint16_t old, nw; };
static const struct a4_h a4_sd[] = {
    { 0xE1C76626, 1444, 1110 },           /* D1 HD */
    { 0xE1C75E06, 1444, 1878 },           /* D2 VD: floor(2085416.67 / 1110) */
    { 0xE1C7641E, 1409, 1833 },           /* D3 RPS = VD - 45 */
    { 0xE1C7682E,  842, 2510 },           /* D4 FA28 = 3 * (2085416.67 - VD * HD) */
};
#define A4_NSD 4
#define A4_SETP     0xE1C7600Eu         /* kept: SetP 969 */
#define A4_ROD      0xE1C76216u         /* kept: ROD 1110 */
#define A4_AELINE   0x022EDEF8u         /* A1 AE line ns, mode 11 (RAM-code data, ROM 0xE139A1B4): 28880 -> 22200 */
#define A4_AELINE_ROM 0xE139A1B4u
#define A4_CLK0  A4_NC                  /* first clock row in a4_tab (S12 0x51, S13 0xd3, S14 0xd4, T1, T2) */

/* v5.110 line sweep: stage-4 clock values for any HD, 23.976p exact (frame = VD * HD + FA28 / 3 ticks of 20 ns =
 * 6256250 / 3 ticks). 0x51 = 0x2000 | (HD/2 - 1); d3 n = smallest n with n * HD * 20 ns >= 202 us; d4 = (n+1) << 11 |
 * (n+1); TG = HD-1; VD = floor(6256250 / 3HD); RPS = VD - round(50500 / HD) (~1.01 ms, Canon 4K: 35 lines);
 * FA28 = 6256250 - 3 * VD * HD; AE line = 20 * HD ns. */
static const int a4_hds[] = { 1240, 1210, 1110, 1270, 1330, 1444 };   /* v5.112: with d3 held at 8 */
static const int a4_d3s[] = { 8, 0, 7 };   /* 0 = formula (n * line >= 202 us) */
static int a4_d3sel = 0;                /* plain int: 8 at every power-on */
static int a4_hdsel = 0;                /* plain int: 1240 at every power-on */
struct a4_clkv { uint32_t w[5]; uint16_t sd[4]; uint32_t ae; };   /* w: rows A4_CLK0.. ; sd: a4_sd order HD, VD, RPS, FA28 */
static void a4_clk_calc(int hd, int nfix, struct a4_clkv *c)
{
    uint32_t n = nfix ? (uint32_t)nfix : (uint32_t)((10100 + hd - 1) / hd), vd = 6256250 / (3 * hd);
    c->w[0] = 0x14400000 | 0x2000 | (hd / 2 - 1);
    c->w[1] = 0x34C00000 | n;
    c->w[2] = 0x35000000 | ((n + 1) << 11) | (n + 1);
    c->w[3] = c->w[4] = hd - 1;
    c->sd[0] = hd; c->sd[1] = vd; c->sd[2] = vd - (50500 + hd / 2) / hd; c->sd[3] = 6256250 - 3 * vd * hd;
    c->ae = 20 * hd;
}
static struct a4_clkv a4_cv;            /* values of the running stage 4 */
static int a4_hd_run;

static volatile int a4_state;           /* 0 idle, 1 armed (wait magnify), 2 applied (wait 4K), 3 held, 4 ending (wait magnify), 5 restored (wait 4K) */
static volatile int a4_req_end, a4_alive, a4_flag_on, a4_applied, a4_led_run;
static int a4_stage = 0;                /* plain int: 0 at every power-on */
static char a4_result[48];
static uint32_t a4_base;
static int a4_nw;                       /* words written by the running stage */
static volatile int a4_clk;             /* stage 4 SensorDrive + AE values written */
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

static uint32_t a4_new(int i) { return i >= A4_CLK0 ? a4_cv.w[i - A4_CLK0] : a4_tab[i].nw; }
static uint16_t a4_ram16(uint32_t rom) { return *(volatile uint16_t *)(a4_base + (rom - A4_FROM)); }
static void a4_put16(uint32_t rom, uint16_t v)
{
    volatile uint16_t *unc = (volatile uint16_t *)(a4_base + (rom - A4_FROM));
    uint16_t *c = (uint16_t *)((uint32_t)unc & ~0x40000000);
    *c = v;
    romremap_flush(c, 2);
    if (*unc != v) *unc = v;
}
static void a4_put_ae(uint32_t v)
{
    uint32_t *c = (uint32_t *)A4_AELINE;
    *c = v;
    romremap_flush(c, 4);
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
    for (int i = 0; i < A4_NSD; i++)
        if (a4_ram16(a4_sd[i].rom) != a4_sd[i].old || *(volatile uint16_t *)a4_sd[i].rom != a4_sd[i].old)
        { bad++; a4_log("  CHECK sdrv %x: RAM %d, ROM %d, expected %d\n", (int)a4_sd[i].rom, a4_ram16(a4_sd[i].rom), *(volatile uint16_t *)a4_sd[i].rom, a4_sd[i].old); }
    if (a4_ram16(A4_SETP) != 969 || a4_ram16(A4_ROD) != 1110) { bad++; a4_log("  CHECK SetP %d ROD %d, expected 969 / 1110\n", a4_ram16(A4_SETP), a4_ram16(A4_ROD)); }
    if (MEM(A4_AELINE) != 28880 || MEM(A4_AELINE_ROM) != 28880) { bad++; a4_log("  CHECK AE line %d (ROM %d), expected 28880\n", (int)MEM(A4_AELINE), (int)MEM(A4_AELINE_ROM)); }
    {   /* v5.110: the formula must reproduce the desk's 1110 column and Canon's 1444 values */
        struct a4_clkv c1, c0; int cb = 0;
        a4_clk_calc(1110, 0, &c1); a4_clk_calc(1444, 0, &c0);
        for (int i = 0; i < 5; i++) { cb += c1.w[i] != a4_tab[A4_CLK0 + i].nw; cb += c0.w[i] != a4_tab[A4_CLK0 + i].old; }
        for (int i = 0; i < A4_NSD; i++) { cb += c1.sd[i] != a4_sd[i].nw; cb += c0.sd[i] != a4_sd[i].old; }
        cb += c1.ae != 22200; cb += c0.ae != 28880;
        if (cb) { snprintf(a4_result, sizeof(a4_result), "clock formula self-check: %d", cb); return -7; }
    }
    if (a4_stage == 4 && MEM(A4_SDRV + 0x70) != 4) { snprintf(a4_result, sizeof(a4_result), "stage 4: 23.98p only (slot %d)", (int)MEM(A4_SDRV + 0x70)); return -6; }
    if (bad) { snprintf(a4_result, sizeof(a4_result), "%d values differ (see log)", bad); return -3; }
    if (romremap_init()) { snprintf(a4_result, sizeof(a4_result), "ROM remap: %s", romremap_stage()); a4_log("  romremap failed: %s\n", romremap_stage()); return -4; }
    if (!romremap_ram(A4_FLAGFN)) { snprintf(a4_result, sizeof(a4_result), "remap lacks flag fn page"); return -5; }
    return 0;
}

static void a4_restore(void)
{
    if (!a4_applied && !a4_flag_on && !a4_clk) return;
    if (a4_clk) { for (int i = 0; i < A4_NSD; i++) a4_put16(a4_sd[i].rom, a4_sd[i].old); a4_put_ae(28880); a4_clk = 0; }
    if (a4_applied) for (int i = a4_nw - 1; i >= 0; i--) a4_put32(a4_tab[i].rom, a4_tab[i].old);
    if (a4_flag_on) { if (a4_flagfn(0)) a4_log("  F1 restore: cpu1 check failed (value written anyway)\n"); a4_flag_on = 0; }
    int bad = 0;
    for (int i = 0; i < A4_N; i++) if (a4_ram(a4_tab[i].rom) != a4_tab[i].old) bad++;
    for (int i = 0; i < A4_NSD; i++) if (a4_ram16(a4_sd[i].rom) != a4_sd[i].old) bad++;
    if (MEM(A4_AELINE) != 28880) bad++;
    a4_applied = 0;
    a4_led_run = 0;
    a4_log("  restored: %d words back, %d differ from Canon's, flag fn %x, D041224C %x, 0x60 %x, sdrv HD %d VD %d, AE %d ns\n", a4_nw, bad,
           *(volatile uint16_t *)A4_FLAGFN, (int)a4_ram(0xE1C68994), (int)a4_ram(0xE1C62070), a4_ram16(0xE1C76626), a4_ram16(0xE1C75E06),
           (int)MEM(A4_AELINE));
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
    a4_nw = a4_stage >= 4 ? A4_N : a4_stage == 3 ? A4_NC : A4_NCORE;
    a4_hd_run = a4_hds[a4_hdsel];
    a4_clk_calc(a4_hd_run, a4_d3s[a4_d3sel], &a4_cv);
    a4_applied = 1;
    for (int i = 0; i < a4_nw; i++) a4_put32(a4_tab[i].rom, a4_new(i));
    for (int i = 0; i < a4_nw; i++)
        if (a4_ram(a4_tab[i].rom) != a4_new(i))
        { a4_log("  VERIFY %x: %x != %x\n", (int)a4_tab[i].rom, (int)a4_ram(a4_tab[i].rom), (int)a4_new(i)); a4_restore(); return -2; }
    if (a4_stage >= 4)
    {
        /* slot 4 (23.98) was checked in 4K at arm (magnify itself shows slot 2) */
        a4_clk = 1;
        for (int i = 0; i < A4_NSD; i++) a4_put16(a4_sd[i].rom, a4_cv.sd[i]);
        a4_put_ae(a4_cv.ae);
        for (int i = 0; i < A4_NSD; i++)
            if (a4_ram16(a4_sd[i].rom) != a4_cv.sd[i])
            { a4_log("  VERIFY sdrv %x: %d != %d\n", (int)a4_sd[i].rom, a4_ram16(a4_sd[i].rom), a4_cv.sd[i]); a4_restore(); return -3; }
        if (MEM(A4_AELINE) != a4_cv.ae) { a4_log("  VERIFY AE line %d\n", (int)MEM(A4_AELINE)); a4_restore(); return -3; }
        a4_log("  line %d (%d pct shorter, 2160 rows %d.%d ms, margin after 0x8e %d, d3 %d = %d us): frame %d.%03d us\n", a4_hd_run, (1444 - a4_hd_run) * 100 / 1444,
               a4_hd_run * 2160 / 2 / 50 / 1000, a4_hd_run * 2160 / 2 / 50 / 100 % 10, a4_hd_run / 2 - 547, (int)(a4_cv.w[1] & 0xff), (int)(a4_cv.w[1] & 0xff) * a4_hd_run / 50,
               (int)(((uint32_t)a4_cv.sd[1] * a4_hd_run * 3 + a4_cv.sd[3]) / 150), (int)(((uint32_t)a4_cv.sd[1] * a4_hd_run * 3 + a4_cv.sd[3]) % 150 * 1000 / 150));
        a4_log("  clock: HD %d VD %d RPS %d FA28 %d (SetP %d ROD %d kept), AE %d ns, TG %x, 0x51 %x, d3 %x d4 %x\n",
               a4_ram16(0xE1C76626), a4_ram16(0xE1C75E06), a4_ram16(0xE1C7641E), a4_ram16(0xE1C7682E), a4_ram16(A4_SETP), a4_ram16(A4_ROD),
               (int)MEM(A4_AELINE), (int)a4_ram(A4_TG_ROM), (int)a4_ram(0xE1C62058), (int)a4_ram(0xE1C620FC), (int)a4_ram(0xE1C62100));
    }
    a4_log("  applied %d list words + flag fn (stage %d)%s (sdrv HD now %d)\n", a4_nw, a4_stage, a4_clk ? " + clock" : ", clock untouched",
           (int)MEM(A4_SDRV + 0x78));
    return 0;
}

static uint32_t a4_vh_last; static int a4_vh_chg;
static void a4_hb(const char *tag, int n, uint32_t t0)
{
    uint32_t vh = a4_vhash();
    if (vh != a4_vh_last) a4_vh_chg++;
    a4_vh_last = vh;
    a4_log("  %s %d: +%d ms mode %d slot %d HD %d +8c %d flag %d +3c %x +14 %x LvCtrl %d/%d/%d MEM1 %dx%d +1c %d tap %d "
           "D0510820 %x TG %x 0x60 %x 0x51 %x AE %d vhash %x (%d changes)\n", tag, n, (int)(get_ms_clock() - t0), (int)a4_mode(), (int)MEM(A4_SDRV + 0x70),
           (int)(MEM(A4_SDRV + 0x78) & 0xFFFF), (int)MEM(A4_SDRV + 0x8c), (int)MEM(A4_FLAG), (int)MEM(A4_STATE + 0x3c), (int)MEM(A4_STATE + 0x14),
           (int)MEM(A4_LVCP), (int)MEM(A4_LVCP + 4), (int)MEM(A4_LVCP + 8), (int)MEM(A4_PATH + 0x10), (int)MEM(A4_PATH + 0x14),
           (int)MEM(A4_PATH + 0x1c), (int)MEM(A4_PATH + 0x40), (int)a4_ram(0xE1C67A84), (int)a4_ram(A4_TG_ROM), (int)a4_ram(0xE1C62070),
           (int)a4_ram(0xE1C62058), (int)MEM(A4_AELINE), (int)vh, a4_vh_chg);
}

/* v5.109 readout survey: rows A4_SV_TOP / A4_SV_BOT of the live MEM1 buffer hashed every 1 ms (HPTimer callback,
 * rectest_r.c rt_smp_cbr pattern); change events > 3 ms apart. Static arrays only, so a late timer can't touch freed
 * memory. */
#define A4_SV_N   64
#define A4_SV_TOP 60
#define A4_SV_BOT 2150
static uint32_t a4_sv_tt[A4_SV_N], a4_sv_bt[A4_SV_N];
static volatile int a4_sv_nt, a4_sv_nb, a4_sv_n, a4_sv_over, a4_sv_stop, a4_sv_done;
static uint32_t a4_sv_lt, a4_sv_lb, a4_sv_src, a4_sv_pitch;
static inline uint32_t a4_d20(uint32_t a, uint32_t b) { return (a - b) & 0xFFFFF; }
static uint32_t a4_probe(uint32_t row)
{
    uint32_t h = 0x811C9DC5;
    for (int s = 1; s <= 3; s++)
    {
        const volatile uint32_t *p = (const volatile uint32_t *)(a4_sv_src + row * a4_sv_pitch + ((a4_sv_pitch * s / 4) & ~3));
        for (int i = 0; i < 4; i++) h = (h ^ p[i]) * 0x01000193;
    }
    return h;
}
static void a4_sv_over_cbr(int last_expiry, void *p);
static void a4_sv_cbr(int last_expiry, void *p)
{
    if (a4_sv_stop || a4_sv_n >= 1000) { a4_sv_done = 1; return; }
    uint32_t t = GET_DIGIC_TIMER(), th = a4_probe(A4_SV_TOP), bh = a4_probe(A4_SV_BOT);
    if (a4_sv_n)
    {
        if (th != a4_sv_lt && a4_sv_nt < A4_SV_N && (!a4_sv_nt || a4_d20(t, a4_sv_tt[a4_sv_nt - 1]) > 3000)) a4_sv_tt[a4_sv_nt++] = t;
        if (bh != a4_sv_lb && a4_sv_nb < A4_SV_N && (!a4_sv_nb || a4_d20(t, a4_sv_bt[a4_sv_nb - 1]) > 3000)) a4_sv_bt[a4_sv_nb++] = t;
    }
    a4_sv_lt = th; a4_sv_lb = bh; a4_sv_n++;
    SetHPTimerNextTick(last_expiry, 1000, a4_sv_cbr, a4_sv_over_cbr, 0);
}
static void a4_sv_over_cbr(int last_expiry, void *p)
{
    a4_sv_over++;
    if (a4_sv_stop || a4_sv_n >= 1000 || a4_sv_over >= 200) { a4_sv_done = 1; return; }
    SetHPTimerAfterNow(1000, a4_sv_cbr, a4_sv_over_cbr, 0);
}
static void a4_sort(uint32_t *a, int n) { for (int i = 1; i < n; i++) for (int j = i; j > 0 && a[j] < a[j - 1]; j--) { uint32_t x = a[j]; a[j] = a[j - 1]; a[j - 1] = x; } }
static void a4_survey(const char *tag)
{
    int tap_was = MEM(A4_PATH + 0x40);
    if (!tap_was) { call("lv_save_raw", 1); msleep(600); }
    uint32_t w = MEM(A4_PATH + 0x10), h = MEM(A4_PATH + 0x14), a = MEM(A4_PATH + 0x58), pk = MEM(A4_PATH + 0x64 + 8);
    if (w != 4256 || h != 2214 || pk != 2 || (a & ~0x40000000) != A4_BUF)
    {
        a4_log("  survey %s: MEM1 %dx%d pk %d at %x not the 4K frame: skipped\n", tag, (int)w, (int)h, (int)pk, (int)a);
        if (!tap_was) call("lv_save_raw", 0);
        return;
    }
    a4_sv_src = A4_BUF | 0x40000000; a4_sv_pitch = w * 14 / 8;
    a4_sv_nt = a4_sv_nb = a4_sv_n = a4_sv_over = a4_sv_stop = a4_sv_done = 0;
    int r = SetHPTimerAfterNow(1000, a4_sv_cbr, a4_sv_over_cbr, 0);
    for (int k = 0; k < 30 && !a4_sv_done && !(r & 1); k++) msleep(50);
    a4_sv_stop = 1;
    msleep(20);
    if (!tap_was) call("lv_save_raw", 0);
    int nb = a4_sv_nb, nt = a4_sv_nt, k = 0;
    uint32_t tmp[A4_SV_N], per = 0, ro = 0, sum = 0;
    for (int i = 1; i < nb; i++) tmp[k++] = a4_d20(a4_sv_bt[i], a4_sv_bt[i - 1]);
    if (k) { for (int i = 0; i < k; i++) sum += tmp[i]; a4_sort(tmp, k); per = tmp[k / 2]; }
    uint32_t pmean = k ? sum / k : 0, pmin = k ? tmp[0] : 0, pmax = k ? tmp[k - 1] : 0;
    int kr = 0;
    for (int i = 0; i < nb; i++)
    {
        uint32_t best = 0xFFFFFFFF;
        for (int j = 0; j < nt; j++) { uint32_t d = a4_d20(a4_sv_bt[i], a4_sv_tt[j]); if (d < best) best = d; }
        if (best < (per ? per : 200000)) tmp[kr++] = best;
    }
    if (kr) { a4_sort(tmp, kr); ro = tmp[kr / 2]; }
    a4_log("  survey %s: timer rc %d, %d samples (%d overruns), %d top / %d bottom events; frame %d us (mean %d, %d..%d); "
           "readout rows %d..%d %d us = %d.%02d us/row (%d frames, %d..%d) -> 2160 rows %d.%d ms; sdrv HD %d, LvCtrl VD %d\n",
           tag, r, a4_sv_n, a4_sv_over, nt, nb, (int)per, (int)pmean, (int)pmin, (int)pmax, A4_SV_TOP, A4_SV_BOT, (int)ro,
           (int)(ro / (A4_SV_BOT - A4_SV_TOP)), (int)(ro * 100 / (A4_SV_BOT - A4_SV_TOP) % 100), kr, kr ? (int)tmp[0] : 0,
           kr ? (int)tmp[kr - 1] : 0, (int)(ro * 2160 / (A4_SV_BOT - A4_SV_TOP) / 1000), (int)(ro * 2160 / (A4_SV_BOT - A4_SV_TOP) / 100 % 10),
           (int)(MEM(A4_SDRV + 0x78) & 0xFFFF), (int)MEM(A4_LVCP));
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
    uint32_t t0 = get_ms_clock(), tstop = 0, lastm = 12, t12 = 0, tsec = 0, tslot = 0;
    int dumped = 0, nsec = 0;
    a4_log("=== 4K AF-off test (card t_6215ae9b stages C/D) v5.112 stage %d line %d at %d ms\n", a4_stage, a4_stage == 4 ? a4_hds[a4_hdsel] : 1444, (int)t0);
    a4_result[0] = 0; a4_vh_chg = 0; a4_vh_last = 0;
    for (int k = 0; k < 100 && gui_menu_shown(); k++) msleep(100);
    if (gui_menu_shown() || !lv) { snprintf(a4_result, sizeof(a4_result), "menu open or no LV"); goto out; }
    if (t4_pmode || tall4k_active()) { snprintf(a4_result, sizeof(a4_result), "4K tall/wide must be OFF"); goto out; }
    if (a4_mode() != 12 || RECORDING) { snprintf(a4_result, sizeof(a4_result), "needs 4K movie LV, not rec (mode %d)", (int)a4_mode()); goto out; }
    if (a4_check()) { a4_log("  checks failed: %s\n", a4_result); goto out; }
    a4_log("  checks ok (%d words, HD 1444, TG 5a3, flag fn %x): armed, waiting for magnify\n", A4_N, A4_FLAG_OLD);
    a4_hb("pre", 0, t0);
    a4_survey("normal 4K");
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
            if (a4_clk && m == 12 && MEM(A4_SDRV + 0x70) != 4)   /* fps changed: the stage-4 values are slot 4's */
            {
                if (!tslot) tslot = get_ms_clock();
                else if (get_ms_clock() - tslot > 300)
                { a4_log("  fps slot %d while held: restoring at once\n", (int)MEM(A4_SDRV + 0x70)); a4_restore(); snprintf(a4_result, sizeof(a4_result), "fps changed: restored, power off"); NotifyBox(6000, "4K AF-off: fps changed, power off"); goto out; }
            }
            else tslot = 0;
            if (m == 12 && !dumped && get_ms_clock() - t12 > 5000 && !gui_menu_shown()) { dumped = 1; a4_survey("held"); a4_dump(); }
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
        .max     = 4,
        .choices = CHOICES("0 control", "1 AF flag only", "2 C-core (AF data off)", "3 C (+ pulse schedule)", "4 D (faster line)"),
        .help    = "0 nothing, 1 AF flag, 2 AF off, 3 + pulses, 4 + faster line.",
        .help2   = "0 at power-on. 4: 23.98p only, line from 4K AF-off line.",
    },
    {
        .name    = "4K AF-off line",
        .priv    = &a4_hdsel,
        .max     = 5,
        .choices = CHOICES("1240 (26.8 ms)", "1210 (26.1 ms)", "1110 (24.0 ms)", "1270 (27.4 ms, ran)", "1330 (28.7 ms, ran)", "1444 (Canon's, write test)"),
        .help    = "Stage 4 line (Canon 1444 = 31.2 ms). Frame kept at 23.976p.",
        .help2   = "1240 at power-on. After a clean end, the next can run.",
    },
    {
        .name    = "4K AF-off d3",
        .priv    = &a4_d3sel,
        .max     = 2,
        .choices = CHOICES("8 (as the lines that ran)", "auto (froze at 9+)", "7 (Canon's 4K)"),
        .help    = "Sensor 0xd3 settle count in stage 4. 9 and 10 froze in v5.111.",
        .help2   = "8 at power-on.",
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

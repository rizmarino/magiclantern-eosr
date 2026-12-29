/* R: taller HFR readout (EOS R 1.8.0, v5.43; v5.44 record 7 alt + set before HFR standby is built; v5.45 sensor VD 0x50/0x7f/0x80 + 0x2c). Movie > RAW video (R) > HFR rows, choices 3 / 4 / 5.
 *
 * Desk (~/ml/ghidra/notes/hfr-desk.md 6f): Canon's HFR REC (m_SensorMode 9, SensorDrive mode 6 slot 10, 18.0 us line, no
 * dual-pixel AF) reads 2304x786. With FHD's 3x3 row pattern (v5.42, camera-proven) the same readout can cover FHD's
 * whole height if it reads more rows; that needs a longer frame (VD), i.e. less than 119.88 fps:
 *   rows = 2 * ROD - 6 (786 = 2 * 396 - 6, FHD 1290 = 2 * 648 - 6, 4K 2214 = 2 * 1110 - 6) [ROM fit]
 *   VD = ROD + 67, RPS = ROD + 11 (Canon's own HFR slot-10 gaps), FA28 0, Cartridge / Setter = frame_us - 500 / - 100
 *   (Canon's rule over every slot), frame = VD x 900 x 20 ns.
 *   3: 1080p  2304x1106 (1080 active + OB), ROD 556, VD 623 -> 11.21 ms = 89.2 fps, window centred (start 0x11a)
 *   4: full   2304x1290 (= FHD's frame and window 0xd4..0x842), ROD 648, VD 715 -> 12.87 ms = 77.7 fps
 *   5: timing test: Canon's 3x5 786 rows, only the frame longer (VD 623, 89.2 fps): does Canon's HFR REC (its H.264
 *      encode at "119.88") accept a slower frame? Run this first.
 * Height-carrying values, found the way taller 4K's were (tall4k_r.c t4_eng; desk script hfr/src2/tall_eng.py):
 *   sensor list k2: 0x64/0x65 (3x3), 0x68/0x69 (window), 0x97 (= ROD - 3); the 9 per-gain lists Canon DMAs every
 *   HFR frame carry 0x68/0x69 too (halfword-swapped); engine lists (TG idx 5 / DEP_ALL 6 / SAP HFR members):
 *   0xD0411214/121C/1220 {h+1, ..}, 0xD041224C h/2 (no-AF rule), 0xD041397C/3990/3A10/3E00/3E04 {h-1, ..}; FROM
 *   readout record 0xE1C759F0 {2304, h}; MEM1 record 3 0xE0F2E628 {2304, h} (ROM: remap page 0xE0F2E000, read by
 *   SapSetPath on cpu1, so cpu1 is switched to the remap and probed, as taller 4K); SensorDrive mode 6 slot 10 VD /
 *   ROD / RPS / FA28 / Cartridge / Setter. The 1290-row engine values equal FHD's own [ROM]. Sensor 0x50/0x80 (VD) and
 *   0x41-0x46 (PSave timing) are Canon's run-time values; TG 61A4 = VSize - 1 at run time [decomp W2]. Not changed:
 *   SetP, 0x2c (taller 4K left both), AE tables (AE still plans an 8.34 ms frame: exposure <= 1/120 s).
 * Rule (taller 4K, SKILL frame-size gate): never change these while the path that reads them runs. Every value here is
 * read only for mode 9; HFR standby is mode 8 (photo LV list k1, slot 0, MEM1 record 7), so the set goes in while Canon
 * sits in HFR standby and comes out again only when Canon is not in mode 9. RAM / remap only; power-off restores. */
#include "dryos.h"
#include "logtext.h"
#include "tasks.h"
#include "menu.h"
#include "config.h"
#include "fio-ml.h"
#include "mem.h"
#include "romremap_r.h"
#include "hfrtall_r.h"
#include "property.h"
#include "lens.h"
#include "bmp.h"
#include "zebra.h"
#include "consts.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define HT_LOG    "ML/LOGS/HFRTALL.TXT"
#define HT_SMODE() MEM(0xef24 + 0xc)
#define HT_SLOT()  MEM(0xcfd4 + 0x70)
#define HT_SDPTR   (0xcfd4 + 0x6c)      /* SensorDrive table pointer: FROM-blob RAM copy of ROM 0xE1C75CE0 */
#define HT_SDROM   0xE1C75CE0u
#define HT_FROM    0xE1C60000u
#define HT_FROMEND 0xE1C80000u
#define HT_REC3    0xE0F2E628u          /* MEM1 record 3 (HFR REC): {2304, 786, 0, 0} */
#define HT_REC7    0xE0F2E668u          /* MEM1 record 7 (HFR standby): {2304, 922, alt 2304, alt 786} (v5.44) */
/* v5.53: defect-correction mode geometry table 0xE0F28BE0 + i * 0x94 ("SortIDResult / Index X Y Grade ID" module,
 * FUN_e0147156), HFR record id 11 at 0xE0F28FEC: +0x4C / +0x50 = frame height 786 (RAM copy 0x7C3A8.. during HFR REC,
 * camera v5.52 RAM probe: still 786 in taller REC). Suspect for the 2-row magenta line at frame rows 786/787 (develop
 * path only, raw clean): height follows the taller set. */
#define HT_DREC    0xE0F28FECu
#define HT_DCOPY   0x7C3A8u
#define HT_PATH    0x133CC

enum { HT_N_SET = 4 };                  /* settings 3, 4, 5, 6 -> column 0, 1, 2, 3 (v5.46: 6 = 3x3 +40 rows) */
struct ht_w { uint32_t rom; uint8_t sz; uint32_t old, v[HT_N_SET]; };
#define K 0xFFFFFFFFu                    /* keep Canon's value in that setting */
static const struct ht_w ht_w[] = {
    /* sensor full list k2 (HFR, ROM 0xE1C61AA0) */
    { 0xE1C61AF4, 4, 0x19201244, { 0x19201242, 0x19201242, K, 0x19201242 } },   /* w21 0x64 row pattern 3x3 */
    { 0xE1C61AF8, 4, 0x19503500, { 0x19502301, 0x19502301, K, 0x19502301 } },   /* w22 0x65 */
    { 0xE1C61AFC, 4, 0x19C1CD24, { K, K, K, K } },            /* w23 0x67 (1:1 rows sets only, ht_new11) */
    { 0xE1C61B00, 4, 0x1A0000D1, { 0x1A00011A, 0x1A0000D4, K, 0x1A000206 } },   /* w24 0x68 window start */
    { 0xE1C61B04, 4, 0x1A400847, { K, 0x1A400842, K, K } },   /* w25 0x69 window end */
    { 0xE1C61B5C, 4, 0x25C00189, { 0x25C00229, 0x25C00285, K, 0x25C0019D } },   /* w47 0x97 = ROD - 3 */
    /* per-gain lists 0..8 (LV base + 0x2264 + k * 0xac), halfword-swapped: w30 0x68, w31 0x69 */
    { 0xE1C62B08, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62B0C, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C62BB4, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62BB8, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C62C60, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62C64, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C62D0C, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62D10, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C62DB8, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62DBC, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C62E64, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62E68, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C62F10, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62F14, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C62FBC, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C62FC0, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    { 0xE1C63068, 4, 0x00D11A00, { 0x011A1A00, 0x00D41A00, K, 0x02061A00 } }, { 0xE1C6306C, 4, 0x08471A40, { K, 0x08421A40, K, K } },
    /* v5.45: sensor frame length (VD-type, list values only in HFR: Canon writes no runtime 0x50/0x7f/0x80 there, CMOS log
     * v5.41) and 0x2c (= ROD in every mode). v5.44 froze at 1106 rows: ROD 556 > sensor frame 0x50 = 462 lines. */
    { 0xE1C61AA8, 4, 0x0B00018C, { 0x0B00022C, 0x0B000288, K, 0x0B0001A0 } },   /* k2 w2 0x2c = ROD */
    /* v5.55 set k2 w5/w7/w9 (0x41/0x43/0x45, = ROD in Canon's HFR / photo-LV lists) to the new ROD as the suspected source of
     * the magenta line: camera showed no change. Back to Canon's 396 in v5.56 (the line is Hivshd's V-offset table, below). */
    { 0xE1C61ACC, 4, 0x140001CE, { 0x1400026E, 0x140002CA, 0x1400026E, 0x1400026E } },   /* k2 w11 0x50 = VD - 1 */
    { 0xE1C61B30, 4, 0x1FC101CB, { 0x1FC1026B, 0x1FC102C7, 0x1FC1026B, 0x1FC1026B } },   /* k2 w36 0x7f = 0x10000 | VD - 4 */
    { 0xE1C61B34, 4, 0x200101CB, { 0x2001026B, 0x200102C7, 0x2001026B, 0x2001026B } },   /* k2 w37 0x80 */
    { 0xE1C62B00, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 0 w28 0x50 */
    { 0xE1C62B04, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 0 w29 0x80 */
    { 0xE1C62BAC, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 1 w28 0x50 */
    { 0xE1C62BB0, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 1 w29 0x80 */
    { 0xE1C62C58, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 2 w28 0x50 */
    { 0xE1C62C5C, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 2 w29 0x80 */
    { 0xE1C62D04, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 3 w28 0x50 */
    { 0xE1C62D08, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 3 w29 0x80 */
    { 0xE1C62DB0, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 4 w28 0x50 */
    { 0xE1C62DB4, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 4 w29 0x80 */
    { 0xE1C62E5C, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 5 w28 0x50 */
    { 0xE1C62E60, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 5 w29 0x80 */
    { 0xE1C62F08, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 6 w28 0x50 */
    { 0xE1C62F0C, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 6 w29 0x80 */
    { 0xE1C62FB4, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 7 w28 0x50 */
    { 0xE1C62FB8, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 7 w29 0x80 */
    { 0xE1C63060, 4, 0x01CE1400, { 0x026E1400, 0x02CA1400, 0x026E1400, 0x026E1400 } },   /* per-gain 8 w28 0x50 */
    { 0xE1C63064, 4, 0x01CB2001, { 0x026B2001, 0x02C72001, 0x026B2001, 0x026B2001 } },   /* per-gain 8 w29 0x80 */
    /* engine init values (FROM {reg, value} lists) */
    { 0xE1C67EF4, 4, 0x031308FC, { 0x045308FC, 0x050B08FC, K, 0x033B08FC } },   /* 0xD0411214 {h+1, w-4} */
    { 0xE1C67F04, 4, 0x031308FC, { 0x045308FC, 0x050B08FC, K, 0x033B08FC } },   /* 0xD041121C */
    { 0xE1C67F0C, 4, 0x03130002, { 0x04530002, 0x050B0002, K, 0x033B0002 } },   /* 0xD0411220 */
    { 0xE1C687FC, 4, 0x00000189, { 0x00000229, 0x00000285, K, 413 } },   /* 0xD041224C h/2 */
    { 0xE1C6A080, 4, 0x031108FE, { 0x045108FE, 0x050908FE, K, 0x033908FE } },   /* 0xD041397C {h-1, ..} */
    { 0xE1C6A0A8, 4, 0x0311002E, { 0x0451002E, 0x0509002E, K, 0x0339002E } },   /* 0xD0413990 */
    { 0xE1C6A61C, 4, 0x031108FE, { 0x045108FE, 0x050908FE, K, 0x033908FE } },   /* 0xD0413A10 */
    { 0xE1C6ADF0, 4, 0x031108FE, { 0x045108FE, 0x050908FE, K, 0x033908FE } },   /* 0xD0413E00 */
    { 0xE1C6ADF8, 4, 0x03110016, { 0x04510016, 0x05090016, K, 0x03390016 } },   /* 0xD0413E04 */
    /* FROM readout record (u16 {2304, h, ..}) */
    { 0xE1C759F2, 2, 786,  { 1106, 1290, K, 826 } },
    /* SensorDrive mode 6 slot 10 (u16 VD / ROD / RPS / FA28, u32 Cartridge / Setter us) */
    { 0xE1C75D90, 2, 463,  { 623, 715, 623, 623 } },                       /* VD */
    { 0xE1C761A0, 2, 396,  { 556, 648, K, 416 } },                         /* ROD */
    { 0xE1C763A8, 2, 407,  { 567, 659, K, 427 } },                         /* RPS */
    { 0xE1C767B8, 2, 1150, { 0, 0, 0, 0 } },                             /* FA28 */
    { 0xE1C76C78, 4, 7842, { 10714, 12370, 10714, 10714 } },                 /* Cartridge us */
    { 0xE1C77088, 4, 8242, { 11114, 12770, 11114, 11114 } },                 /* Setter us */
};
#undef K
#define HT_NW (sizeof(ht_w) / sizeof(ht_w[0]))
/* settings 3..9 (index sel - 3). v5.47 bisection of the +40 set (camera: control and sensor-only recorded fine; the
 * DIGIC-only apply failed its cpu1 probe, so it never ran). v5.48 builds on the sensor side (proven) and adds one DIGIC
 * group: 7 = sensor + engine heights (receiver / D041224C / SAP lists; MEM1 records and readout record stay 786),
 * 8 = sensor + MEM1 records 3/7 + readout record at 826 (engine heights stay 786).
 * Both keep the 3x3 rows, window and VD words of set 6. 9 = control: 3x3 + window + slower frame, no height change
 * (that combination was never run: v5.42 3x3 was at VD 463, the timing test 3x5 at VD 623). */
/* v5.132 research, settings 13..16: 1:1 rows (4K's 0x64/0x65/0x67, camera-proven v5.131 test B) with 3 binned columns, taller in
 * steps to the full sensor height: 1290 / 2214 / 2694 / 3826 rows (46 OB + image), window centred on 1164 (unit = 2
 * sensor rows). Values are computed from h (ht_new11), same words as sets 3 / 4. 3826 runs at VD 2317 = 23.977 fps. */
/* v5.149 research (desk uncropped-desk.md 3, opengate60-desk.md):
 *   17 / 18: the 3826-row set at 25.000 (VD 2222, FA28 600) and exact 23.976 fps (VD 2317, FA28 350); 16 runs 56 ppm fast.
 *   19 / 20: 3x3 rows, 2304x1522 (22 OB + 1500 rows = the sensor's 4500, window 0x27..0x8f1 as Canon's photo LV) at 50 / 59.93 fps.
 * Frame = (VD x 900 + FA28 / 3) x 20 ns (Canon's 119.88: 463, 1150). v5.150: menu choices (4K raw
 * uncropped > Frame rate, HFR rows > 3:2), camera-run v5.149; back at power-on only after a finished REC (ht_ok_set). */
#define HT_F(k)  ((k) >= 10)             /* values from ht_new11's formulas */
#define HT_11(k) ((k) >= 10 && (k) <= 15) /* 1:1 rows */
#define HT_NSEL 18
static const uint16_t ht_rows[HT_NSEL] = { 1106, 1290, 786, 826, 786, 826, 786, 786, 786, 786, 1290, 2214, 2694, 3826, 3826, 3826, 1522, 1522 };   /* 7: records stay 786 */   /* MEM1 rows Canon switches to */
static const uint16_t ht_vd[HT_NSEL]   = { 623, 715, 623, 623, 623, 623, 623, 463, 463, 463, 715, 1177, 1417, 2317, 2222, 2317, 1111, 927 };
static const uint16_t ht_fa[HT_NSEL]   = { [14] = 600, [15] = 350 };
static const uint8_t ht_col[HT_NSEL]   = { 0, 1, 2, 3, 3, 3, 3 };          /* 13..16: ht_new11 */
#define HT_SEL(s) (((s) >= 3 && (s) <= 9) || ((s) >= 13 && (s) <= 20))
static int ht_sensor_side(uint32_t rom) { return rom == 0xE1C61B5C || rom == 0xE1C61AA8 || rom == 0xE1C761A0 || rom == 0xE1C763A8; }
static int ht_engine(uint32_t rom) { return rom >= 0xE1C67000 && rom < 0xE1C6B000; }
static int ht_digic_side(uint32_t rom) { return ht_engine(rom) || rom == 0xE1C759F2; }

static volatile int ht_applied;         /* setting applied (3/4/5) or 0 */
static int ht_failed_sel;               /* setting whose apply failed 3 times (no retry until the setting changes) */
static int ht_fail_n; static uint32_t ht_fail_t;   /* v5.48: tries so far, time of the last failure */
static int ht_stable_ticks;
static char ht_state[40];
static uint32_t ht_base;                /* FROM-blob RAM base (uncached) */
static uint32_t *ht_rec, *ht_rec7;      /* MEM1 records 3 / 7 in the remap (cached alias) */
static uint32_t *ht_drec;
/* v5.54: v5.53 camera showed Canon's working copy (RAM 0x7C3A8, HFR record id 11) still at 786: the ROM page patch
 * never reached it (copied before / not through the MMU). Write the copy itself, only while it is the HFR record
 * (w 2304, x 48, +0x54 68) and only outside mode 9's REC switch window; plus once right after the REC switch. */
static uint32_t ht_dram_on;
static int ht_dram_is_hfr(void)
{
    return MEM(HT_DCOPY + 4) == 2304 && MEM(HT_DCOPY + 8) == 2304 && MEM(HT_DCOPY + 0x18) == 48 && MEM(HT_DCOPY + 0x54) == 68;
}
static void ht_dram_set(uint32_t h)     /* h = taller rows, or 786 to restore */
{
    if (!ht_dram_is_hfr()) return;
    uint32_t v = MEM(HT_DCOPY + 0x4C);
    if (v != 786 && v != ht_dram_on && v != h) return;     /* not a value we know: leave it */
    MEM(HT_DCOPY + 0x4C) = h; MEM(HT_DCOPY + 0x50) = h;
    romremap_flush((void *)(HT_DCOPY + 0x4C), 8);          /* clean to RAM: readers may be uncached / DMA */
    ht_dram_on = h == 786 ? 0 : h;
}
static void ht_recs(uint32_t h)         /* record 3 h and record 7 alt h; v5.53 defect record h */
{
    ht_rec[1] = h; romremap_flush(&ht_rec[1], 4);
    ht_rec7[3] = h; romremap_flush(&ht_rec7[3], 4);
    if (ht_drec) { ht_drec[0] = h; ht_drec[1] = h; romremap_flush(ht_drec, 8); }
}

static void ht_log_(const char *fmt, ...)
{
    if (ml_shutdown_requested) return;  /* v5.139 */
    char b[200];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), lt_get(fmt), ap);
    va_end(ap);
    FILE *f = FIO_CreateFileOrAppend(HT_LOG);
    if (f) { FIO_WriteFile(f, b, MIN(n, (int)sizeof(b) - 1)); FIO_CloseFile(f); }
}
#define ht_log(fmt, ...) ht_log_(LT(fmt), ##__VA_ARGS__)   /* text in ML/data/logtext.bin */

#define HT_KEEP 0xFFFFFFFFu
static uint32_t ht_swap(uint32_t v) { return v << 16 | v >> 16; }
static uint32_t ht_new11(int i, int k)
{
    uint32_t h = ht_rows[k], vd = ht_vd[k], rod = (h + 6) / 2, us = vd * 18, o = ht_w[i].old, r = ht_w[i].rom;
    int r11 = HT_11(k);
    uint32_t n = r11 ? (h - 46) / 2 : (h - 22) * 3 / 2, ws = 1164 - n / 2, we = ws + n;     /* window, unit = 2 sensor rows */
    if (r >= 0xE1C62B00 && r <= 0xE1C6306C)     /* per-gain lists, halfword-swapped */
    {
        switch (ht_swap(o) >> 22)
        {
            case 0x50: return ht_swap(0x50u << 22 | (vd - 1));
            case 0x80: return ht_swap(0x80u << 22 | 0x10000 | (vd - 4));
            case 0x68: return ht_swap(0x68u << 22 | ws);
            case 0x69: return ht_swap(0x69u << 22 | we);
        }
        return o;
    }
    switch (r)
    {
        case 0xE1C61AF4: return r11 ? 0x19320921 : 0x19201242;
        case 0xE1C61AF8: return r11 ? 0x19401101 : 0x19502301;
        case 0xE1C61AFC: return r11 ? 0x19C1CD25 : o;
        case 0xE1C61B00: return 0x68u << 22 | ws;
        case 0xE1C61B04: return 0x69u << 22 | we;
        case 0xE1C61B5C: return 0x97u << 22 | (rod - 3);
        case 0xE1C61AA8: return 0x2cu << 22 | rod;
        case 0xE1C61ACC: return 0x50u << 22 | (vd - 1);
        case 0xE1C61B30: return 0x7fu << 22 | 0x10000 | (vd - 4);
        case 0xE1C61B34: return 0x80u << 22 | 0x10000 | (vd - 4);
        case 0xE1C67EF4: case 0xE1C67F04: case 0xE1C67F0C: return (h + 1) << 16 | (o & 0xFFFF);
        case 0xE1C687FC: return h / 2;
        case 0xE1C6A080: case 0xE1C6A0A8: case 0xE1C6A61C: case 0xE1C6ADF0: case 0xE1C6ADF8: return (h - 1) << 16 | (o & 0xFFFF);
        case 0xE1C759F2: return h;
        case 0xE1C75D90: return vd;
        case 0xE1C761A0: return rod;
        case 0xE1C763A8: return rod + 11;
        case 0xE1C767B8: return ht_fa[k];
        case 0xE1C76C78: return us - 500;
        case 0xE1C77088: return us - 100;
    }
    return o;
}
static uint32_t ht_new(int i, int k)    /* k = sel - 3 */
{
    if (HT_F(k)) return ht_new11(i, k);
    uint32_t r = ht_w[i].rom;
    if ((k == 4 && r == 0xE1C759F2) || (k == 5 && ht_engine(r)) || (k == 6 && (ht_digic_side(r) || ht_sensor_side(r))))
        return ht_w[i].old;
    uint32_t v = ht_w[i].v[ht_col[k]];
    return v == HT_KEEP ? ht_w[i].old : v;
}

static uint32_t ht_rd(int i)
{
    uint32_t a = ht_base + (ht_w[i].rom - HT_FROM);
    return ht_w[i].sz == 2 ? *(volatile uint16_t *)a : MEM(a);
}
static void ht_wr(int i, uint32_t v)
{
    uint32_t a = ht_base + (ht_w[i].rom - HT_FROM);
    void *c = (void *)(a & ~0x40000000u);   /* cached alias, then clean: cached and uncached readers agree */
    if (ht_w[i].sz == 2) *(uint16_t *)c = v; else *(uint32_t *)c = v;
    romremap_flush(c, ht_w[i].sz);
    if (ht_w[i].sz == 2) { if (*(volatile uint16_t *)a != v) *(volatile uint16_t *)a = v; }
    else if (MEM(a) != v) MEM(a) = v;
}

int hfrtall_applied(void) { return ht_applied; }
int hfrtall_rows(void) { return ht_applied ? ht_rows[ht_applied - 3] : 786; }
int hfrtall_vd(void) { return ht_applied ? ht_vd[ht_applied - 3] : 463; }
int hfrtall_fa28(void) { return ht_applied ? ht_fa[ht_applied - 3] : 0; }
int hfrtall_33(void) { return ht_applied >= 19 ? 1 : ht_applied >= 13 ? 11 : ht_applied == 3 || ht_applied == 4 || ht_applied >= 6; }
const char *hfrtall_state(void) { return ht_state; }


/* v5.49 desk (hfr-desk.md 6g): Canon's SAP drivers and the Warp parameters hard-code SAP mode 3 (HFR REC) sizes as
 * ROM code immediates (switch on the SAP / captain mode), not from the MEM1 record. 4K's cases don't carry a height
 * (SapHivshd +0xc = 0 for 1:1 modes, Rshd factor 1), which is why taller 4K never needed them. Patched in the ROM remap
 * (pages 0xE08F3000 / 0xE08F4000 / 0xE06E2000), I-caches of both cores invalidated, only for sets with a taller MEM1. */
enum { HC_MOVW, HC_MOVS, HC_BYTE, HC_HW };
struct ht_c { uint32_t a; uint8_t kind, rd; uint32_t old; };    /* MOVW/MOV.W old = hw1 | hw2 << 16 */
static const struct ht_c ht_c[] = {
    { 0xE08F3A42, HC_MOVW, 0,  0x6024F240 },   /* SapHivshd case 3: +0xc = 2h (0x624) */
    { 0xE08F3A3C, HC_MOVS, 0,  0x2038 },       /* SapHivshd case 3: +0x14 v-grid = roundup4(ceil(h/16) + 4) (56) */
    { 0xE08F4CDA, HC_MOVW, 1,  0x713EF44F },   /* SapOrbben case 3: OB end line h - 26 (mov.w #760 -> movw) */
    { 0xE08F4815, HC_BYTE, 0,  0x04 },         /* SapRshd tbb case 3 -> case 2 (FHD's 3/3 factors; Canon's 3/5) */
    { 0xE06E2238, HC_MOVW, 0,  0x3012F240 },   /* Warp CaptainNavigatorParam case 4: 786 -> h */
    { 0xE06E239C, HC_MOVW, 11, 0x3B12F240 },   /* Warp (same file): 786 -> h */
    { 0xE06E26FC, HC_MOVW, 0,  0x3012F240 },   /* Warp size getter case 4 */
    { 0xE06E2758, HC_MOVW, 0,  0x3012F240 },   /* Warp size getter case 4 */
    { 0xE00921F6, HC_HW,   0,  0x62A5 },       /* v5.137 FUN_e0092140: live view path 6 flips 0xD11C per frame and clears job +0x28
                                                * (display) on every other one: str r5,[r4,#0x28] -> nop */
};
#define HT_NC (sizeof(ht_c) / sizeof(ht_c[0]))
static int ht_code_on;
static uint32_t ht_c_val(unsigned i, uint32_t h)
{
    switch (i)
    {
        case 0: return 2 * h;
        case 1: { uint32_t g = (h + 15) / 16 + 4; g = (g + 3) & ~3u; return MIN(g, 144); }   /* v5.132: 144 = Canon's longest (4K), also run at 2694 rows */
        case 2: return h - 26;
        case 3: return 0x0a;
        case 8: return h >= 2214 ? 0xBF00 : 0x62A5;    /* 24..47 fps; shorter sets run above the 60 /s the screen path is known to do */
        default: return h;
    }
}
static uint32_t ht_c_enc(unsigned i, uint32_t v)
{
    if (ht_c[i].kind == HC_MOVW)
        return (0xF240u | (((v >> 11) & 1) << 10) | ((v >> 12) & 0xF)) | ((((v >> 8) & 7) << 12 | (uint32_t)ht_c[i].rd << 8 | (v & 0xFF)) << 16);
    if (ht_c[i].kind == HC_MOVS) return 0x2000u | (v & 0xFF);
    if (ht_c[i].kind == HC_HW) return v;
    return v & 0xFF;
}
static uint32_t ht_c_rd(unsigned i)
{
    uint8_t *r = romremap_ram(ht_c[i].a);
    if (!r) return 0xDEADBEEF;
    if (ht_c[i].kind == HC_MOVW) return *(uint16_t *)r | (uint32_t)*(uint16_t *)(r + 2) << 16;
    if (ht_c[i].kind == HC_MOVS || ht_c[i].kind == HC_HW) return *(uint16_t *)r;
    return *r;
}
static void ht_c_wr(unsigned i, uint32_t w)
{
    uint8_t *r = romremap_ram(ht_c[i].a);
    if (!r) return;
    if (ht_c[i].kind == HC_MOVW) { *(uint16_t *)r = w; *(uint16_t *)(r + 2) = w >> 16; romremap_flush(r, 4); }
    else if (ht_c[i].kind == HC_MOVS || ht_c[i].kind == HC_HW) { *(uint16_t *)r = w; romremap_flush(r, 2); }
    else { *r = w; romremap_flush(r, 1); }
}
static void ht_code_sync(void)          /* new instructions visible to both cores (cpu1: the probe runs ICIALLU) */
{
    _sync_caches();
    int c = -1, n = 0; uint32_t v = 0;
    romremap_cpu1(0, &c, &v, &n);
}
static int ht_code_check(void)
{
    int bad = 0;
    for (unsigned i = 0; i < HT_NC; i++)
    {
        uint32_t ram = ht_c_rd(i), rom = ht_c[i].kind == HC_MOVW ? (*(volatile uint16_t *)ht_c[i].a | (uint32_t)*(volatile uint16_t *)(ht_c[i].a + 2) << 16) :
                       ht_c[i].kind == HC_MOVS || ht_c[i].kind == HC_HW ? *(volatile uint16_t *)ht_c[i].a : *(volatile uint8_t *)ht_c[i].a;
        if (ram != ht_c[i].old || rom != ht_c[i].old) { bad++; ht_log("  code %08x: RAM %x view %x, want %x\n", (int)ht_c[i].a, (int)ram, (int)rom, (int)ht_c[i].old); }
    }
    return bad;
}
static void ht_code_apply(uint32_t h)
{
    for (unsigned i = 0; i < HT_NC; i++) ht_c_wr(i, ht_c_enc(i, ht_c_val(i, h)));
    ht_code_sync();
    ht_code_on = 1;
    int c = -1, n = 0; uint32_t v = 0;
    int r = romremap_cpu1(0xE08F3A44, &c, &v, &n);
    ht_log("  code: %d patches (2h %d, grid %d, OB end %d, Rshd 3/3, Warp h %d); cpu1 sees Hivshd hw2 %x (want %x, rc %x)\n",
           (int)HT_NC, (int)ht_c_val(0, h), (int)ht_c_val(1, h), (int)ht_c_val(2, h), (int)h, (int)(v & 0xFFFF),
           (int)(ht_c_enc(0, ht_c_val(0, h)) >> 16), r);
}
static void ht_code_restore(void)
{
    if (!ht_code_on) return;
    for (unsigned i = 0; i < HT_NC; i++) ht_c_wr(i, ht_c[i].old);
    ht_code_sync();
    ht_code_on = 0;
}

/* v5.50 screen view (hfr-desk.md 6h). Canon's HFR REC display / H.264 picture: MvRawPro cuts 2248x762 from MEM1 (valid
 * record 0xE122513C, key 9), MvDevelop develops 2240x756 (entry 4, record 0xE1239E2C) and Opti (MvPostDevelop entry 13)
 * resizes it to 1280x720 with k {-768, -51}: 1.75 across, 1.05 down = Canon's 3x5 aspect correction (5/3). With 3x3 rows
 * that is a 5/3 vertical stretch of the top 762 rows (camera v5.49). Canon's HD 720p 59.94 (key 8) does the 3x3 case:
 * 2240x1260 develop (MvDev entry 14, FHD record) -> Opti entry 10, k {-768, -768}, origin 480 / 270, +0x9C 1493 (= 4480 / 3
 * rows, entry 13 has 896 = 4480 / 5) -> 1280x720 square. So: the HFR REC lookups (key 9 only; standby is key 11 and keeps
 * entries 4 / 13) point at Canon's HD entries, and the REC cut gets the taller height (FHD's 2248x1266 at 1290 rows).
 * Rows the cut doesn't fill (1080p: 1082 of 1266) are cleared once after the REC switch (else the last FHD frame shows). */
CONFIG_INT("r.rawrec.hfrview", hfrtall_view, 1);
struct ht_vw { uint32_t a, old; };
static const struct ht_vw ht_vw[] = {
    { 0xE1225140, 786 },        /* REC valid area (MvRawPro entry 3) in_h */
    { 0xE1225154, 762 },        /* cut h (LTKIDS) */
    { 0xE1225164, 762 },        /* Win28 h (EDMAC write to MEMNAVI 0x10012) */
    { 0xE123928C, 4 },          /* MvDevelop lookup {9, 0, 0, 4}: entry 4 -> 14 (HD 720p, record 0xE1239CF4 2240x1260) */
    { 0xE11D3FD8, 13 },         /* MvPostDevelop lookup {9, 0, 0, 0, 13}: entry 13 -> 10 (HD 720p, k -768 / -768) */
    { 0xE11D4D0C, 270 },        /* v5.59: PostDev entry 10 +0x88 Opti origin y (u16, +0x8A = 0); changed only by the centre test */
    { 0xE122514C, 23 },         /* v5.133: REC cut y (1:1 rows: 45, below 46 OB rows; odd like Canon's) */
    { 0xE123998C, 0xE1239CF4 }, /* v5.133: MvDev entry 14 record -> ML's copy with a 3-row read step (1:1 rows) */
};
/* v5.133 1:1 rows screen (hfr-desk.md): rows are 1/3 as tall as columns are wide, so the developer reads every 3rd row of
 * the cut. Record +0x14 (right skip) only enters the read pitch (FUN_e091fcf4: +0x10 + +0x14 + 4 + 2240 + 4), so
 * +0x14 = 2 * 2248 = pitch 3 rows; an odd step keeps the Bayer order. Standby (key 11, entry 4) and FHD (own entries)
 * keep Canon's records: only entry 14 points at the copy. Raw (MEM1) is tapped before all this. */
#define HT_V_REC    0xE1239CF4u
#define HT_V_RECN   40                  /* words; the developer reads +0x00..+0x98 */
#define HT_V_STEP   3
#define HT_V_ROWS   1270                /* rows the developer reads (1260 + margins 3 + 3 + 4) */
static uint32_t ht_v_rec[HT_V_RECN] __attribute__((aligned(64)));
static int ht_view_11;                 /* the view words are the 1:1 rows ones */
#define HT_NV (sizeof(ht_vw) / sizeof(ht_vw[0]))
#define HT_V_CUTMAX 1266
#define HT_V_BUF    0x658A0000u     /* MEMNAVI 0x10012 (uncached), 0xDE8FF4 B; 12-bit cut rows of 2248 px = 3372 B */
#define HT_V_ROWB   3372u
static uint32_t ht_view_on;           /* rows the view words were applied for, 0 = Canon's */
static uint32_t ht_v_cut(uint32_t h) { return ht_view_11 ? h - 46 : h - 24 < HT_V_CUTMAX ? h - 24 : HT_V_CUTMAX; }
/* rows of the cut the developer sees / rows of the cut its read reaches (1:1 rows: every 3rd row) */
static uint32_t ht_v_eff(uint32_t h) { uint32_t c = ht_view_11 ? ht_v_cut(h) / HT_V_STEP + 3 : ht_v_cut(h); return c < HT_V_CUTMAX ? c : HT_V_CUTMAX; }
static uint32_t ht_v_need(void) { return ht_view_11 ? HT_V_STEP * (HT_V_ROWS - 1) + 1 : HT_V_CUTMAX; }
/* v5.59 centre test (desk hfr-centre-desk.md, hfr-desk.md 6k): the developed picture is cut - 3 rows of the 1260-row
 * Opti input, at the top. Opti zooms about the input centre after adding the origin, so the origin acts in OUTPUT px
 * (fits v5.13 S1b): moving the picture to the middle of the 720-row output = origin y 270 - (1260 - (cut - 3)) / 3.5
 * (1080p: 218, +40: 138, full: 270). Variant 2 = the other reading (input px): 270 - (1260 - (cut - 3)) / 2 (1080p:
 * 180). The window then starts above input row 0: what Opti shows there (black / edge rows / green / memory) is the
 * question the test answers. Not saved (a freeze must not come back at the next boot). */
int hfrtall_cen = 1;                    /* v5.65: centred by default (camera-proven v5.59..v5.64) */
static int ht_view_cen;                 /* centre variant the view words were applied with */
static uint32_t ht_v_oy(uint32_t h, int cen)
{
    uint32_t c = ht_v_eff(h);
    if (!cen || c >= HT_V_CUTMAX) return 270;
    uint32_t d = 1260 - (c - 3);
    return cen == 1 ? 270 - (2 * d + 3) / 7 : 270 - d / 2;
}
static uint32_t ht_v_new(unsigned i, uint32_t h)
{
    if (i == 6) return ht_view_11 ? 45 : h > 1290 ? (23 + (h - 24 - HT_V_CUTMAX) / 2) | 1 : ht_vw[i].old;   /* v5.149: 3x3 above 1290 rows: the middle 1266 */
    if (i == 7) return ht_view_11 ? (uint32_t)ht_v_rec : ht_vw[i].old;
    return i == 0 ? h : i < 3 ? ht_v_cut(h) : i == 3 ? 14 : i == 4 ? 10 : ht_v_oy(h, ht_view_cen);
}
/* ML's record copy; 0 = Canon's record is not the expected one or the cut doesn't fit the buffer */
static int ht_v_mkrec(uint32_t h)
{
    static const struct { uint8_t o; uint16_t v; } w[] = { { 0x08, 0 }, { 0x0C, 0 }, { 0x10, 0 }, { 0x14, 0 }, { 0x18, 3 }, { 0x1C, 3 }, { 0x20, 4 },
        { 0x24, 4 }, { 0x60, 2240 }, { 0x64, 0 }, { 0x6C, 0 }, { 0x70, 1260 }, { 0x74, 0 }, { 0x7C, 3 }, { 0x94, 2240 }, { 0x98, 1260 } };
    for (unsigned i = 0; i < sizeof(w) / sizeof(w[0]); i++) if (MEM(HT_V_REC + w[i].o) != w[i].v) return 0;
    uint32_t c = ht_v_cut(h), n = ht_v_need();
    if (h < 1290 || 45 + c > h || (c > n ? c : n) * HT_V_ROWB > 0xDE8FF4) return 0;
    for (int i = 0; i < HT_V_RECN; i++) ht_v_rec[i] = MEM(HT_V_REC + 4 * i);
    ht_v_rec[0x14 / 4] = (HT_V_STEP - 1) * 2248;
    romremap_flush(ht_v_rec, sizeof(ht_v_rec));
    return 1;
}
static void ht_v_wr(unsigned i, uint32_t v)
{
    uint32_t *r = (uint32_t *)romremap_ram(ht_vw[i].a);
    if (!r) return;
    *r = v; romremap_flush(r, 4);
}
static int ht_v_cpu1(uint32_t h)        /* cpu1 drops each line and reads it back: 1 = all as wanted */
{
    int ok = 1;
    for (unsigned i = 0; i < HT_NV; i++)
    {
        int c = -1, n = 0; uint32_t v = 0;
        int r = romremap_cpu1(ht_vw[i].a, &c, &v, &n);
        if (r || v != (h ? ht_v_new(i, h) : ht_vw[i].old)) ok = 0;
    }
    return ok;
}
static int ht_view_wanted(int sel) { return hfrtall_view && (sel == 3 || sel == 4 || sel == 6 || HT_F(sel - 3)); }
static void ht_view_restore(void)
{
    if (!ht_view_on) return;
    for (unsigned i = 0; i < HT_NV; i++) ht_v_wr(i, ht_vw[i].old);
    ht_v_cpu1(0);
    ht_view_on = 0;
    ht_log("t=%d HFR tall screen: Canon's view words restored\n", get_ms_clock());
}
static void ht_view_apply(uint32_t h, int r11)
{
    if (ht_view_on == h && ht_view_cen == hfrtall_cen && ht_view_11 == r11) return;
    ht_view_restore();
    ht_view_11 = r11;
    ht_view_cen = hfrtall_cen;
    int bad = 0;
    for (unsigned i = 0; i < HT_NV; i++)
    {
        uint32_t *r = (uint32_t *)romremap_ram(ht_vw[i].a);
        if (!r || *r != ht_vw[i].old || MEM(ht_vw[i].a) != ht_vw[i].old)
        { bad++; ht_log("  view %08x: RAM %x view %x, want %x\n", (int)ht_vw[i].a, r ? (int)*r : -1, (int)MEM(ht_vw[i].a), (int)ht_vw[i].old); }
    }
    if (MEM(0xE1239280) != 9 || MEM(0xE11D3FC8) != 9) bad++;     /* lookup keys */
    if (MEM(0xE11D4D08) != 0x01E00101 || MEM(0xE11D4D14) != 0xE11D3E4C) bad++;  /* v5.59: entry 10 origin x / RectSkip, k record */
    if (r11 && !ht_v_mkrec(h)) { bad++; ht_log("  view: develop record not as expected\n"); }
    if (bad) { ht_log("t=%d HFR tall screen: %d words unexpected, Canon's view kept\n", get_ms_clock(), bad); return; }
    for (unsigned i = 0; i < HT_NV; i++) ht_v_wr(i, ht_v_new(i, h));
    if (!ht_v_cpu1(h))
    {
        for (unsigned i = 0; i < HT_NV; i++) ht_v_wr(i, ht_vw[i].old);
        ht_v_cpu1(0);
        ht_log("t=%d HFR tall screen: cpu1 read-back failed, Canon's view kept\n", get_ms_clock());
        return;
    }
    ht_view_on = h;
    ht_log("t=%d HFR tall screen: REC cut 2248x%d, develop 2240x1260 (MvDev 14), Opti -> 1280x720 k -768/-768 (PostDev 10), origin y %d (centre test %d), read step %d; cpu1 sees all\n",
           get_ms_clock(), (int)ht_v_cut(h), (int)ht_v_oy(h, ht_view_cen), ht_view_cen, r11 ? HT_V_STEP : 1);
}

/* v5.56: the magenta line at frame rows 786/787 (hfr-desk.md 6i, desk 2026-12-02). SapHivshd loads a per-row V-offset
 * table by DMA: 2h words = 2 x s16 per row (even / odd column; 0x4000 = no offset, 1/32 LSB, subtracted). The pointer
 * comes from Canon's LvGainDependant object (*0xD1C8, FUN_e01f5af0): FHD (scan mode 5) +0x260 + 4 * g, HFR REC (mode 6
 * slot 10/11) +0x270 + 4 * g, g = ISO group 0..3. The tables are items {id 0x0105xxxx, size + 8} of the FROM blob at
 * 0xE1720000 (RAM 0x44226400), back to back: FHD 1290 rows (5160 B), HFR 786 rows (3144 B). v5.49 made the DMA length
 * follow the taller height (code patch 0: 2h), so rows 786/787 got the NEXT item's 8-byte header {0x010502D3, 0xC50}
 * as offsets (about +500 LSB before white balance = the magenta line; raw is tapped before Hivshd) and rows 788.. the
 * next ISO group's rows 0... The same driver's V grid (pVirGain, 4 values per 64 rows; LvIRCorrectDepend object
 * *0x1AF58, 26 aperture tables: FHD +0x148 88 values, HFR REC +0x1B0 56 values) over-reads the same way with the
 * patched grid count (code patch 1).
 * Fix: while a taller set is applied, the HFR REC pointers point at Canon's FHD tables: 1290 rows / 88 grid values
 * are the lengths the patched counts ask for (shorter sets read a prefix), and ISO group 0 is all 0x4000 in both.
 * Plain RAM pointers in two heap objects, read only when Hivshd is set up for mode 9; written and restored outside
 * mode 9. Canon may rebuild the objects (LV restart): the tick checks and redirects again. */
CONFIG_INT("r.rawrec.hfrtab", hfrtall_tab, 2);
#define HT_GD      0xD1C8u              /* -> LvGainDependant object (0x324 B) */
#define HT_IR      0x1AF58u             /* -> LvIRCorrectDepend object */
#define HT_T_NV    4
#define HT_T_NI    26
static uint32_t ht_tab_on;              /* 0 Canon's, 1 V offset redirected, 2 + V grid */
static int ht_tab_fail;                 /* guards failed for this set: no retry until the set / menu changes */
static uint32_t ht_tab_sv[HT_T_NV + HT_T_NI];
static int ht_tab_obj(uint32_t o) { return o >= 0x10000u && o < 0x40000000u && !(o & 3); }
static int ht_tab_item(uint32_t p, uint32_t size)      /* p = table pointer: item header {0x0105xxxx, size + 8} in front */
{
    if (p - 0x44226408u >= 0x508000u || (p & 3)) return 0;     /* inside the blob's RAM copy (0x44226400, 0x5085C4 B) */
    return MEM(p - 8) >> 16 == 0x0105 && MEM(p - 4) == size + 8;
}
/* one pointer group: n pointers at obj + hfr become those at obj + fhd; 0 = fine */
static int ht_tab_grp(uint32_t obj, uint32_t fhd, uint32_t hfr, int n, uint32_t fsz, uint32_t hsz, uint32_t *sv, int write, uint32_t own)
{
    int bad = 0;
    for (int k = 0; k < n; k++)
    {
        uint32_t f = MEM(obj + fhd + 4 * k), h = MEM(obj + hfr + 4 * k);
        if (!ht_tab_item(f, fsz) || !(h == f || (own && h == own) ? ht_tab_item(sv[k], hsz) : ht_tab_item(h, hsz))) { bad++; continue; }
        if (!write) continue;
        if (own) f = own;
        if (h != f) sv[k] = h;          /* h == f: redirected before (object kept), Canon's pointer is still in sv */
        MEM(obj + hfr + 4 * k) = f;
    }
    return bad;
}
/* v5.132 research: sets above 1290 rows need longer tables than any Canon ships. ML's own: V offset 2 x s16 per row, all 0x4000
 * (= no offset, what Canon's ISO group 0 holds); V grid = Canon's first FHD aperture table, its last 4-value node held up
 * to 144 values. Both only shape the developed picture (screen / MP4): MEM1, i.e. the raw, is tapped before Hivshd. */
#define HT_OWN_VO  (3840 * 4)           /* bytes: V offset for up to 3840 rows */
#define HT_OWN_VG  (144 * 2)
static uint32_t ht_own;                 /* uncached address of the V offset table, 0 = not allocated; grid right behind */
static int ht_own_make(uint32_t ir)
{
    if (!ht_own)
    {
        void *b = fio_malloc(HT_OWN_VO + HT_OWN_VG + 64);
        if (!b) return 0;
        ht_own = (((uint32_t)b + 63) & ~63u) | 0x40000000u;
    }
    for (int i = 0; i < HT_OWN_VO; i += 4) MEM(ht_own + i) = 0x40004000;
    volatile uint16_t *f = (volatile uint16_t *)MEM(ir + 0x148), *o = (volatile uint16_t *)(ht_own + HT_OWN_VO);
    for (int i = 0; i < 144; i++) o[i] = f[i < 88 ? i : 84 + (i & 3)];
    return MEM(ht_own) == 0x40004000 && o[143] == f[87];
}
/* where the HFR REC pointers go: ML's tables (on == 3) or Canon's FHD ones */
static uint32_t ht_tab_v(uint32_t g, int k, int on)  { return on == 3 ? ht_own : MEM(g + 0x260 + 4 * k); }
static uint32_t ht_tab_g(uint32_t ir, int k, int on) { return on == 3 ? ht_own + HT_OWN_VO : MEM(ir + 0x148 + 4 * k); }
static int ht_tab_want(int sel)         /* sel = applied setting */
{
    uint32_t h = ht_rows[sel - 3];
    return h == 786 ? 0 : h > 1290 ? 3 : hfrtall_tab;
}
static void ht_tab_restore(void)
{
    if (!ht_tab_on) return;
    uint32_t g = MEM(HT_GD), ir = MEM(HT_IR);
    int n = 0;
    if (ht_tab_obj(g))
        for (int k = 0; k < HT_T_NV; k++)
            if (MEM(g + 0x270 + 4 * k) == ht_tab_v(g, k, ht_tab_on) && ht_tab_item(ht_tab_sv[k], 786 * 4)) { MEM(g + 0x270 + 4 * k) = ht_tab_sv[k]; n++; }
    if (ht_tab_obj(ir))
        for (int k = 0; k < HT_T_NI; k++)
            if (MEM(ir + 0x1B0 + 4 * k) == ht_tab_g(ir, k, ht_tab_on) && ht_tab_item(ht_tab_sv[HT_T_NV + k], 112)) { MEM(ir + 0x1B0 + 4 * k) = ht_tab_sv[HT_T_NV + k]; n++; }
    ht_tab_on = 0;
    ht_log("t=%d HFR tall tables: Canon's %d HFR pointers restored\n", get_ms_clock(), n);
}
/* want: 0 Canon's, 1 V offset, 2 V offset + V grid. Only outside mode 9. */
static void ht_tab_sync(int want)
{
    uint32_t g = MEM(HT_GD), ir = MEM(HT_IR);
    if (ht_tab_on && !(ht_tab_obj(g) && MEM(g + 0x270) == ht_tab_v(g, 0, ht_tab_on) &&
                       (ht_tab_on < 2 || (ht_tab_obj(ir) && MEM(ir + 0x1B0) == ht_tab_g(ir, 0, ht_tab_on)))))
    {
        ht_log("t=%d HFR tall tables: Canon rebuilt its objects (%x / %x): redirecting again\n", get_ms_clock(), (int)g, (int)ir);
        ht_tab_on = 0;                  /* a fresh object holds Canon's pointers; a kept one is handled per pointer */
    }
    if ((int)ht_tab_on == want) return;
    if (ht_tab_on) ht_tab_restore();
    if (!want) { ht_tab_fail = 0; return; }
    if (ht_tab_fail == want) return;
    uint32_t ov = 0, og = 0;
    int bad = ht_tab_obj(g) ? ht_tab_grp(g, 0x260, 0x270, HT_T_NV, 1290 * 4, 786 * 4, ht_tab_sv, 0, want == 3 ? ht_own : 0) : 100;
    if (want > 1) bad += ht_tab_obj(ir) ? ht_tab_grp(ir, 0x148, 0x1B0, HT_T_NI, 176, 112, ht_tab_sv + HT_T_NV, 0, want == 3 && ht_own ? ht_own + HT_OWN_VO : 0) : 100;
    if (!bad && want == 3) { if (ht_own_make(ir)) { ov = ht_own; og = ht_own + HT_OWN_VO; } else bad = 200; }
    if (bad)
    {
        ht_tab_fail = want;
        ht_log("t=%d HFR tall tables: %d pointers unexpected (objects %x / %x): Canon's tables kept, the line stays\n", get_ms_clock(), bad, (int)g, (int)ir);
        return;
    }
    ht_tab_grp(g, 0x260, 0x270, HT_T_NV, 1290 * 4, 786 * 4, ht_tab_sv, 1, ov);
    if (want > 1) ht_tab_grp(ir, 0x148, 0x1B0, HT_T_NI, 176, 112, ht_tab_sv + HT_T_NV, 1, og);
    ht_tab_on = want; ht_tab_fail = 0;
    ht_log("t=%d HFR tall tables: HFR REC V offset %x -> %s %x (4 ISO groups)%s, mode %d\n", get_ms_clock(), (int)ht_tab_sv[0],
           want == 3 ? "ML's" : "FHD's", (int)MEM(g + 0x270), want == 3 ? ", V grid -> ML's (144 values)" : want > 1 ? ", V grid -> FHD's (26 tables)" : "", (int)HT_SMODE());
}

#ifdef RT_RESEARCH
/* v5.134 screen frame counter (read-only, RAM only): how many live view frames reach the LCD / EVF. Polls for 2 s:
 * the VRAM pointer Canon's display uses (3 buffers rotate: one change = one new picture), raw2yuv's frame counter
 * (stage +0x70) and the 4 Epp jobs at 0x3AE10 (stride 0x14C): +0x14 frame, +0x24 / +0x28 / +0x30 per-frame flags,
 * +0x64 display VRAM, +0x118 repeat count, as last seen before the job is reused. */
#define HT_FC_K 10
static volatile int ht_fc_busy;
static void ht_fc_run(const char *what)
{
    static const uint16_t off[HT_FC_K] = { 0x14, 0x24, 0x28, 0x30, 0x64, 0x118, 0x20, 0x34, 0x3C, 0xCC };   /* v5.136: + second-field, bad frame (x2) */
    uint32_t cur[4][HT_FC_K], mode = HT_SMODE(), st = MEM(0x83E0);
    if (ht_fc_busy) return;
    if (st < 0x1000 || st >= 0x3FFFFF00) { ht_log("  screen counter: no raw2yuv stage (%x)\n", (int)st); return; }
    ht_fc_busy = 1;
    int polls = 0, flips = 0, jobs = 0, shown = 0;
    uint32_t t0 = get_ms_clock(), now = t0, prev = t0, gap = 0, tf = 0, fmin = 9999, fmax = 0;
    uint32_t c0 = MEM(st + 0x70), va = YUV422_LV_BUFFER_DISPLAY_ADDR;
    for (int j = 0; j < 4; j++) for (int k = 0; k < HT_FC_K; k++) cur[j][k] = MEM(0x3AE10 + 0x14C * j + off[k]);
    while (now - t0 < 2000 && HT_SMODE() == mode)
    {
        msleep(4);
        now = get_ms_clock(); polls++;
        if (now - prev > gap) gap = now - prev;
        prev = now;
        uint32_t v = YUV422_LV_BUFFER_DISPLAY_ADDR;
        if (v != va)
        {
            va = v; flips++;
            if (tf) { uint32_t d = now - tf; if (d < fmin) fmin = d; if (d > fmax) fmax = d; }
            tf = now;
        }
        for (int j = 0; j < 4; j++)
        {
            uint32_t n[HT_FC_K];
            for (int k = 0; k < HT_FC_K; k++) n[k] = MEM(0x3AE10 + 0x14C * j + off[k]);
            if (n[0] != cur[j][0])
            {
                jobs++; if (cur[j][4]) shown++;
            }
            for (int k = 0; k < HT_FC_K; k++) cur[j][k] = n[k];
        }
    }
    uint32_t ms = now - t0, c1 = MEM(st + 0x70); if (!ms) ms = 1;
    ht_log("t=%d screen counter %s: mode %d slot %d, %d ms, %d polls (longest gap %d ms), %s\n", (int)t0, what, (int)mode, (int)HT_SLOT(),
           (int)ms, polls, (int)gap, R_LV_ON_EVF() ? "EVF" : "LCD");
    ht_log("  exposure rows %d of VD %d (0xEF48 / 0xEF38), AE frame cap %d us, PROP_SHUTTER raw %d\n", (int)MEM(0xEF48), (int)MEM(0xEF38),
           (int)MEM(0x022ED734), lens_info.raw_shutter);
    ht_log("  live view path %d, toggle %d, code e00921f6 = %x\n", (int)MEM(0xD108), (int)MEM(0xD11C), (int)*(volatile uint16_t *)0xE00921F6);
    ht_log("  new pictures %d = %d.%d /s (gap %d..%d ms); raw2yuv frames %d = %d.%d /s; jobs ended %d, with a screen buffer %d\n",
           flips, (int)(flips * 1000 / ms), (int)(flips * 10000 / ms % 10), flips > 1 ? (int)fmin : 0, (int)fmax,
           (int)(c1 - c0), (int)((c1 - c0) * 1000 / ms), (int)((c1 - c0) * 10000 / ms % 10), jobs, shown);
    ht_fc_busy = 0;
}
static void ht_fc_task(void *unused)    /* standby reference, 1.5 s after the automatic HFR off / on */
{
    msleep(1500);
    if (HT_SMODE() == 8) ht_fc_run("standby");
}
/* v5.137: count the screen rate 2 s into every taller REC clip. */
static volatile int ht_bf_busy;
static void ht_bf_task(void *unused)
{
    msleep(2000);
    if (HT_SMODE() == 9) ht_fc_run("REC");
    ht_bf_busy = 0;
}
#endif
/* rectest, once the HFR REC switch has settled: RawPro now writes only cut rows; clear the rest of the 1266 rows the
 * developer reads (else the last FHD frame's bottom shows under the picture) */
void hfrtall_rec_settled(void)
{
#ifdef RT_RESEARCH  /* v5.139: v5.52's RAM probe and v5.63's Opti dump are gone: the dump wrote 2900 lines one by one, 27..30 s after
                     * a clip, with this status task stuck in it ("stopping..." stayed up); riz switched off inside it (hang) */
    if (!ht_bf_busy) { ht_bf_busy = 1; task_create("ht_bf", 0x1e, 0x1000, ht_bf_task, 0); }
#endif
    uint32_t h0 = MEM(HT_DCOPY + 0x4C);
    if (ht_applied && hfrtall_rows() != 786) ht_dram_set(hfrtall_rows());
    ht_log("t=%d HFR REC settled: defect geometry copy %x: w %d h %d -> %d/%d +54 %d (rows %d)\n", get_ms_clock(), (int)HT_DCOPY,
           (int)MEM(HT_DCOPY + 4), (int)h0, (int)MEM(HT_DCOPY + 0x4C), (int)MEM(HT_DCOPY + 0x50), (int)MEM(HT_DCOPY + 0x54), hfrtall_rows());
    {
        uint32_t g = MEM(HT_GD), ir = MEM(HT_IR);       /* v5.56: proof of what Hivshd was given at this REC switch */
        ht_log("  tables %d: HFR REC V offset %x (FHD %x), V grid %x (FHD %x)\n", (int)ht_tab_on,
               ht_tab_obj(g) ? (int)MEM(g + 0x270) : 0, ht_tab_obj(g) ? (int)MEM(g + 0x260) : 0,
               ht_tab_obj(ir) ? (int)MEM(ir + 0x1B0) : 0, ht_tab_obj(ir) ? (int)MEM(ir + 0x148) : 0);
    }
    if (!ht_view_on) return;
    ht_log("  screen: PostDev entry %x (want e11d4c84), origin y word %x, Opti offset regs set0 %x set1 %x (centre test %d)\n",
           (int)MEM(0x18D90), (int)MEM(0xE11D4D0C), (int)*(volatile uint32_t *)0xD0450350, (int)*(volatile uint32_t *)0xD04505A0, ht_view_cen);
    uint32_t c = ht_v_cut(ht_view_on), n = ht_v_need();
    if (ht_view_11) ht_log("  screen 1:1 rows: read pitch %d (want 6744), develop %dx%d, cut %d, rows read to %d\n", (int)MEM(0x2672C),
                           (int)MEM(0x26740), (int)MEM(0x26744), (int)c, (int)n);
    if (c >= n) return;
    if (MEM(0xD530)) { ht_log("  screen: Canon 10-bit output on, rows %d.. not cleared\n", (int)c); return; }
    memset((void *)(HT_V_BUF + c * HT_V_ROWB), 0, (n - c) * HT_V_ROWB);
    ht_log("t=%d HFR tall screen: rows %d..%d of the develop input cleared (black band under the picture)\n", get_ms_clock(), (int)c, (int)n - 1);
}

static void ht_ses_mark(void);          /* v5.60 boot resume (below) */
static int ht_cpu1_probe(uint32_t want)
{
    int c1 = -1, calls = 0, c7 = -1, n7 = 0; uint32_t v1 = 0, v7 = 0;
    int r = romremap_cpu1(HT_REC3 + 4, &c1, &v1, &calls);
    int r7 = romremap_cpu1(HT_REC7 + 12, &c7, &v7, &n7);
    ht_log("  cpu1 probe: rc %x/%x, cpu %d, calls %d, record 3 h %d, record 7 alt h %d (want %d)\n", r, r7, c1, calls,
           (int)v1, (int)v7, (int)want);
    return !r && !r7 && v1 == want && v7 == want;
}

/* v5.140 HFR shutter (notes/hfr/shutter-decomp*.c): Canon's dial stops at 1/125 and its AE caps the exposure at the stock
 * 8341 us frame (table 0x022ED70C, slot 10), but the sensor side only needs exposure rows <= VD - 2 (FUN_e06caffc clamps).
 * FUN_e06c2786 hands AE's rows to the sensor state (0xEF48) for live view frames. ldr.w r0,[r4,#0x48]! + ldrh r0,[r0,#0xe]
 * -> adds r4,#0x48 + movw r0,#rows; the call after it stays Canon's. 1:1 rows sets only, never written in mode 9. */
CONFIG_INT("r.rawrec.hfrsh", hfrtall_shutter, 0);
#define HT_SH_PC 0xE06C278Au
static const uint16_t ht_sh_old[3] = { 0xF854, 0x0F48, 0x89C0 };
static const uint8_t ht_sh_den[] = { 0, 25, 30, 50, 60 };
static int ht_sh_on, ht_sh_fail;        /* rows in the code now, 0 = Canon's; -> refused until the next power-on */
static int ht_sh_rows(int sel)
{
    if (sel < 13 || hfrtall_shutter < 1 || hfrtall_shutter >= (int)sizeof(ht_sh_den)) return 0;
    int d = ht_sh_den[hfrtall_shutter] * 18, n = (1000000 + d / 2) / d;    /* 18 us per row */
    return MIN(n, ht_vd[sel - 3] - 2);
}
int hfrtall_shutter_x10(int sel) { int n = ht_sh_rows(sel); return n ? 10000000 / (n * 18) : 0; }
static void ht_sh_sync(int rows)
{
    if (rows == ht_sh_on || ht_sh_fail || HT_SMODE() == 9) return;
    uint16_t *c = (uint16_t *)romremap_ram(HT_SH_PC);
    volatile uint16_t *v = (volatile uint16_t *)HT_SH_PC;
    uint16_t n[3] = { ht_sh_old[0], ht_sh_old[1], ht_sh_old[2] }, w[3] = { ht_sh_old[0], ht_sh_old[1], ht_sh_old[2] };
    for (int k = 0; k < 2; k++)
    {
        int q = k ? rows : ht_sh_on; uint16_t *o = k ? n : w;
        if (!q) continue;
        o[0] = 0x3448;
        o[1] = 0xF240 | ((q >> 11) & 1) << 10 | ((q >> 12) & 0xF);
        o[2] = ((q >> 8) & 7) << 12 | (q & 0xFF);
    }
    if (!c || c[0] != w[0] || c[1] != w[1] || c[2] != w[2] || v[0] != w[0] || v[1] != w[1] || v[2] != w[2])
    {
        ht_sh_fail = 1;
        ht_log("t=%d HFR shutter: code not as expected (%x %x %x), left alone\n", get_ms_clock(), v[0], v[1], v[2]);
        return;
    }
    uint32_t old = cli();               /* runs every live view frame: no half-written instruction on this core */
    c[0] = n[0]; c[1] = n[1]; c[2] = n[2];
    romremap_flush(c, 6);
    _sync_caches();
    sei(old);
    ht_code_sync();
    ht_sh_on = rows;
    ht_log("t=%d HFR shutter: %d rows (0 = Canon's dial), code %x %x %x, mode %d\n", get_ms_clock(), rows, v[0], v[1], v[2], (int)HT_SMODE());
}

/* v5.143: after an HFR REC with Canon's 786 rows Canon leaves the frame length words of the active per-gain list (w28 0x50,
 * w29 0x80; value in the high half, register in the low half) a line or two longer (camera v5.105, v5.132, v5.142: +1, +2).
 * Every taller set replaces both words and ht_restore writes the ROM values, so only this small change is accepted. */
static int ht_canon_trim(uint32_t rom, uint32_t ram, uint32_t old)
{
    if (rom < 0xE1C62B00u || rom > 0xE1C63064u) return 0;
    uint32_t reg = old & 0xFFFF;
    if ((reg != 0x1400 && reg != 0x2001) || (ram & 0xFFFF) != reg) return 0;
    int d = (int)(ram >> 16) - (int)(old >> 16);
    return d >= -4 && d <= 4;
}

static void ht_restore(const char *why);
/* standby (mode 8): check every old value, then write; 1 = applied */
static int ht_apply(int sel)
{
    int col = sel - 3;
    ht_log("t=%d v5.65 HFR tall: apply setting %d (rows %d, VD %d): mode %d slot %d +1c %d +24 %d\n", get_ms_clock(), sel,
           ht_rows[col], ht_vd[col], (int)HT_SMODE(), (int)HT_SLOT(), (int)MEM(HT_PATH + 0x1c), (int)MEM(HT_PATH + 0x24));
    uint32_t sd = MEM(HT_SDPTR);
    ht_base = sd - (HT_SDROM - HT_FROM);
    if (sd < 0x40000000u || sd >= 0x80000000u || ht_base & 3)
    { ht_log("  SensorDrive table pointer %x unexpected\n", (int)sd); snprintf(ht_state, sizeof(ht_state), "table pointer unexpected"); return 0; }
    int bad = 0;
    for (unsigned i = 0; i < HT_NW; i++)
    {
        uint32_t rom = ht_w[i].sz == 2 ? *(volatile uint16_t *)ht_w[i].rom : MEM(ht_w[i].rom);
        uint32_t ram = ht_rd(i);
        if (rom == ht_w[i].old && ram != rom && ht_new(i, col) != ht_w[i].old && ht_canon_trim(ht_w[i].rom, ram, rom))
            ht_log("  %08x: RAM %x, Canon's trim of %x: accepted\n", (int)ht_w[i].rom, (int)ram, (int)rom);
        else if (ram != ht_w[i].old || rom != ht_w[i].old)
        { bad++; ht_log("  %08x: RAM %x ROM %x, want %x\n", (int)ht_w[i].rom, (int)ht_rd(i), (int)rom, (int)ht_w[i].old); }
    }
    int need_rec = ht_rows[col] != 786;
    if (need_rec)
    {
        int rc = romremap_init();
        ht_rec = rc ? 0 : (uint32_t *)romremap_ram(HT_REC3);
        ht_rec7 = rc ? 0 : (uint32_t *)romremap_ram(HT_REC7);
        ht_drec = rc ? 0 : (uint32_t *)romremap_ram(HT_DREC + 0x4C);    /* +0x4C.. is on page 0xE0F29000 */
        if (!ht_drec || MEM(HT_DREC) != 11 || MEM(HT_DREC + 4) != 2304 || ht_drec[0] != 786 || ht_drec[1] != 786 || ht_drec[2] != 68)
        { bad++; ht_log("  defect record: %s\n", ht_drec ? "unexpected" : "not mapped"); }
        if (!ht_rec || ht_rec[0] != 2304 || ht_rec[1] != 786 || ht_rec[2] || ht_rec[3])
        { bad++; ht_log("  MEM1 record 3: %s (remap rc %d, %s)\n", ht_rec ? "unexpected" : "not mapped", rc, romremap_stage()); }
        if (!ht_rec7 || ht_rec7[0] != 2304 || ht_rec7[1] != 922 || ht_rec7[2] != 2304 || ht_rec7[3] != 786)
        { bad++; ht_log("  MEM1 record 7: %s\n", ht_rec7 ? "unexpected" : "not mapped"); }
        if (!rc) bad += ht_code_check();
    }
    if (bad) { snprintf(ht_state, sizeof(ht_state), "not applied: power off/on, pick first"); return 0; }
    if (need_rec && !ht_cpu1_probe(786)) { snprintf(ht_state, sizeof(ht_state), "cpu1 remap failed: not applied"); return 0; }
    for (unsigned i = 0; i < HT_NW; i++) if (ht_new(i, col) != ht_w[i].old) ht_wr(i, ht_new(i, col));
    if (need_rec) { ht_recs(ht_rows[col]); ht_code_apply(ht_rows[col]); }
    int chk = 0;
    for (unsigned i = 0; i < HT_NW; i++) if (ht_rd(i) != ht_new(i, col)) chk++;
    if (chk || (need_rec && !ht_cpu1_probe(ht_rows[col])))
    {
        for (unsigned i = 0; i < HT_NW; i++) ht_wr(i, ht_w[i].old);
        if (need_rec) { ht_recs(786); ht_code_restore(); }
        ht_log("  read-back failed (%d words): restored\n", chk);
        snprintf(ht_state, sizeof(ht_state), "read-back failed: restored");
        return 0;
    }
    ht_applied = sel;
    ht_ses_mark();                      /* v5.60 boot resume */
    ht_log("  applied %d values%s, mode %d\n", (int)HT_NW, need_rec ? " + MEM1 records 3 / 7 alt (cpu1 sees them)" : "",
           (int)HT_SMODE());
    if (ht_view_wanted(sel)) ht_view_apply(ht_rows[col], HT_11(col));
    ht_tab_sync(ht_tab_want(sel));     /* v5.56 */
    /* v5.132: above 1290 rows Canon's tables are too short: without ML's own the set must not run */
    if (ht_tab_want(sel) == 3 && ht_tab_on != 3) { ht_restore("no long tables"); snprintf(ht_state, sizeof(ht_state), "no long tables: not applied"); return 0; }
    return 1;
}

static void ht_restore(const char *why)
{
    if (!ht_applied) return;
    int col = ht_applied - 3;
    for (unsigned i = 0; i < HT_NW; i++) ht_wr(i, ht_w[i].old);
    if (ht_rows[col] != 786 && ht_rec && ht_rec7) ht_recs(786);
    ht_sh_sync(0);
    ht_code_restore();
    ht_view_restore();
    ht_tab_sync(0);
    if (ht_dram_on) ht_dram_set(786);
    ht_log("t=%d HFR tall: Canon's values restored (%s), mode %d\n", get_ms_clock(), why, (int)HT_SMODE());
    ht_applied = 0;
    ht_state[0] = 0;
}


/* v5.46: heartbeat from the REC press (all v5.43-v5.45 taller RECs froze with no ML log line): every 25 ms for 4 s,
 * a line whenever Canon's state changes (and every 200 ms): mode / slot / HD, Mem1Path sizes, EDMAC ch3 (MEM1 port 3)
 * size word +0x50 (ysize-1 << 16 | line bytes) and address +0xA0, pack unit reg. Card LED blinks while the task runs:
 * after a freeze, a blinking LED = ML alive (Canon stuck), LED stopped = whole body hung. */
#define HT_HB_LOG "ML/LOGS/HFRHB.TXT"
static volatile int ht_hb_run;
static void ht_hb_line(const char *b, int n)
{
    FILE *f = FIO_CreateFileOrAppend(HT_HB_LOG);
    if (f) { FIO_WriteFile(f, b, n); FIO_CloseFile(f); }
}
static void ht_hb_task(void *unused)
{
    uint32_t t0 = get_ms_clock(), last[10] = { 0 }, tl = 0;
    char b[200];
    int n = snprintf(b, sizeof(b), "t=%d REC press, set %d (rows %d, VD %d): ms mode slot HD | +10 +14 +1c +24|+28<<16 | +18 +58 | p3cbr\n",
                     (int)t0, ht_applied, hfrtall_rows(), hfrtall_vd());
    ht_hb_line(b, n);
    for (int i = 0; i < 160 && ht_hb_run; i++)
    {
        if (i & 4) info_led_off(); else info_led_on();
        uint32_t v[10] = { HT_SMODE(), HT_SLOT(), MEM(0xcfd4 + 0x78), MEM(HT_PATH + 0x10), MEM(HT_PATH + 0x14), MEM(HT_PATH + 0x1c),
                           MEM(HT_PATH + 0x24) | MEM(HT_PATH + 0x28) << 16, MEM(HT_PATH + 0x18), MEM(HT_PATH + 0x58), MEM(0x73DE8 + 24) };
        /* v5.47: RAM only (v5.46 read EDMAC ch3 / pack unit MMIO and logged nothing after the header: a hung MMIO read
         * during the switch could not be ruled out). +0x18 width field, +0x58 MEM1 address, port-3 CBR. */
        uint32_t now = get_ms_clock();
        int chg = 0;
        for (int k = 0; k < 10; k++) if (v[k] != last[k]) chg = 1;
        if (chg || now - tl >= 200)
        {
            n = snprintf(b, sizeof(b), "%d %d %d %d | %d %d %d %x | %x %x | %x\n", (int)(now - t0), (int)v[0], (int)v[1], (int)v[2],
                         (int)v[3], (int)v[4], (int)v[5], (int)v[6], (int)v[7], (int)v[8], (int)v[9]);
            ht_hb_line(b, n);
            for (int k = 0; k < 10; k++) last[k] = v[k];
            tl = now;
        }
        msleep(25);
    }
    info_led_off();
    ht_hb_run = 0;
}
static volatile int ht_rec_pending;     /* v5.60: set applied at the REC press; checked once Canon is out of mode 9 */
void hfrtall_hb_start(void)
{
    if (!ht_applied) return;
    ht_rec_pending = ht_applied;
#ifdef RT_RESEARCH  /* v5.60: heartbeat log + card LED blinker (freeze hunt) only in research kits */
    if (ht_hb_run) return;
    ht_hb_run = 1;
    task_create("ht_hb", 0x1c, 0x1000, ht_hb_task, 0);
#endif
}

/* v5.58 Auto Canon HFR. PROP_MOVIE_HFR 0x8004006B = Canon's Movie > High Frame Rate (0 Disable, 1 Enable): the v5.57
 * settings log saw it flip at each of 3 menu toggles, PROP_VIDEO_MODE (FHD 59.94 <-> HD 119.88) following within 1 ms.
 * After a taller set is applied, ML requests HFR off (standby built with other rows) and HFR on (set applied in FHD)
 * itself, once per selection, with the ML menu closed and Canon's mode steady. Any timeout: back to the manual steps. */
CONFIG_INT("r.rawrec.hfrauto", hfrtall_auto, 1);
static volatile int ht_hfr_prop = -1;
PROP_HANDLER(PROP_MOVIE_HFR) { ht_hfr_prop = buf[0]; }
int hfrtall_auto_force;                 /* v5.142: 4K raw uncropped: always automatic, whatever Auto Canon HFR says */
#define HT_AUTO (hfrtall_auto || hfrtall_auto_force)
static int ht_auto_sel = -1, ht_auto_phase, ht_auto_t;    /* phase 0 watch, 1 off sent, 2 on sent, 3 done, 4 gave up */
static void ht_auto_req(int v, const char *why)
{
    uint32_t x = v;
    ht_log("t=%d auto HFR: request %s (%s), HFR prop %d, mode %d\n", get_ms_clock(), v ? "Enable" : "Disable", why,
           ht_hfr_prop, (int)HT_SMODE());
    prop_request_change(PROP_MOVIE_HFR, &x, 4);
}
static void ht_auto_step(int stby)
{
    int now = get_ms_clock();
    uint32_t m = HT_SMODE();
    if (gui_menu_shown()) { if (ht_auto_phase == 0) ht_auto_t = now; return; }
    switch (ht_auto_phase)
    {
    case 0:
        if (stby && !hfrtall_alt_ok()) { if (now - ht_auto_t > 1000) { ht_auto_req(0, "standby has other rows"); ht_auto_phase = 1; ht_auto_t = now; } }
        else if (m == 7 && ht_hfr_prop == 0) { if (now - ht_auto_t > 2000) { ht_auto_req(1, "set applied in FHD"); ht_auto_phase = 2; ht_auto_t = now; } }
        else if (stby) ht_auto_phase = 3;
        else ht_auto_t = now;
        break;
    case 1:
        if (m == 7) { ht_log("t=%d auto HFR: FHD after %d ms\n", now, now - ht_auto_t); ht_auto_phase = 0; ht_auto_t = now; }
        else if (now - ht_auto_t > 5000) { ht_log("t=%d auto HFR: no FHD 5 s after Disable (mode %d, prop %d): manual\n", now, (int)m, ht_hfr_prop); ht_auto_phase = 4; }
        break;
    case 2:
        if (stby)
        {
            ht_log("t=%d auto HFR: HFR standby after %d ms, rows %s\n", now, now - ht_auto_t, hfrtall_alt_ok() ? "ok" : "WRONG");
            ht_auto_phase = hfrtall_alt_ok() ? 3 : 4;
#ifdef RT_RESEARCH
            task_create("ht_fc", 0x1e, 0x1000, ht_fc_task, 0);
#endif
        }
        else if (now - ht_auto_t > 6000) { ht_log("t=%d auto HFR: no HFR standby 6 s after Enable (mode %d, prop %d): manual\n", now, (int)m, ht_hfr_prop); ht_auto_phase = 4; }
        break;
    }
}

/* v5.142 (riz): the raw mode picked in ML's menu sets Canon's High Frame Rate: want 1 on, 0 off, -1 leave it. Requests stop
 * once Canon has it (or after 3 tries) until want changes, so a later change in Canon's own menu is never fought. Taller
 * sets have their own sequence (ht_auto_step). Nothing is sent while a taller set is still in Canon's tables. Standby
 * built for other rows (a taller set was just dropped): off, then on again. */
void hfrtall_canon_want(int want, int pick, int ready)
{
    static int last = -2, lastp, done, tries; static uint32_t t;
    uint32_t now = get_ms_clock(), m = HT_SMODE();
    if (want != last || pick != lastp) { last = want; lastp = pick; done = 0; tries = 0; t = now; }   /* v5.144: every pick (HFR set by hand meanwhile) */
    if (want < 0 || done || ml_shutdown_requested) return;
    if (!ready || gui_menu_shown() || ht_applied || ht_hfr_prop < 0) { t = now; return; }
    int bad = want == 1 && ht_hfr_prop == 1 && m == 8 && !hfrtall_alt_ok();
    if (ht_hfr_prop == want && !bad) { done = 1; return; }
    int v = bad ? 0 : want;
    if (m != (v ? 7u : 8u)) { t = now; return; }         /* on: from FHD movie; off: from HFR standby */
    if (now - t < 1500) return;
    if (++tries > 3) { done = 1; ht_log("t=%d raw mode: Canon HFR still %d, giving up\n", (int)now, ht_hfr_prop); return; }
    t = now;
    ht_auto_req(v, bad ? "standby has other rows" : "raw mode picked in ML's menu");
}

/* v5.144 (riz): picking a raw mode in ML's menu also sets Canon's Movie rec. size. PROP_MOVIE_PARAM_R is what Canon's menu
 * writes (see property_whitelist.h). Once per pick, up to 2 tries; nothing at power-on, so a later change in Canon's menu
 * stays. Only from idle FHD / 4K movie LiveView with Canon HFR off, no taller 4K / fast readout held or switching. */
static uint32_t cs_par[8], cs_vm[8];
static volatile int cs_have;            /* 1 PROP_MOVIE_PARAM_R seen, 2 PROP_VIDEO_MODE seen */
PROP_HANDLER(PROP_MOVIE_PARAM_R) { if (len >= sizeof(cs_par)) { memcpy(cs_par, buf, sizeof(cs_par)); cs_have |= 1; } }
PROP_HANDLER(PROP_VIDEO_MODE)    { if (len >= sizeof(cs_vm))  { memcpy(cs_vm, buf, sizeof(cs_vm));   cs_have |= 2; } }
/* CSZ_PLAN_BEGIN (PC test: tests/rectest_host/canon_size_test.py) */
/* 0 = Canon already fits, 1 = send out[], -1 = not a block we know (time-lapse, digital zoom, 720p HFR, ...) */
static int cs_plan(const uint32_t *cur, int want, uint32_t *out)
{
    uint32_t size = cur[1], fps = cur[2], comp = cur[5];
    if (cur[0] || cur[4] || cur[6] != 1 || cur[7] > 1 || (comp != 1 && comp != 3)) return -1;
    if (size != 0 && size != 1 && size != 5) return -1;
    if (fps == 10000 || fps == 11988) return -1;
    int pal = fps == 2500 || fps == 5000;
    uint32_t rate = pal ? 2500 : 2398;
    if (want == CSZ_4K24 && size == 5 && fps == rate) return 0;
    if (want == CSZ_FHD_RAW && size == 0 && (fps == 2398 || fps == 2400 || fps == 2500 || fps == 2997)) return 0;
    if (want == CSZ_FHD && size == 0) return 0;
    for (int i = 0; i < 8; i++) out[i] = cur[i];
    out[1] = want == CSZ_4K24 ? 5 : 0;
    out[2] = rate;
    out[3] = comp == 1 ? 1 : 12;        /* GOP as FUN_e06bcc50: ALL-I 1, IPB 12 at 23.98 / 25 */
    out[7] = 0;                         /* IPB Light exists at FHD 25 / 29.97 only */
    return 1;
}
/* CSZ_PLAN_END */
static volatile int cs_pend;
int hfrtall_size_busy(void) { return cs_pend; }
void hfrtall_canon_size(int want, int pick, int ready)
{
    extern int tall4k_busy(void), fro_busy(void);
    static int last, tries; static uint32_t t, t_req, t_free;
    static uint32_t req[8];             /* static: Canon gets a pointer */
    uint32_t now = get_ms_clock(), m = HT_SMODE();
    if (pick != last) { last = pick; tries = 0; t_req = 0; t = t_free = now; cs_pend = want != CSZ_NONE; }
    if (!cs_pend || ml_shutdown_requested) return;
    if (want == CSZ_NONE) { cs_pend = 0; return; }
    if (want == CSZ_FHD && ht_hfr_prop == 1) { cs_pend = 0; return; }   /* HFR is on: Canon is in FHD already */
    if (!ready || gui_menu_shown() || CURRENT_GUI_MODE) { t = t_free = now; return; }
    if (lv_dispsize != 1 || ht_applied || ht_hfr_prop != 0 || (m != 7 && m != 12) || tall4k_busy() || fro_busy())
    {   /* something else has to end first; REC waits for cs_pend, so not for ever */
        t = now;
        if (now - t_free > 30000)
        {
            ht_log("t=%d Canon size: not possible for 30 s (HFR %d, mode %d, rows %d, zoom %d), dropped\n", (int)now, ht_hfr_prop, (int)m, ht_applied, lv_dispsize);
            cs_pend = 0;
        }
        return;
    }
    if (now - t < 1500) return;
    if (cs_have != 3 || memcmp(cs_par, cs_vm, sizeof(cs_par)))
    {   /* not the block of the live movie mode (photo dial position, unknown state) */
        ht_log("t=%d Canon size: 0x58 and the video mode differ (have %d, %d/%d vs %d/%d): left alone\n", (int)now, cs_have,
               (int)cs_par[1], (int)cs_par[2], (int)cs_vm[1], (int)cs_vm[2]);
        cs_pend = 0; return;
    }
    int r = cs_plan(cs_par, want, req);
    if (r == 1 && t_req && now - t_req < 4000) return;
    if (r <= 0 || tries >= 2)
    {
        if (r < 0) ht_log("t=%d Canon size: unknown block %d %d %d %d %d %d %d %d: left alone\n", (int)now, (int)cs_par[0], (int)cs_par[1],
                          (int)cs_par[2], (int)cs_par[3], (int)cs_par[4], (int)cs_par[5], (int)cs_par[6], (int)cs_par[7]);
        else if (t_req) ht_log("t=%d Canon size: %s, now %d/%d, mode %d slot %d, %d ms after the request\n", (int)now, r ? "NOT set, giving up" : "set",
                               (int)cs_par[1], (int)cs_par[2], (int)m, (int)HT_SLOT(), (int)(now - t_req));
        cs_pend = 0; return;
    }
    tries++; t = t_req = now;
    ht_log("t=%d Canon size: request %d/%d gop %d (was %d/%d gop %d, comp %d), mode %d slot %d\n", (int)now, (int)req[1], (int)req[2],
           (int)req[3], (int)cs_par[1], (int)cs_par[2], (int)cs_par[3], (int)cs_par[5], (int)m, (int)HT_SLOT());
    prop_request_change(PROP_MOVIE_PARAM_R, req, sizeof(req));
}

int hfrtall_auto_busy(void) { return HT_AUTO && ht_auto_sel > 0 && ht_auto_phase < 3; }   /* v5.60: REC message */

/* v5.60 boot resume: the camera-proven taller sets (3 1080p, 4 full) come back by themselves at the next power-on once
 * the set has finished an HFR REC, instead of 'select it again (boot safety)'. Not after a power-on that applied a set
 * and then ended without ML's shutdown config save (freeze, battery pull): ML/SETTINGS/HFRBOOT.SES holds the number of
 * the last power-on that applied a set (written at the apply, before any REC), magic.cfg the number of the last
 * power-on that shut down cleanly. File number > saved number = that power-on never shut down cleanly. */
CONFIG_INT("r.rawrec.hfrok", hfrtall_okset, 0);   /* set that finished a REC (3 / 4), 0 = none: reselect at boot */
CONFIG_INT("r.rawrec.hfrses", hfrtall_ses, 0);    /* power-on number, saved at clean shutdown */
#define HT_SES_FILE "ML/SETTINGS/HFRBOOT.SES"
static int ht_ses_marked;
static int ht_ses_read(void)
{
    char b[16] = { 0 };
    FILE *f = FIO_OpenFile(HT_SES_FILE, O_RDONLY | O_SYNC);
    if (!f) return -1;
    int n = FIO_ReadFile(f, b, sizeof(b) - 1);
    FIO_CloseFile(f);
    return n > 0 ? atoi(b) : -1;
}
static void ht_ses_mark(void)           /* first apply of a taller set in this power-on (status task, never during REC) */
{
    if (ht_ses_marked) return;
    ht_ses_marked = 1;
    char b[16]; int n = snprintf(b, sizeof(b), "%d\n", hfrtall_ses);
    FILE *f = FIO_CreateFile(HT_SES_FILE);
    if (f) { FIO_WriteFile(f, b, n); FIO_CloseFile(f); }
}
/* menu sets that may come back at power-on after a finished REC: v5.142 16 = 4K raw uncropped, v5.150 its 25p / 23.976p (17, 18), 3:2 (19, 20) */
static int ht_ok_set(int sel) { return sel == 3 || sel == 4 || (sel >= 16 && sel <= 20); }
static int ht_boot_resume(int sel)      /* first tick of the power-on: 1 = apply the saved set without reselecting */
{
    int saved = hfrtall_ses, last = ht_ses_read();
    int clean = last <= saved;          /* also: no file (-1) */
    hfrtall_ses = MAX(saved, last) + 1;
    int ok = clean && ht_ok_set(sel) && sel == hfrtall_okset;
    if (!clean) hfrtall_okset = 0;      /* proven again only by a REC that finishes */
    if (sel >= 3 || !clean)
        ht_log("t=%d boot: power-on %d, last apply in %d, last clean shutdown %d: %s, set %d (proven %d): %s\n", get_ms_clock(),
               hfrtall_ses, last, saved, clean ? "clean" : "NOT clean", sel, hfrtall_okset, ok ? "applied again" : "waits for a reselect");
    return ok;
}

/* v5.44: Canon builds HFR standby (SAP 7) with the alt size of record 7 and keeps it for the REC switch; standby
 * built with another alt than the record 3 height froze v5.43 at REC (1106 rows, alt 786). So the set goes in
 * BEFORE HFR standby is built (FHD movie, mode 7, or standby to be re-entered), and REC is refused while the running
 * standby's alt (Mem1Path +0x24) differs from the rows Canon would switch to. */
/* v5.65 HFR REC screen band cover (riz): with the centred picture Opti paints a light-blue band above it (hard-wired
 * fill, hfr-desk.md 6l/6m: no register holds it). The band is only on the screen and in Canon's MP4; the MLV never has
 * it. During HFR REC with the centred entry active, ML draws an opaque black bar over the band rows of the LV image
 * (rows 0 .. 270 - origin y of the 720-row output, + 1 LV row), redrawn every ~2 s and after the ML menu closes. */
int hfrtall_band_rows(void)
{
    if (!ht_view_on || !ht_view_cen || HT_SMODE() != 9 || MEM(0x18D90) != 0xE11D4C84u) return 0;
    uint32_t oy = ht_v_oy(ht_view_on, ht_view_cen);
    return oy < 270 ? (int)(270 - oy) : 0;
}
static int ht_bd_on, ht_bd_x, ht_bd_y, ht_bd_w, ht_bd_h, ht_bd_logged;
int hfrtall_band_bottom(void) { return ht_bd_on ? ht_bd_y + ht_bd_h : 0; }
void hfrtall_overlay_tick(int menu, int tick)
{
    int rows = hfrtall_band_rows();
    if (!rows)
    {
        if (ht_bd_on) bmp_fill(COLOR_EMPTY, ht_bd_x, ht_bd_y, ht_bd_w, ht_bd_h);
        ht_bd_on = 0; ht_bd_logged = 0;
        return;
    }
    if (menu) { ht_bd_on = 0; return; }             /* the menu draws over it; redraw as soon as it closes */
    if (ht_bd_on && tick % 8) return;
    struct vram_info *v = get_yuv422_vram();        /* also refreshes the overlay geometry */
    if (!v || !vram_lv.width || !vram_lv.height) return;
    int lr = (rows * vram_lv.height + 719) / 720 + 1;
    int x0 = LV2BM_X(0), x1 = LV2BM_X(vram_lv.width), y0 = LV2BM_Y(0), y1 = LV2BM_Y(lr);
    if (x1 <= x0 || y1 <= y0) return;
    ht_bd_x = x0; ht_bd_y = y0; ht_bd_w = x1 - x0; ht_bd_h = y1 - y0;
    bmp_fill(COLOR_BLACK, ht_bd_x, ht_bd_y, ht_bd_w, ht_bd_h);
    ht_bd_on = 1;
    if (!ht_bd_logged)
    {
        ht_bd_logged = 1;
        ht_log("t=%d band cover: %d of 720 rows -> LV %dx%d rows 0..%d -> BMP x %d y %d w %d h %d\n", get_ms_clock(), rows,
               vram_lv.width, vram_lv.height, lr - 1, ht_bd_x, ht_bd_y, ht_bd_w, ht_bd_h);
    }
}

/* v5.65 Canon MP4 cleanup (riz): Canon records its own 1280x720 MP4 during HFR REC. With Movie > RAW video (R) >
 * Canon MP4 (HFR) = Delete, the MP4(s) Canon wrote during an ML HFR clip are deleted once Canon has closed them,
 * ONLY if ML's MLV ended without a write/encoder error and has frames (the MP4 is then not the only copy).
 * Which files: a baseline (highest MP4 number in the DCIM folder) is taken every ~5 s in HFR standby; after the clip,
 * MP4s numbered above it in the same folder (1 or 2, sizes stable over 1 s) are removed. Folder change, more than 2
 * new files, or no baseline -> nothing is deleted (logged). */
CONFIG_INT("r.rawrec.hfrmp4", hfrtall_mp4, 0);
static char ht_mp_dir[48];
static int ht_mp_base = -1, ht_mp_pending, ht_mp_stage, ht_mp_n;
static uint32_t ht_mp_t, ht_mp_t0;
static char ht_mp_name[2][16];
static uint32_t ht_mp_size[2];
static int ht_mp_num(const char *n)
{
    if (strlen(n) != 12 || strcmp(n + 8, ".MP4")) return -1;
    int v = 0;
    for (int i = 4; i < 8; i++) { if (n[i] < '0' || n[i] > '9') return -1; v = v * 10 + n[i] - '0'; }
    return v;
}
/* returns the highest MP4 number in the folder (-1 none / error); files above 'above' go to names/sizes (count in *n) */
static int ht_mp_scan(int above, char names[][16], uint32_t *sizes, int *n)
{
    struct fio_file file;
    int top = -1; *n = 0;
    struct fio_dirent *d = FIO_FindFirstEx(get_dcim_dir(), &file);
    if (IS_ERROR(d)) return -2;
    do {
        if (file.mode & ATTR_DIRECTORY) continue;
        int v = ht_mp_num(file.name);
        if (v < 0) continue;
        if (v > top) top = v;
        if (above >= 0 && v > above)
        {
            if (*n < 2) { snprintf(names[*n], 16, "%s", file.name); sizes[*n] = file.size; }
            (*n)++;
        }
    } while (FIO_FindNextEx(d, &file) == 0);
    FIO_FindClose(d);
    return top;
}
void hfrtall_clip_done(int ok)
{
    if (!hfrtall_mp4) return;
    if (!ok || ht_mp_base < 0)
    {
        ht_log("t=%d Canon MP4 kept: %s\n", get_ms_clock(), !ok ? "the MLV clip had an error or no frames" : "no folder baseline yet");
        return;
    }
    ht_mp_pending = 1; ht_mp_stage = 0; ht_mp_t = ht_mp_t0 = get_ms_clock();
}
static void ht_mp_tick(int idle)
{
    static int t;
    if (!hfrtall_mp4) { ht_mp_pending = 0; ht_mp_base = -1; return; }
    uint32_t now = get_ms_clock(), m = HT_SMODE();
    if (!ht_mp_pending)
    {
        if (idle && m == 8 && (ht_mp_base < 0 || ++t % 20 == 0))
        {
            int n, b = ht_mp_scan(-1, 0, 0, &n);
            if (b >= -1) { ht_mp_base = b < 0 ? 0 : b; snprintf(ht_mp_dir, sizeof(ht_mp_dir), "%s", get_dcim_dir()); }
        }
        return;
    }
    if (!idle || m == 9) { ht_mp_t = now; return; }     /* Canon still recording / closing */
    if (now - ht_mp_t < 3000) return;
    if (strcmp(get_dcim_dir(), ht_mp_dir))
    {
        ht_log("t=%d Canon MP4 kept: DCIM folder changed (%s -> %s)\n", now, ht_mp_dir, get_dcim_dir());
        ht_mp_pending = 0; ht_mp_base = -1; return;
    }
    char nm[2][16]; uint32_t sz[2]; int n;
    ht_mp_scan(ht_mp_base, nm, sz, &n);
    if (n == 0 || n > 2)
    {
        if (n > 2 || now - ht_mp_t0 > 30000)
        {
            ht_log("t=%d Canon MP4 kept: %d new MP4 file(s) above %04d\n", now, n, ht_mp_base);
            ht_mp_pending = 0; ht_mp_base = -1;
        }
        return;
    }
    int same = ht_mp_stage && n == ht_mp_n;
    for (int i = 0; same && i < n; i++) same = !strcmp(nm[i], ht_mp_name[i]) && sz[i] == ht_mp_size[i];
    if (!same)
    {   /* first look, or Canon still growing it: look again in ~1 s */
        ht_mp_n = n; ht_mp_stage = 1;
        for (int i = 0; i < n; i++) { snprintf(ht_mp_name[i], 16, "%s", nm[i]); ht_mp_size[i] = sz[i]; }
        ht_mp_t = now - 2000;
        return;
    }
    for (int i = 0; i < n; i++)
    {
        char path[80]; snprintf(path, sizeof(path), "%s/%s", ht_mp_dir, nm[i]);
        int r = FIO_RemoveFile(path);
        ht_log("t=%d Canon MP4 %s (%d MB): %s\n", now, nm[i], (int)(sz[i] >> 20), r ? "delete FAILED" : "deleted");
        if (!r) NotifyBox(2500, "Canon MP4 deleted: %s", nm[i]);
    }
    ht_mp_pending = 0; ht_mp_base = -1;                /* fresh baseline in standby */
}

int hfrtall_alt_ok(void)
{
    if (HT_SMODE() != 8 || MEM(HT_PATH + 0x28) != 1) return 1;     /* not HFR standby: nothing to compare */
    return MEM(HT_PATH + 0x24) == (uint32_t)hfrtall_rows();
}

/* status task, every 250 ms. sel = HFR rows setting, ok = raw video + HFR with Canon REC on, idle = no clip running,
 * lvok = movie LV in FHD (mode 7) or HFR standby (mode 8) */
void hfrtall_tick(int sel, int ok, int idle, int lvok)
{
    /* v5.49 boot safety: nothing is applied until the setting has been changed in this power-on (a saved taller set
     * that froze the body would otherwise re-apply at every boot) */
    static int last_sel = -1, session_ok;
    if (ml_shutdown_requested) return;  /* v5.139: no card writes or mode changes of ours while Canon powers off */
    ht_mp_tick(idle);                   /* v5.65 Canon MP4 cleanup */
#ifndef RT_RESEARCH
    hfrtall_tab = 2;                    /* v5.60 product build: FHD V offset + grid (camera-proven fix), menu entry gone */
    hfrtall_cen = 1;                    /* v5.65: centred REC screen (camera-proven), band covered on screen */
#endif
    if (last_sel < 0) { last_sel = sel; session_ok = ht_boot_resume(sel); }
    else if (sel != last_sel) { session_ok = 1; last_sel = sel; }
    if (ht_rec_pending && idle && HT_SMODE() != 9)
    {   /* v5.60: Canon is back out of HFR REC and ML's clip ended: the body survived a REC with this set */
        if (ht_ok_set(ht_rec_pending)) hfrtall_okset = ht_rec_pending;
        ht_log("t=%d REC with set %d finished (mode %d), back at the next power-on: %s\n", get_ms_clock(), ht_rec_pending,
               (int)HT_SMODE(), hfrtall_okset == ht_rec_pending ? "yes" : "no (test set)");
        ht_rec_pending = 0;
    }
    int want = ok && session_ok && HT_SEL(sel) ? sel : 0;
    if (hfrtall_view > 1) hfrtall_view = 1;                           /* v5.58: v5.57's 'centred' (2) is gone */
    if (want != ht_auto_sel) { ht_auto_sel = want; ht_auto_phase = 0; ht_auto_t = get_ms_clock(); }
    if (!session_ok && ok && HT_SEL(sel)) { snprintf(ht_state, sizeof(ht_state), "turn it off and on (boot safety)"); return; }
    uint32_t m = HT_SMODE();
    if (ht_applied && ht_applied != want && idle && m != 9) ht_restore(want ? "setting changed" : "setting off / raw off");
    /* PAL (slot 1 standby -> slot 11 REC) would send the 3x3 k2 words and the taller record with slot 11's 786-row
     * timing: put Canon's values back as soon as standby is on PAL */
    if (ht_applied && idle && m == 8 && HT_SLOT() == 1) { ht_restore("PAL selected"); ht_failed_sel = 0; }
    int stby = m == 8 && MEM(HT_PATH + 0x28) == 1;
    if (!want)
    {
        ht_failed_sel = 0; ht_stable_ticks = 0; ht_fail_n = 0;
        snprintf(ht_state, sizeof(ht_state), "%s", stby && !hfrtall_alt_ok() ? "turn HFR off and on in Canon's menu" : "");
        return;
    }
    if (ht_applied == want)
    {
        /* v5.50: screen view words follow the menu while Canon is out of mode 9 (key 9 is read only at the REC switch) */
        if (idle && m != 9)
        {
            if (ht_rows[want - 3] != 786 && MEM(HT_DCOPY + 0x4C) == 786 && ht_dram_is_hfr())
            {
                ht_dram_set(ht_rows[want - 3]);
                ht_log("t=%d defect geometry copy: 786 -> %d (mode %d)\n", get_ms_clock(), (int)MEM(HT_DCOPY + 0x4C), (int)m);
            }
            if (ht_view_wanted(want) && (!ht_view_on || ht_view_cen != hfrtall_cen)) ht_view_apply(ht_rows[want - 3], HT_11(want - 3));
            else if (!ht_view_wanted(want) && ht_view_on) ht_view_restore();
            ht_tab_sync(ht_tab_want(want));    /* v5.56: follows the menu, survives an LV restart */
            ht_sh_sync(ht_sh_rows(want));      /* v5.140 */
        }
        int au = HT_AUTO && ht_auto_phase < 3;
        if (HT_AUTO && idle) ht_auto_step(stby);
        if (m == 7) snprintf(ht_state, sizeof(ht_state), au ? "set: ML turns HFR on (close menu)" : "set: now turn HFR on (Canon menu)");
        else if (stby) snprintf(ht_state, sizeof(ht_state), hfrtall_alt_ok() ? "ready: 2304x%d" :
                                au ? "ML turns HFR off/on (close menu)" : "turn HFR off and on (Canon menu)", hfrtall_rows());
        return;
    }
    if (ht_failed_sel == want) return;
    if (!lvok || !idle || (m != 7 && m != 8)) { ht_stable_ticks = 0; snprintf(ht_state, sizeof(ht_state), "waiting for FHD movie / HFR standby"); return; }
    if (m == 8 && HT_SLOT() != 0) { snprintf(ht_state, sizeof(ht_state), "NTSC 119.88 only (PAL: no)"); return; }
    if (++ht_stable_ticks < 4) return;  /* ~1 s steady */
    if (get_ms_clock() - ht_fail_t < 2000) return;
    if (ht_apply(want)) ht_fail_n = 0;
    else { ht_fail_t = get_ms_clock(); if (++ht_fail_n >= 3) { ht_failed_sel = want; ht_fail_n = 0; } }
}

/* R: Debug > Taller 4K (test) (EOS R 1.8.0, v4.61; v4.62 RAM-list check tolerates calibrated values; v4.63 SAP block write (froze, removed); v4.64 cpu1 remap via RPC; v4.65 geometry/ROD + exit trace; v4.66 no-tap variant; v4.68 FROM-blob engine init heights; v4.69/v4.70 revert while magnify is active). Personal diagnostic, not for upstream.
 *
 * First sensor-window write: 4K mode +40 rows (MEM1 4256x2214 -> 4256x2254), notes lv-survey stages 2-5.
 *   1. Checks: movie 4K live view (MEM1 4256x2214 after lv_save_raw), Mem1Path pack cfg at Canon's default, the
 *      SensorDrive table pointer *(0xcfd4 + 0x6c) maps the FROM blob (ROM 0xE1C60000) into RAM (base = ptr - 0x15CE0,
 *      first 64 table bytes equal ROM), the 4K full init list (ROM 0xE1C62028, 113 words) and per-frame LV template
 *      (ROM 0xE1C6288C, 38 words) are word-for-word equal in RAM, regs 0x69 / 0x97 hold 0x6aa / 0x453, and the
 *      MEM1 size record (ROM 0xE0F2E608) is {4256, 2214}. Any mismatch: nothing is written.
 *   2. lv_save_raw(1) + 10-bit packing like the recorder (Mem1Path +0x18 = 3040, f2 = f3 = 0).
 *   3. Patch: record h 2214 -> 2254 (shared ROM remap page 0xE0F2E000), RAM lists 0x69 += 20 (bottom edge, 2-row
 *      units), 0x97 += 20 (output rows / 2). The user then enters and leaves magnify, which rebuilds the 4K path.
 *   4. A 5 ms poll re-narrows +0x18 to 3040 whenever Canon rewrites it with 4256 (rebuild; tap test v4.60 showed port
 *      3 follows 100-200 ms later) and restores 14-bit when the width is anything else (magnify, no 10-bit width).
 *      Even a missed frame at 14-bit overruns MEM1 by only 40 x 7448 B, inside the small-YUV block behind it.
 *   5. Once back in 4K: logs Mem1Path size, live LV list 0x68/0x69 (written directly if the rebuild didn't take the
 *      template), frame interval, stalls; saves rows 2140..2253 and 1100..1103 to ML/LOGS/TALL4K.BIN.
 *   6. Reverts the record and lists, asks for one more magnify in/out (normal 4K path), restores the pack cfg and
 *      lv_save_raw(0). Breadcrumbs: every step is appended to ML/LOGS/TALL4K.TXT and the file closed at once.
 * Opening the ML menu cancels (reverts as in 6). */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "gui.h"
#include "mem.h"
#include "propvalues.h"
#include "property.h"
#include "config.h"
#include "romremap_r.h"
#include "vram.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define T4_LOG      "ML/LOGS/TALL4K.TXT"
#define T4_BIN      "ML/LOGS/T4_%d%s.BIN" /* v4.71: one file per height; v4.74: C = centred */
#define T4_PATH     0x133CC
#define T4_STATE    0xef24              /* ImageSequence: +0xc m_SensorMode (12 = 4K, 13 = magnify) */
#define T4_SDRV     0xcfd4
#define T4_UNIT     0xD0422224u
#define T4_MEM1     0x68EEA940u
#define T4_LVP      0x176a8
#define T4_FROM     0xE1C60000u
#define T4_SDTBL    0xE1C75CE0u
#define T4_FULL     0xE1C62028u
#define T4_NFULL    113
#define T4_LVT      0xE1C6288Cu
#define T4_NLVT     38
#define T4_REC      0xE0F2E608u         /* MEM1 record 1 (4K): {w, h, 0, 0} */
#define T4_GEOM     0xE1C75B40u         /* v4.65: FROM-blob readout record for 4K (u16 4256, 2214, 0, 0, 144, 46 ..) */
#define T4_ROD_OFF  (0x410 + 11 * 0x1a)  /* SensorDrive table: ROD u16 for mode 11 (4K), + slot * 2 */
/* v4.82: Canon's LV/YUV crop table (RAM copy of ROM data, privileged RW, shareable): FUN_022a9bf8(mode, variant)
 * returns &table[mode][variant]; sensor mode 11 (4K) -> 4 entries at 0x022fee34, 32 bytes each:
 * {in_w 4256, in_h 2214, out_w 3840, out_h 2144, x 276, y 58, grid 160, 134}. y = 46 OB rows + (2168 - 2144) / 2:
 * centred on the image, so the centred taller frame needs y + rows/2 (and in_h = the real height) for the screen
 * and Canon's video path to show the same centre as the raw. Magnify (mode 16) has its own entries. */
#define T4_YUV      0x022fee34u
/* v4.83: ROM "valid area" records (11 words {in_w, in_h, 1, x, y, w, h, 0, 0, w, h}), two for 4K: 272/47 3848x2166.
 * The 3848 width matches the LV DAF (dual-pixel AF) buffer's line (notes, v5 dump), and camera v4.82 focused on the
 * background with the AF point just inside a near object's top edge at +480 centred: the AF data still came from
 * 240 rows higher. Shifted like the YUV crop (y + rows/2, in_h = real height) through the ROM remap. */
static const uint32_t t4_va[2] = { 0xE12250B8, 0xE12251C0 };
static uint32_t *t4s_var[2];
/* v5.06 (desk D1, wider-desk.md): the LV path's line width is valid-area word 0 (in_w): MvRawProPath_SetPath writes the
 * record into the LTKIDS crop block (0xD041E088.. = (in_h-1) << 16 | (in_w/2 - 1)). Wide left it at 4256 for a 4480 line:
 * each LV row started 224 px late -> sheared, Bayer-flipped horizontal bands. 0 off, 1 in_w only, 2 in_w + window x
 * moved by the extra left columns (frames like normal 4K). */
static int t4_wlv = 2;                  /* v5.17: fixed (menu entry gone, config key t4.wlv no longer read): the Wide window
                                         * keeps Canon's start, so x = 272 + 4 * 0 = normal 4K framing, and 1 / 2 / 3 were identical */
/* v4.89: per-mode table 0xE1224CC8 (20-byte entries {flag, 0, valid area*, out*, out*}) pairs each valid-area record
 * with a 17-word output record; 4K: 0xE1225288 / 0xE1225354 {4, 3, 3840, 2160, 1, 1, 1, 1, 0x10001, 3840, 0, 0,
 * 3840, 2160, 1, 1, 0} (hypothesis: the LV YUV / display picture the valid area is resized to).
 * Debug > Taller 4K tests > Taller 4K preview (not saved): Centre = v4.84 (16:9 centre of the frame on screen);
 * Squeeze = valid area covers the whole picture (h 2166 + rows, y 47): whole frame on screen, squeezed vertically;
 * Fit = Squeeze + output width [2] and [12] narrowed to keep the aspect (3840 * 2166 / (2166 + rows), /16). */
static const uint32_t t4_vo[2] = { 0xE1225288, 0xE1225354 };
static uint32_t *t4s_vout[2];
int t4_preview;                         /* v4.89 preview test, R_TESTS only (Debug > Taller 4K tests): 0 Centre, 1 Squeeze,
                                         * 2 Fit. Camera: Squeeze only moved the 2166-row LV window up (valid-area h is
                                         * ignored, v4.91 photos), Fit froze (v4.90). v4.92: always Centre otherwise. */
static int t4_preview_run;              /* preview the held frame was applied with */
/* v5.10 (desk D2 / D3, wider-desk.md): the screen picture is NOT made from the output record above. MvDevelop develops
 * a fixed 3848x2166 from the raw in MEMNAVI 0x10012 (own record 0xE1239C58), and the only resizer on the way to the
 * screen is Opti in MvPostDevelop: per-mode entries 0xE11D411C + e * 0x124, +0x90 -> {k_h, k_v} record, input span =
 * out * (1024 - k) / 1024, read on every frame-parameter update (FUN_e06d0224). So Squeeze wrote 2166 + rows into the
 * 14,585,844-byte raw buffer (12-bit: ~687 KB past its end per frame at +480) and the developer showed the top 2166
 * rows: v5.10 forces Centre in every build.
 * Screen zoom proof (Debug > Taller 4K tests, not saved): the 4K record 0xE11D3DFC {0, 0} -> {103, 103}, word for word
 * Canon's digital-IS level 1 entry (entry 1 differs from entry 0 only in that pointer). No size or buffer changes.
 * Predicted: screen 1.112x closer about the centre (3454x1943 of the 3840x2160 view), recording unchanged. Proves or
 * disproves that Opti runs on the 4K standby path and obeys a remapped record, before any whole-frame attempt. */
#define T4_PK       0xE11D3DFCu         /* MvPostDevelop k record of entry 0 (4K), followed by {103, 103}, {308, 308} */
#define T4_PKPTR    0xE11D41ACu         /* entry 0 +0x90 -> T4_PK */
#define T4_PDSTATE  0x18D18u            /* MvPostDevelop state: +6 u16 EZoom step, +0x78 entry*, +0x80 / +0x84 per-frame zoom */
#define T4_MDSTATE  0x246E4u            /* MvDevelop state: +0x24 entry* (4K 0xE123957C) */
/* v5.14: Movie > RAW video (R) > Screen view = Whole frame (CONFIG_INT). History: v5.10 zoom proof (k 0 -> 103; camera
 * v5.12: screen 1.118x, predicted 1.112x), desk D4 (wider-desk.md), v5.13 staged test S1a / S1b / S2 / S3 on camera
 * (diag/v5.13-wholeframe-2026-11-22, 16:9 height, no freeze, state as planned in every stage):
 *   S1a k 308: screen 2664x1502 of the picture (predicted 2685x1510).
 *   S1b + input rectangle on, origin 384 / 216: same size, moved ~270 px right / ~125 rows down = the origin scaled by
 *       (1024 - k) / 1024 (268 / 151), i.e. Opti zooms about the input centre after adding the origin. For origin =
 *       (in - out) / 2 (Canon's rule, used here) the window is centred either way.
 *   S2 all size words at k 0: picture clean, same view as without the test.
 *   S3 + k -68: picture clean, 1.068x more scene per axis than S2 (predicted 1.067x).
 * The set (Canon's value -> new): cut 3848x2166 -> 4104x2310 (raw 14,220,360 B of the 14,585,844 B buffer at 12 bit;
 * never larger), Viton window 4 / 3 -> 132 / 75, develop 2 x 1920 by 2 x 1080 -> 2 x 2048 by 2 x 1152, sub-output
 * 2 / 3 -> 5 / 8, PostDev input 3840x2160 -> 4096x2304 with rectangle on, origin 128 / 72, chaser 4096, k 0 -> -68
 * (PostDev and the MvDevelop prefilter). The screen then shows 4096x2304 of the sensor scaled 15 / 16 instead of
 * 3840x2160 at 1:1, centred on the recorded picture: 16:9 4112x2312 all but 8 / 4 px per side, Wide 16:9 4320x2430
 * 94.8 pct, Tall 4112x2648 the full width and 87 pct of the height. Wide 4320x2168 keeps the centre view (its 2214 rows
 * cannot hold the 2310-row cut). 23.98p only, Canon 10-bit output off (RAM 0xD530 == 0: 14-bit raw / 20 bit YUV would
 * overrun both buffers), plain 4K entries only (PostDev entry 0, MvDev entry 1: no digital IS); otherwise the centre
 * view stays and the menu says why. Written while magnify is active (it runs PostDev entry 15 / MvDev entry 3 with
 * their own records), restored the same way. Known gap: Canon places its AF box 1:1 from the cut origin, so on the
 * scaled picture the box sits up to 6.7 pct of the screen right of / below the spot AF measures (desk D4.5, estimate).
 * Table: ROM address, Canon's value, new value. Order PostDev entry 0, develop record 0xE1239C58, MvDev entry 1;
 * written in this order, restored in reverse (after the cut size, which goes back first). */
CONFIG_INT("t4.view", t4_view, 0);      /* 0 Centre 1:1 (Canon's 3840x2160 window), 1 Whole frame */
static int t4_view_run;                 /* the view the running switch was started for */
static int t4_wf;                       /* whole-frame set planned / applied for the running switch */
static char t4_wf_why[24];              /* why Whole frame was not used (menu line), "" = used or not asked for */
static int t4_wf_x, t4_wf_y;            /* cut origin (valid-area x, y) for this height */
static uint32_t *t4s_pk;
static void t4_log(const char *fmt, ...);
#define T4_PDE0     0xE11D411Cu         /* MvPostDevelop entry 0 (4K) */
#define T4_MDE1     0xE123957Cu         /* MvDevelop entry 1 (4K), record 0xE1239C58 */
#define T4_DSSIZE   0x26740u            /* DevelopStandard state: develop size w, h */
#define T4_10BIT    0xD530u             /* != 0: Canon's 10-bit output variant (14-bit raw, 20 bit / px YUV) */
#define T4_WF_K     0xFFFFFFBCu         /* -68: span 3840 x 1092 / 1024 = 4095.0 of 4096 */
#define T4_WF_CW    4104                /* cut = develop + 8, + 6 */
#define T4_WF_CH    2310
static const struct { uint32_t a, old, wf; } t4_wftab[] = {
    { 0xE11D4170, 0,          1          },   /* PostDev +0x54 input rectangle from +0x5C / +0x60 */
    { 0xE11D417C, 0,          0x08FF0FFF },   /* +0x60 rectangle x1 | y1 << 16 = input size - 1 */
    { 0xE11D41A0, 0x00000402, 0x00800402 },   /* +0x84 RectSkip 2 / 4 (kept) | origin x << 16 */
    { 0xE11D41A4, 0,          72         },   /* +0x88 origin y */
    { 0xE11D41CC, 3839,       4095       },   /* +0xB0 input w - 1 */
    { 0xE11D41D0, 2159,       2303       },   /* +0xB4 input h - 1 */
    { 0xE11D4234, 3840,       4096       },   /* +0x118 chaser samples, left division */
    { 0xE11D423C, 3840,       4096       },   /* +0x120 chaser samples, right division */
    { 0xE1239CB0, 1920,       2048       },   /* develop X divisions Xs, Xb */
    { 0xE1239CB8, 1920,       2048       },
    { 0xE1239CC0, 1080,       1152       },   /* develop Y divisions Ys, Yb */
    { 0xE1239CC8, 1080,       1152       },
    { 0xE1239CEC, 3840,       4096       },   /* develop size w, h */
    { 0xE1239CF0, 2160,       2304       },
    { 0xE1239588, 0,          T4_WF_K    },   /* MvDevelop k_h, k_v: prefilter set only */
    { 0xE123958C, 0,          T4_WF_K    },
    { 0xE12395B0, 2,          5          },   /* sub-output M / N: 4096 x 5 / 8 / 4 = 640 */
    { 0xE12395B4, 3,          8          },
    { 0xE12395B8, 2,          5          },
    { 0xE12395BC, 3,          8          },
};
#define T4_NWF ((int)(sizeof(t4_wftab) / sizeof(t4_wftab[0])))
static uint32_t *t4s_wf[sizeof(t4_wftab) / sizeof(t4_wftab[0])];
static int t4_wf_pdsize_ok;             /* plan: PostDev state +0xB0 / +0xB4 held 3839 / 2159 (address check for the verdict) */
/* v5.72 research (desk stage OG-view, ghidra/notes/ogview-desk.md): Open gate screen view tests. The Tall frame holds
 * the 3840x2560 recording at MEM1 256 / 90. Canon's raw buffer 0x10012 (14,585,844 B = 2527 rows of 5772 B at 12 bit)
 * caps the develop at 3840x2520 at that width: cut 3848x2526 = 14,580,072 B, one row spare (the develop reads 4 rows
 * more than the cut, i.e. 17,316 B into Viton buffer A, as Canon's own 14-bit 4K does with 26,936 B).
 * Movie > 4K tall/wide (R) > Open gate view test (plain int: OFF at every power-on; Open gate only; replaces Screen view):
 *   1 P0 bars  : ONE word, PostDev k_h 0 -> -170 on Canon's sizes. Predicted: picture 85.8 pct wide, centred, a
 *                274-px bar each side. Asks whether Opti copes with taps left / right of its input (never on camera).
 *   2 T0 sizes : develop 2 x 1920 by 2 x 1260, PostDev input 3840x2520 with rectangle, origin y 180, sub-output V
 *                4 / 7, cut 3848x2526 at 252 / 107, Viton row 183; k 0 / 0. Predicted: screen = recorded cols 0..3839,
 *                rows 200..2359 at 1:1 (the centre view moved 20 px).
 *   3 Fill     : T0 + k_v -170 (span 2518.6 of 2520 rows): full screen, squeezed 14.2 pct vertically.
 *   4 Fit      : Fill + k_h -170: undistorted on output cols 274..3565, bars as in P0 (no ML bars drawn yet).
 * Every word is in t4_wftab, the k record, valid record 0 or output record 0, so the old-value checks and
 * t4_restore_all cover them. Order (matters only if a rebuild saw half a set): DenV before NumV before the Y
 * divisions, cut rows before the Viton row; restored in reverse. NOT camera-run. */
int t4_ogv;                             /* menu (rectest_r.c, RT_RESEARCH): 0 OFF, 1 P0 bars, 2 T0 sizes, 3 Fill, 4 Fit */
static int t4_ogv_run;                  /* the test the running switch was started for */
static int t4_og;                       /* stage planned / applied for the running switch, 0 = none */
static int t4_og_y;                     /* cut y for the stage (valid-area rows) */
#define T4_OG_K     0xFFFFFF56u         /* -170, Canon's FHD k: 2160 x 1194 / 1024 = 2518.6 rows; 3840 x 1024 / 1194 = 3293 px */
#define T4_OG_CH    2526                /* cut rows = develop 2520 + 6 */
#define T4_OG_X     252                 /* cut x: develop col 0 = x + 4 = MEM1 256 = recorded col 0 */
#define T4_OG_XT    272                 /* v5.78 Tall: develop col 0 = MEM1 276 = Tall col 132, centred (Canon's own x) */
static int t4_og_x = T4_OG_X;           /* cut x for the running switch */
static const struct { uint8_t i, st; uint32_t v; } t4_ogtab[] = {   /* i = index in t4_wftab, st = first stage writing it; apply order */
    {  0, 2, 1          },              /* PostDev +0x54 rectangle from the entry */
    {  1, 2, 0x09D70EFF },              /* +0x60 3839 | 2519 << 16 */
    {  3, 2, 180        },              /* +0x88 origin y = (2520 - 2160) / 2 */
    {  5, 2, 2519       },              /* +0xB4 input h - 1 */
    { 19, 2, 7          },              /* sub-output DenV, then NumV: 1260 x 4 / 7 = 720 rows per division (Canon's FHD ratio) */
    { 18, 2, 4          },
    { 14, 4, T4_OG_K    },              /* MvDevelop k_h, k_v: prefilter set only */
    { 15, 3, T4_OG_K    },
    { 10, 2, 1260       },              /* develop Ys, Yb, h */
    { 11, 2, 1260       },
    { 13, 2, 2520       },
};
#define T4_NOG ((int)(sizeof(t4_ogtab) / sizeof(t4_ogtab[0])))
/* v5.73: Fit shows the picture on output cols 274..3565 of 3840 and Opti paints the side strips light blue (camera
 * v5.72, riz's eye). ML covers them with black on its own layer: 273.4 / 3840 x 720 = 51.3 layer px each side. */
int t4_ogbar = 3;                       /* menu (rectest_r.c, RT_RESEARCH): 0 OFF, 1..5 = 50..54 px of a 720-px picture */
static int t4_ogbar_n, t4_ogbar_g[5];   /* draws in this hold; last width, left x, right x, y, rows (logged by the main task) */
static const char *t4_og_name(int st) { return st == 1 ? "P0 bars" : st == 2 ? "T0 sizes" : st == 3 ? "Fill" : st == 4 ? "Fit" : "off"; }
/* v5.74 research (desk stage OG-screen, ghidra/notes/ogscreen-desk.md): 3:2 picture on the LCD panel under Fill.
 * The panel is written by the Orca "Panel" port through the OrcaPary resizer: vertical record index 19 at 0xE0F65BA4
 * (ratio 4 / 15, 288 + 288 rows), picked by Orca Panel row {1, 6} at 0xE0F6DEAC. Canon places the picture with the
 * movie LCD record of property 0x30050 at 0xE1DB2380 {1024, 682, 1024, 576, 0, 0, 0, 53} (pointer to the property
 * at RAM 0x8464, read at every delivered frame). Fill squeezes the 3840x2520 develop into Canon's 3840x2160 product;
 * the resizer at 14 / 45 (336 + 336 rows) stretches it back: 1024x672 at screen y 5, undistorted.
 * Movie > 4K tall/wide (R) > 3:2 screen test (plain int, OFF at every power-on; Open gate + view test Fill only):
 *   1 L0 log : nothing written; logs pointer, records, Orca modes, display type, Pary registers, panel rows.
 *   2 P1     : ONE word, screen y 53 -> 0 (Canon's photo 3:2 value). Predicted: picture at the top edge, bar below.
 *   3 S1     : the 5 resizer words. Predicted: undistorted, bottom 14 pct of the frame cut off at the lower bar.
 *   4 S2     : S1 + picture H 576 -> 672, screen y 53 -> 5. Predicted: whole 3:2 frame, 5-row bars.
 * Written in magnify (both records are idle there), resizer order Den, Num, 2^21 / Num, rows 1, rows 2; restored in
 * reverse. Camera v5.74: S1 registers exactly as planned, picture 1.167x taller, no freeze; MEM(0x8464) = 0x41651B60,
 * a RAM copy of the property, so the ROM display words never reach the screen (P1 / S2 refused).
 * v5.75: P1 / S2 copy Canon's property blob (0x308 bytes, first 0x300 checked equal to ROM) into ML's own buffer,
 * patch the copy, and point MEM(0x8464) at it (uncached alias, like Canon's). Canon's RAM package is never written,
 * so nothing can be saved back to flash. The pointer goes back to Canon's at the end (only if it is still ours). */
int t4_ogs;                             /* menu (rectest_r.c, RT_RESEARCH): 0 OFF, 1 L0 log, 2 P1, 3 S1, 4 S2 */
static int t4_ogs_run;                  /* the stage the running switch was started for */
/* v5.77 (riz: choice B): Open gate is always the full 3:2 LCD picture = Fill + S2 (camera-proven v5.76). The research
 * entries override it: Open gate view test set = that test (and the 3:2 stage only if set); 3:2 screen test set alone =
 * Fill + that stage. A mismatch / refused default falls back to the centre view until 4K tall/wide changes (t4_og_dbad). */
extern int t4_pmode;                    /* CONFIG_INT t4.mode, below */
/* v5.119 Fast readout (fastro_r.c, card t_6215ae9b stage E): 16:9 / Tall / Open gate can carry the 4K AF-off line
 * (HD 1270) in the same switch: planned with the frame, written at the end of t4_apply_all (after the height words, so
 * D041224C ends at the AF-off value for this height), checked with the cpu1 probe, put back first in t4_restore_all.
 * Asked (t4_fast_req) = setting ON + one of those heights + lens on MF; a change of any of them while held re-switches,
 * like a height change. Planned / applied (t4_fast) only if fro_plan's checks pass; otherwise the frame comes up at
 * Canon's line and the log / menu say why. */
extern int fro_on;
extern const char *fro_plan(int drows);
extern void fro_apply(void);
extern int fro_verify(void);
extern int fro_restore(void);
extern void fro_marker(int on);
extern int fro_busy(void);
extern int is_manual_focus();
static int t4_fast_req, t4_fast;
static int t4_fast_want(void) { return fro_on && (t4_pmode == 1 || t4_pmode == 2 || t4_pmode == 5) && is_manual_focus(); }
static const char *t4_fast_sfx(void) { return t4_fast ? ", fast" : t4_fast_req ? ", fast OFF" : ""; }   /* hold messages */
/* v5.78 (riz): Tall (t4_pmode 2) is the same readout as Open gate, so it gets the same 3:2 LCD picture (Fill + S2):
 * develop 3840x2520 centred on the 4104x2648 Tall picture (cut x 272 = Canon's own, y 107), i.e. 132 px off each side
 * and 64 rows off top and bottom. Default only: the research tests stay Open gate only. */
#define T4_OGM(m)   ((m) == 5 || (m) == 2)
static int t4_og_dbad;                  /* v5.78: the mode whose 3:2 default failed (0 = none) */
static int t4_ogv_eff(void) { return t4_pmode == 2 ? (t4_og_dbad == 2 ? 0 : 3) : t4_pmode != 5 ? t4_ogv : t4_ogv ? t4_ogv : t4_og_dbad == 5 ? 0 : 3; }
static int t4_ogs_eff(void) { return t4_ogv_eff() != 3 ? 0 : t4_pmode == 2 ? 4 : t4_ogs ? t4_ogs : t4_ogv ? 0 : 4; }
static int t4_og_dflt_run;              /* the running switch is the default Open gate 3:2 (not a research test) */
/* v5.93 EVF32 (desk evf32-desk.md 7.1), research: Movie > 4K tall/wide (R) > EVF 3:2 test, Open gate S2 only.
 * L0: read-only log of every LCD <-> EVF switch while held. P1: also ML's blob copy, EVF record screen y 67 -> 0. */
int t4_evft;                            /* menu (rectest_r.c, RT_RESEARCH): 0 OFF, 1 L0 log, 2 L0 + P1, 3 L0 + S1, 4 Fit left, 5 Fit centre */
static int t4_evft_run;                 /* the choice the running switch was started for */
static int t4_evf_p1;                   /* P1 at the apply: 1 written, -1 refused (EVF record not Canon's) */
/* v5.94 S1 (camera v5.93: P1 did not move the EVF picture, but the Pary re-reads its record at every eye switch):
 * OrcaPary vertical record index 20 (EVF Display 1, Panel mode 7: 2160 -> 360 + 360 rows at 1 / 3) -> 7 / 18 =
 * 420 + 420 rows (the lery2 model, evf32-desk.md 6.1 / 6.2). Same remap page as index 19; written in magnify only
 * (index 20 idle there), restored in reverse. Display placement untouched (y 67 + 840 rows fits the 960-row EVF). */
static const struct { uint32_t a, old, val; } t4_evtab[] = {   /* apply order (Den first: 1 / 18 between) */
    { 0xE0F65BE4, 3,       18     },    /* Den */
    { 0xE0F65BE0, 1,       7      },    /* Num */
    { 0xE0F65BE8, 2097152, 299593 },    /* round(2^21 / Num) */
    { 0xE0F65BEC, 3,       2      },    /* floor(Den / Num) */
    { 0xE0F65BF0, 0,       8      },    /* 2 x (Den - floor x Num) */
    { 0xE0F65BF8, 1,       0      },    /* division 1 start */
    { 0xE0F65BFC, 0,       11     },    /* division 1 phase */
    { 0xE0F65C08, 9,       8      },    /* division 2 start */
    { 0xE0F65C0C, 0,       11     },    /* division 2 phase */
    { 0xE0F65BF4, 360,     420    },    /* rows, Y division 1 (after the ratio) */
    { 0xE0F65C04, 360,     420    },    /* rows, Y division 2 */
};
#define T4_NEV ((int)(sizeof(t4_evtab) / sizeof(t4_evtab[0])))
static uint32_t *t4s_ev[T4_NEV];
static int t4_evs1;                     /* S1 planned (gates ok) for this switch; 2 = written */
static const uint32_t t4_ev_rec20[14] = { 0, 1, 3, 2097152, 3, 0, 360, 1, 0, 0, 360, 9, 0, 0 };   /* 0xE0F65BDC */
static const uint32_t t4_ev_row7[15] = { 1, 7, 20, 3840, 2160, 1280, 960, 0, 0, 0, 66, 1280, 720, 0, 0 };   /* 0xE0F6DEE8 */
/* v5.95 Fit (desk EVFFIT, evffit-desk.md 3 / 4 / 6): OrcaPary H record index 20 (0xE0F61428, page 0xE0F61000, research
 * remap only) 3840 -> 1096 px (137 / 480, 548 + 548, the paryh model, exact on Canon's 96 flag-0 records); V stays
 * Canon's 1 / 3 (720 rows). 1096 x 720 = Fill's 3840 x 2520 content undistorted. Choice 4: at EVF x 0 (the port always
 * writes at VRAM 0,0), right ~184 px stale VRAM. Choice 5: + ML's blob copy EVF record picture W 1280 -> 1096, screen
 * x 0 -> 92 (Canon's Display-2 mechanism; v5.93 P1 says the EVF may ignore it: the L1 DISP readback tells why). */
static const struct { uint32_t a, old, val; } t4_ehtab[] = {   /* apply order: widths, phases, 2 mod, Den, Num, 2^21 / Num */
    { 0xE0F61440, 640,     548   },     /* word 6: output px, X division 1 */
    { 0xE0F61458, 640,     548   },     /* word 12: output px, last division */
    { 0xE0F61448, 0,       69    },     /* word 8: division 1 luma phase */
    { 0xE0F61450, 1,       171   },     /* word 10: division 1 chroma phase */
    { 0xE0F61460, 0,       69    },     /* word 14: division 2 luma phase */
    { 0xE0F61468, 1,       171   },     /* word 16: division 2 chroma phase */
    { 0xE0F6143C, 0,       138   },     /* word 5: 2 (Den - floor x Num) */
    { 0xE0F61430, 3,       480   },     /* word 2: Den (1 / 480 between: a plain reduce) */
    { 0xE0F6142C, 1,       137   },     /* word 1: Num */
    { 0xE0F61434, 2097152, 15308 },     /* word 3: round(2^21 / Num) */
};
#define T4_NEH ((int)(sizeof(t4_ehtab) / sizeof(t4_ehtab[0])))
static uint32_t *t4s_eh[T4_NEH];
static int t4_evsh;                     /* Fit H planned (1) / written (2) for this switch */
static int t4_evcen;                    /* Fit centre in ML's blob copy: 1 written, -1 refused */
/* v5.96 product: EVF Fit centred is part of the default Open gate 3:2 screen (S2), camera-proven v5.95. Research
 * EVF 3:2 test: OFF / L0 / Fit centred = Fit centred, Fit left = H only, P1 / S1 = no Fit (their own EVF tests). */
static int t4_evfit_mode(void) { return t4_evft_run == 4 ? 1 : (t4_evft_run == 2 || t4_evft_run == 3) ? 0 : 2; }
static const uint32_t t4_eh_rec20[18] = { 0, 1, 3, 2097152, 3, 0, 640, 1, 0, 0, 1, 0, 640, 21, 0, 10, 1, 0 };   /* 0xE0F61428 */
static int t4_os;                       /* stage planned / applied for the running switch, 0 = none */
static char t4_os_why[24];              /* why the stage was refused, "" = not refused */
static uint32_t t4_os_blob[0x320 / 4];  /* v5.75: ML's copy of property 0x30050 (bss, never freed: safe if a restore is missed) */
static uint32_t t4_os_p0;               /* v5.75: Canon's pointer at plan time */
#define T4_OS_OURS  ((uint32_t)UNCACHEABLE(t4_os_blob))
static int t4_os_filled;                /* v5.76: t4_os_blob holds this switch's patched copy */
static int t4_os_ptr_ok(uint32_t p) { return !(p & 3) && ((p >= 0x1000 && p < 0x7f000000) || (p >= 0xE0000000 && p < 0xE2000000)); }
#define T4_OS_PTR   0x8464u             /* DeliverStage: pointer to property 0x30050 (movie display rectangles) */
#define T4_OS_PROP  0xE1DB2360u
#define T4_OS_DREC  0xE1DB2380u         /* movie LCD record {VRAM W, H, picture W, H, src x, y, screen x, y} */
#define T4_OS_PARY  0xE0F65BA4u         /* OrcaPary vertical record, index 19 (14 words) */
#define T4_OS_ROW   0xE0F6DEACu         /* Orca Panel row {I mode 1, Panel mode 6} (15 words, check only) */
static const uint32_t t4_os_pary_old[14] = { 0, 4, 15, 524288, 3, 6, 288, 1, 3, 0, 288, 9, 3, 0 };
static const uint32_t t4_os_drec_old[8] = { 1024, 682, 1024, 576, 0, 0, 0, 53 };
static const uint32_t t4_os_row_old[15] = { 1, 6, 19, 3840, 2160, 1024, 682, 0, 0, 0, 54, 1024, 576, 0, 0 };
static const struct { uint32_t a, old; uint8_t st; } t4_ostab[] = {   /* apply order; st: 3 = S1 and S2, 4 = S2 only, 2 = P1 */
    { 0xE0F65BAC, 15,     3 },          /* Den 15 -> 45 (before Num: 4 / 45 is a plain reduce) */
    { 0xE0F65BA8, 4,      3 },          /* Num 4 -> 14 */
    { 0xE0F65BB0, 524288, 3 },          /* round(2^21 / Num) -> 149797 */
    { 0xE0F65BBC, 288,    3 },          /* rows, Y division 1 -> 336 (after the ratio: 336 rows at 4 / 15 would wait for input) */
    { 0xE0F65BCC, 288,    3 },          /* rows, Y division 2 -> 336 */
    { 0xE1DB239C, 53,     2 },          /* screen y -> 0 (P1) / 5 (S2), before H */
    { 0xE1DB238C, 576,    4 },          /* picture H -> 672 */
};
#define T4_NOS ((int)(sizeof(t4_ostab) / sizeof(t4_ostab[0])))
static uint32_t *t4s_os[T4_NOS];
static const char *t4_os_name(int st) { return st == 1 ? "L0 log" : st == 2 ? "P1" : st == 3 ? "S1" : st == 4 ? "S2" : "off"; }
/* v5.79 research (desk stage WL, ghidra/notes/widelb-desk.md 1.3): where does the Wide-line LV column limit come from
 * (live view clean only up to ~MEM1 col 4120 on a 4480-px line, coloured strip past it: camera v5.07 / v5.17)?
 * Movie > 4K tall/wide (R) > Wide view test (plain int, OFF at every power-on; centre view, replaces Screen view):
 *   1 L0  : Wide 4320x2168, nothing written: logs LTKIDS / Opti / Pary registers and the LV state, saves a dump.
 *   2 P   : Wide, valid-area x 272 -> 380 in both records (as v5.07; 380 + 3848 = 4228 <= 4480): the screen shows
 *           MEM1 384..4223 at 1:1. Predicted: strip on the right ~28 panel px if the limit is real at ~4120.
 *   3 P16 : 16:9 4104x2312 (4256 line), x 380 (4228 <= 4256). Predicted clean (control).
 *   4 PV1 : P16 + sensor 0x76 0xff -> 0 (Wide's whole-row region code, the v5.16 V1 word). Strip = candidate 2.
 * Dump ML/LOGS/WL<test>_<n>.BIN (~4 MB, once per switch 3 s into the hold, never while recording, read-only): 64 MEM1
 * rows (ML's tap, 10-bit), 64 rows of the 12-bit cut in MEMNAVI 0x10012, 2 MB of YUV slot 0x10000, the LCD panel. */
/* v5.80 (camera v5.79: P clean to MEM1 4223, no ~4120 limit on the V2 Wide line) letterbox stages, Wide only, the
 * desk WL word set (widelb-desk.md 6 / 7, every old value replayed against ROM0):
 *   5 S1 sizes : develop 2 x 2160 by 2 x 1080 from a 4328x2166 cut at x 140 (MEM1 144..4463 = the whole recorded
 *                width), PostDev input 4320x2160 with rectangle, origin x 240, chaser 4320, sub-output H 16 / 27,
 *                Viton x0 244. k 0: predicted screen = MEM1 384..4223 at 1:1 (as P). Sheared = a pitch word missing.
 *   6 S2 squeeze: + k_h -128 (PostDev k record and the MvDevelop prefilter): the whole 4320 width squeezed 8 / 9 into
 *                the 16:9 area. Light-blue side bands = k ahead of the input words (not expected).
 *   7 S3 letterbox: + OrcaPary index 19 at 32 / 135 (256 + 256 rows, shrink) and ML's display blob copy with picture
 *                H 512 at screen y 85: 1024x512 undistorted, Canon's black above / below. LCD only.
 * Apply in magnify: PostDev words, DenH, NumH, prefilter k, develop Xs / Xb / W, valid x 140 before cut w (x 272 +
 * 4328 > 4480 asserts), Win28 w, Viton x0, k record, then (S3) Pary rows, phases, floor / 2mod, Den, Num, 2^21 / Num.
 * Restore exactly reversed (t4_wl_restore). Any verdict mismatch after the rebuild sets the test OFF (normal Wide). */
/* v5.81 (camera v5.80: S1-S3 as planned, S3 letterbox geometry right, but develop cols ~4110..4325 also appear at
 * ~262..477 = -3848: a yellow strip at the left) 4096 fallback, full letterbox in one step, two placements:
 *   8 N centre: cut 4104x2166 at x 252 (MEM1 256..4351 = recorded cols 112..4207), develop 2 x 2048 by 2 x 1080,
 *               PostDev 4096x2160 rectangle, origin 128, chaser 4096, sub-output H 5 / 8, Viton x0 132, k_h -68,
 *               OrcaPary index 19 at 1 / 4 (270 + 270 rows; Canon ships 1 / 6 and 1 / 15 on the same input), display
 *               H 540 at y 71: 1024x540, 112 recorded px hidden each side.
 *   9 N left:   the same at cut x 140 (MEM1 144..4239 = recorded cols 0..4095, 224 hidden at the right).
 * Rule A (MEM1 cols >= 4256 duplicated 3848 left) predicts: centre = ~96-px copy at develop ~152..247, left clean.
 * Rule B (develop cols >= ~4104) predicts both clean. v5.17 ran centre's cut with a 2304-row develop: right strip. */
int t4_wlt;                             /* menu (rectest_r.c, RT_RESEARCH): 0 OFF, 1 L0, 2 P, 3 P16, 4 PV1, 5 S1, 6 S2, 7 S3, 8 N centre, 9 N left */
static int t4_wlt_run;                  /* the test the running switch was started for (0: none or wrong mode); internal
                                         * stage number (v5.82: F1 tests 10 / 11 run as 1 / 7 with t4_f1_run) */
static int t4_wlt_sel;                  /* v5.82: t4_wlt_eff() at the start of the running switch (the watcher compares it) */
static int t4_wl_dflt_run;              /* v5.82: the running switch is Wide's default letterbox (N centre), not a test */
static int t4_wl_dbad;                  /* v5.82: Wide's default letterbox came up wrong (v5.84: 1 = 4320 failed, 4096
                                         * next; 2 = 4096 failed too, centre view) until the mode changes */
static int t4_f1_run, t4_f1_on;         /* v5.82 research: F1 (YUV memif window 0x2800) requested / written */
static int t4_f2_run, t4_f2_on, t4_f2_n, t4_f2_ms;   /* v5.83 research: F2 (ML calls Memif_SetWindow) requested / active / calls */
static int t4_p1_run, t4_p1_on;         /* v5.85 research: HIVSHD node-count proof P1 requested / written */
static int t4_wl;                       /* test planned / applied for the running switch, 0 = none */
static char t4_wl_why[24];              /* why it was refused */
static int t4_wl_n;                     /* dumps saved this power-on */
#define T4_WL_X     380
#define T4_WL_SX    140                 /* S stages: cut x, develop col 0 = MEM1 144 = recorded col 0 */
#define T4_WL_CW    4328                /* cut / Win28 w = develop 4320 + 8 */
#define T4_WL_K     0xFFFFFF80u         /* -128: span 3840 x 1152 / 1024 = 4320.0 */
/* v5.82: camera v5.81: N centre and N left both clean (no copy, no edge tint, 1024x540). N centre is now Wide
 * 4320x2168's default LCD view in every build (t4_wlt OFF): 4096 of the 4320 recorded px, undistorted letterbox.
 * Refused (e.g. EVF in use at the switch): centre view, retried at the next switch. Applied but not as planned:
 * t4_wl_dbad, centre view until 4K tall/wide changes. Research tests 10 / 11: F1 (wl2-desk.md 4). */
/* v5.84: camera v5.83: F1 + S3 gave a clean whole-width 4320 letterbox (F1 = Canon's own 10-bit LV memif width
 * 0x2800 for the 8-bit 4K LV, so the 4320-px develop no longer aliases). It is now the default; a mismatch steps
 * down to the 4096 N centre letterbox, then to the centre view. */
static int t4_wlt_eff(void)
{
    if (!t4_wlt) return t4_pmode != 3 ? 0 : t4_wl_dbad == 0 ? 11 : t4_wl_dbad == 1 ? 8 : 0;
    return ((t4_wlt == 1 || t4_wlt == 2 || t4_wlt >= 5) && t4_pmode == 3) || ((t4_wlt == 3 || t4_wlt == 4) && t4_pmode == 1) ? t4_wlt : 0;
}
static const char *t4_wl_name(int t) { return t == 1 ? (t4_f1_run ? "F1" : t4_f2_run ? "F2" : "L0") : t == 2 ? "P" : t == 3 ? "P16" : t == 4 ? "PV1" : t == 5 ? "S1" : t == 6 ? "S2" : t == 7 ? (t4_p1_run ? "P1 HIVSHD 67" : t4_f1_run ? "F1+S3" : t4_f2_run ? "F2+S3" : "S3") : t == 8 ? "N centre" : t == 9 ? "N left" : "off"; }
#define T4_WLN(t)   ((t) >= 8)          /* v5.81 4096 variants */
#define T4_WLLB(t)  ((t) == 7 || (t) >= 8)   /* letterbox on (Pary + display) */
static int t4_wl_sx(int t) { return t == 8 ? 252 : 140; }
static int t4_wl_cw(int t) { return T4_WLN(t) ? 4104 : T4_WL_CW; }
static int t4_wl_dw(int t) { return T4_WLN(t) ? 4096 : 4320; }
static uint32_t t4_wl_k(int t) { return T4_WLN(t) ? T4_WF_K : T4_WL_K; }
static int t4_wl_ph(int t) { return T4_WLN(t) ? 540 : 512; }      /* panel picture rows; y = (682 - H) / 2 */
static const struct { uint8_t i, st; uint32_t v; } t4_wltab[] = {   /* i = index in t4_wftab, st = first stage; apply order */
    {  0, 5, 1          },              /* PostDev +0x54 rectangle on */
    {  1, 5, 0x086F10DF },              /* +0x60 4319 | 2159 << 16 */
    {  2, 5, 0x00F00402 },              /* +0x84 RectSkip kept | origin x 240 = (4320 - 3840) / 2 */
    {  4, 5, 4319       },              /* +0xB0 input w - 1 */
    {  6, 5, 4320       },              /* chaser halves */
    {  7, 5, 4320       },
    { 17, 5, 27         },              /* sub-output DenH before NumH: 2160 x 16 / 27 = 1280 = 2 x 640 */
    { 16, 5, 16         },
    { 14, 6, T4_WL_K    },              /* MvDevelop k_h (prefilter) */
    {  8, 5, 2160       },              /* develop Xs, Xb, W */
    {  9, 5, 2160       },
    { 12, 5, 4320       },
};
#define T4_NWL ((int)(sizeof(t4_wltab) / sizeof(t4_wltab[0])))
static const struct { uint32_t a, old, v; } t4_wlpy[] = {   /* S3 OrcaPary index 19, apply order (shrink: rows first) */
    { 0xE0F65BBC, 288,    256    },     /* rows, Y division 1 / 2 */
    { 0xE0F65BCC, 288,    256    },
    { 0xE0F65BC4, 3,      39     },     /* division 1 / 2 phase */
    { 0xE0F65BD4, 3,      39     },
    { 0xE0F65BB4, 3,      4      },     /* floor(Den / Num) */
    { 0xE0F65BB8, 6,      14     },     /* 2 x (Den - floor x Num) */
    { 0xE0F65BAC, 15,     135    },     /* Den before Num (4 / 135 is a plain reduce) */
    { 0xE0F65BA8, 4,      32     },     /* Num */
    { 0xE0F65BB0, 524288, 65536  },     /* round(2^21 / Num) */
};
#define T4_NWLPY ((int)(sizeof(t4_wlpy) / sizeof(t4_wlpy[0])))
static const struct { uint8_t i; uint32_t v; } t4_wntab[] = {   /* v5.81 N: index in t4_wftab, apply order */
    {  0, 1          },                 /* PostDev +0x54 rectangle on */
    {  1, 0x086F0FFF },                 /* +0x60 4095 | 2159 << 16 */
    {  2, 0x00800402 },                 /* +0x84 origin x 128 = (4096 - 3840) / 2 (set A's word) */
    {  4, 4095       },                 /* +0xB0 */
    {  6, 4096       },                 /* chasers */
    {  7, 4096       },
    { 17, 8          },                 /* sub-output DenH before NumH: 4096 x 5 / 8 = 2560 = Canon 3840 x 2 / 3 */
    { 16, 5          },
    { 14, T4_WF_K    },                 /* MvDevelop k_h prefilter */
    {  8, 2048       },                 /* develop Xs, Xb, W (set A widths, Canon heights) */
    {  9, 2048       },
    { 12, 4096       },
};
#define T4_NWN ((int)(sizeof(t4_wntab) / sizeof(t4_wntab[0])))
static const struct { uint32_t a, old, v; } t4_wnpy[] = {   /* N: OrcaPary index 19 = lery2(2160, 540, 1, 4), shrink order */
    { 0xE0F65BBC, 288,    270     },    /* rows first */
    { 0xE0F65BCC, 288,    270     },
    { 0xE0F65BC4, 3,      1       },    /* phases */
    { 0xE0F65BD4, 3,      1       },
    { 0xE0F65BA8, 4,      1       },    /* Num before Den: 1 / 15 between (Canon's index 39), never 4 / 4 */
    { 0xE0F65BAC, 15,     4       },
    { 0xE0F65BB4, 3,      4       },    /* floor(Den / Num) */
    { 0xE0F65BB8, 6,      0       },    /* 2 x (Den - floor x Num) */
    { 0xE0F65BB0, 524288, 2097152 },    /* round(2^21 / Num) */
};
static uint32_t *t4s_wnpy[sizeof(t4_wnpy) / sizeof(t4_wnpy[0])];
#define T4_NWNPY ((int)(sizeof(t4_wnpy) / sizeof(t4_wnpy[0])))
static uint32_t *t4s_wlpy[T4_NWLPY];
static int t4_os_wl;                    /* v5.80: ML's display blob copy belongs to Wide S3 (y 85, H 512) */
static int t4_wl_pdsize_ok;
static uint32_t t4_os_val(int i, int st)   /* the value word i should hold in stage st */
{
    static const uint32_t s1[5] = { 45, 14, 149797, 336, 336 };
    if (i < 5) return (st == 3 || st == 4) ? s1[i] : t4_ostab[i].old;
    if (i == 5) return st == 2 ? 0 : st == 4 ? 5 : 53;
    return st == 4 ? 672 : 576;
}
static int t4_os_writes(int i, int st) { return i < 5 ? (st == 3 || st == 4) : i == 5 ? (st == 2 || st == 4) : st == 4; }
static void t4_os_log(const char *when)
{
    /* read-only: Canon's pointer and record, Orca modes, display type, Pary vertical registers, panel rows */
    uint32_t p = MEM(T4_OS_PTR);
    int pok = t4_os_ptr_ok(p);          /* v5.75: 0x4xxxxxxx (uncached RAM) too; v5.74 skipped it */
    t4_log("OGS %s: ptr 0x8464 %x, rec %d %d %d %d %d %d %d %d, 3C054 %x, FA28 %d FA30 %d, disp %x\n", when, (int)p,
           pok ? (int)MEM(p + 0x20) : -1, pok ? (int)MEM(p + 0x24) : -1, pok ? (int)MEM(p + 0x28) : -1, pok ? (int)MEM(p + 0x2C) : -1,
           pok ? (int)MEM(p + 0x30) : -1, pok ? (int)MEM(p + 0x34) : -1, pok ? (int)MEM(p + 0x38) : -1, pok ? (int)MEM(p + 0x3C) : -1,
           (int)MEM(0x3C054), (int)MEM(0xFA28), (int)MEM(0xFA30), (int)DV_DISP_TYPE);
    t4_log("OGS %s: Pary 504 %x 508 %x 514 %x 51C %x 520 %x 53C %x 540 %x 604 %x 60C %x\n", when, (int)MEM(0xD0455504),
           (int)MEM(0xD0455508), (int)MEM(0xD0455514), (int)MEM(0xD045551C), (int)MEM(0xD0455520), (int)MEM(0xD045553C),
           (int)MEM(0xD0455540), (int)MEM(0xD0455604), (int)MEM(0xD045560C));
    t4_log("OGS %s: words %d %d %d %d %d, y %d H %d\n", when, (int)MEM(t4_ostab[0].a), (int)MEM(t4_ostab[1].a), (int)MEM(t4_ostab[2].a),
           (int)MEM(t4_ostab[3].a), (int)MEM(t4_ostab[4].a), (int)MEM(t4_ostab[5].a), (int)MEM(t4_ostab[6].a));
    /* panel VRAM luma (UYVY: Y at odd bytes) at rows 300, 560, 600, 640, 670, 678, cols 256..767: rows past 576 that
     * hold picture (not padding, Y 255 in movie mode) mean the resizer wrote 672 rows */
    uint32_t v = DV_VRAM_PANEL;
    if (v >= 0x1000 && !(v & 3))
    {
        static const int rows[6] = { 300, 560, 600, 640, 670, 678 };
        int m[6], mx[6];
        for (int k = 0; k < 6; k++)
        {
            volatile uint8_t *r = (volatile uint8_t *)(v + rows[k] * 2048);
            int s = 0, hi = 0;
            for (int x = 256; x < 768; x += 4) { int y = r[2 * x + 1]; s += y; if (y > hi) hi = y; }
            m[k] = s / 128; mx[k] = hi;
        }
        t4_log("OGS %s: panel %x Y mean/max r300 %d/%d r560 %d/%d r600 %d/%d r640 %d/%d r670 %d/%d r678 %d/%d\n", when, (int)v,
               m[0], mx[0], m[1], mx[1], m[2], mx[2], m[3], mx[3], m[4], mx[4], m[5], mx[5]);
    }
    else t4_log("OGS %s: panel VRAM %x not read\n", when, (int)v);
}
static void t4_wf_log(const char *when)
{
    t4_log("WF %s: k %d %d, PD entry %x in %d %d, MD entry %x, dev %d %d, 10b %d\n", when, (int)MEM(T4_PK), (int)MEM(T4_PK + 4),
           (int)MEM(T4_PDSTATE + 0x78), (int)MEM(T4_PDSTATE + 0xB0), (int)MEM(T4_PDSTATE + 0xB4), (int)MEM(T4_MDSTATE + 0x24),
           (int)MEM(T4_DSSIZE), (int)MEM(T4_DSSIZE + 4), (int)MEM(T4_10BIT));
}

#define T4_NYUV     4
/* v4.68: 4K engine init values in the FROM blob ({reg, value} lists) that carry the frame height; v4.64-v4.67 left
 * them at 2214, incl. the 0xD0411xxx block (sensor input side?) at h+1 = 2215. Value address (ROM), Canon's value. */
static const struct { uint32_t a, v; } t4_eng[] = {
    { 0xE1C680BC, 0x08A7109C }, { 0xE1C680CC, 0x08A7109C }, { 0xE1C680D4, 0x08A70002 }, { 0xE1C68994, 0x000008A7 },
    { 0xE1D7E084, 0x08A5213C }, { 0xE1D7E09C, 0x08A6213E }, { 0xE1C6A1C0, 0x08A5109E }, { 0xE1C6A1E8, 0x08A5008E },
    { 0xE1C6A89C, 0x08A5109E }, { 0xE1C6AF70, 0x08A5109E }, { 0xE1C6AF78, 0x08A5002E },
};
#define T4_NENG (sizeof(t4_eng) / sizeof(t4_eng[0]))
/* v4.71: extra rows selectable (sensor regs count 2-row units). Limit: 23.98p VD 1444 HD, ROD = 1110 + rows/2 must
 * stay <= RPS - 10 (1399) and VD - 45 (Canon's own tightest gap, 4K 29.97p) -> <= +578 rows. */
static int t4_sel;                      /* menu: 0 +40, 1 +200, 2 +400, 3 +480, 4 +560 */
static const int t4_steps[5] = { 40, 200, 400, 480, 560 };
static int t4_drows = 40;
static int t4_place = 1;                /* v4.88: centred by default (the mode's placement) */
static int t4_hold;                     /* v4.75 menu: 0 revert after the test, 1 hold the taller frame for recording */
static volatile int t4_holding;         /* v4.75: taller 4K path up, owned by this test (rectest_r.c asks) */
int tall4k_active(void) { return t4_holding; }                    /* v4.74 menu: 0 bottom (start reg 0x68 unchanged), 1 centred */
static int t4_d68, t4_d69;              /* change of 0x68 / 0x69 in 2-row units */
#define T4_DROWS    ((uint32_t)t4_drows)
#define T4_W        4256
#define T4_H        2214
#define T4_WSET     3040                /* 10-bit width field: (3040 * 14) >> 3 = 5320 = 4256 * 10 / 8 */
#define T4_PITCH    5320
static uint32_t t4_fit_w(void) { return (3840 * 2166 / (2166 + T4_DROWS)) & ~31u; }   /* v4.89 Fit preview width (v4.90: /32, half-size record gets /16) */
static uint32_t t4_eng_new(uint32_t v) { return v < 0x10000 ? v + T4_DROWS : v + (T4_DROWS << 16); }
/* v4.93 wider 4K test (desk stage W1, notes/wider-desk.md, ROM values re-checked): extra columns W (multiple of 8),
 * centred. Sensor 0x74/0x75 = image window start/end, pos = (v >> 8) * 48 + (v & 0xff), 4 px units (4K 378..1403);
 * line time fixed (HD 28.88 us): HD/2 = w/8 + blank + 23, so the blank (0xD0411188 = 167, sensor 0x60 = 0x10000 |
 * (2 * blank + 6)) shrinks by W/8. Width-carrying engine values below; MEM1 record w and readout record w. */
static int t4_dcols;                    /* 0 = taller tests / mode; > 0 only from Debug > Wider 4K, no raw tap */
#define T4_DCOLS    ((uint32_t)t4_dcols)
/* v4.96 longer line (desk stage W2, notes/wider-desk.md, ROM re-checked): camera v4.93 froze with the blank cut 167 -> 159.
 * HD +16 (1444 -> 1460 x 20 ns) gives room for +64 cols at Canon's blank 167 (HD/2 = w/8 + blank + 23); 23.98p kept with
 * VD 1428, RPS 1393 (= VD - 35), FA28 1610 (frame ticks = VD * HD + FA28 / 3 = 1001/24000 s exactly). HD reaches the
 * hardware through the TG list 0xD0406198/619C (= HD-1) and sensor 0x51 (= 0x2000 | (HD/2-1)); VD is derived from the
 * SensorDrive table at run time; AE keeps the line time in ns (RAM 0x022EDEF8 for mode 11). Slot 4 (23.98) only. */
static int t4_dhd;                      /* 0 or 16 */
/* v5.00: left part of the extra columns in 4-px units (0x74 start); -1 = half. Canon's 4K start 378 * 4 = 1512 px is a
 * multiple of 12 and v4.98/v4.99 (start 370 / 371) came out with every line shuffled in a 12-pixel pattern. */
static int t4_lunits = -1;
/* v5.01 (desk W4): sensor 0x76 = column region select (4K 0xff = centre ~4128 px; magnify L 0xaa / R 0x55; every
 * full-width mode 0x00). Camera v4.98-v5.00: whatever 0x74/0x75 say, only sensor cols 1502..5627 carry image.
 * -1 = leave Canon's. */
static int t4_r76 = -1;
static int t4s_i76f = -1, t4s_i76t = -1; static uint32_t t4s_o76f, t4s_o76t;
#define T4_LU       ((uint32_t)(t4_lunits >= 0 ? t4_lunits : (int)(T4_DCOLS / 8)))
static int t4_runits = -1;             /* v5.02: right part in 4-px units; -1 = the rest of DCOLS */
#define T4_RU       ((uint32_t)(t4_runits >= 0 ? t4_runits : (int)(T4_DCOLS / 4 - T4_LU)))
/* v5.02: sensor columns actually added (window), vs T4_DCOLS = MEM1 / receiver width (+8 pad cols as in 4K) */
#define T4_WINC     (4 * (T4_LU + T4_RU))
/* v5.02: frame timing per line-time step (frame ticks = VD * HD + FA28 / 3 = 1001/24000 s; RPS = VD - 35) */
#define T4_VD       (T4_DHD == 56 ? 1390 : 1428)
#define T4_RPS      (T4_VD - 35)
#define T4_FA28     (T4_DHD == 56 ? 1250 : 1610)
/* v4.98: tapped wider frame: width WN, 10-bit line = WN * 10 / 8 bytes, Mem1Path width field such that
 * (field * 14) >> 3 = line bytes (4256 -> 3040 / 5320, 4320 -> 3086 / 5400) */
#define T4_WN       (T4_W + T4_DCOLS)
#define T4_PITCHN   (T4_WN * 10 / 8)
#define T4_WSETN    ((T4_PITCHN * 8 + 13) / 14)
/* v5.03: recorder hooks (rectest_r.c): held frame width in px and the 10-bit width field Mem1Path +0x10/+0x18 shows */
int tall4k_width(void) { return t4_holding ? (int)T4_WN : T4_W; }
int tall4k_wfield(void) { return t4_holding ? (int)T4_WSETN : (int)T4_WSET; }
#define T4_DHD      ((uint32_t)t4_dhd)
#define T4_TG98     0xE1C672ECu          /* FROM: value of reg 0xD0406198 (HD-1) */
#define T4_TG9C     0xE1C672F4u          /* FROM: value of reg 0xD040619C (HD-1) */
#define T4_AELINE   0x022EDEF8u          /* AE line time ns, mode 11 (RAM-code data, ROM 0xE139A1B4) */
static int t4s_i51f = -1; static uint32_t t4s_o51f;
static uint32_t t4_hpos(int pos) { return ((uint32_t)(pos / 48) << 8) | (uint32_t)(pos % 48); }
/* kind: 1 low half + W, 2 low half + 2W, 3 value + W/8, 4 value - W/8, 5 high half + W */
static const struct { uint32_t a, v; int kind; } t4_weng[] = {
    { 0xE1C680BC, 0x08A7109C, 1 }, { 0xE1C680CC, 0x08A7109C, 1 }, { 0xE1C6A1C0, 0x08A5109E, 1 },
    { 0xE1C6A89C, 0x08A5109E, 1 }, { 0xE1C6AF70, 0x08A5109E, 1 }, { 0xE1D7E084, 0x08A5213C, 2 },
    { 0xE1D7E09C, 0x08A6213E, 2 }, { 0xE1C689A4, 0x00000213, 3 }, { 0xE1C689AC, 0x000000A7, 4 },
    { 0xE1C6AF88, 0x10980090, 5 },
    /* v4.97 (desk W3, ROM-checked): DIGIC 0xD0510xxx block, per-mode lists sent at every LV start; Canon keeps them
     * consistent with width and blank in every mode (4K / magnify / FHD): B30 = w/4+1, 800..80C = w/4+12,
     * B34 = 2*blank+3, 820..82C = 2*blank+14. v4.93 and v4.96 left them at 4K's values -> no frame. */
    { 0xE1C684B4, 0x00000429, 6 }, { 0xE1C67A64, 0x00000434, 6 }, { 0xE1C67A6C, 0x00000434, 6 },
    { 0xE1C67A74, 0x00000434, 6 }, { 0xE1C67A7C, 0x00000434, 6 },
    { 0xE1C684BC, 0x00000151, 7 }, { 0xE1C67A84, 0x0000015C, 7 }, { 0xE1C67A8C, 0x0000015C, 7 },
    { 0xE1C67A94, 0x0000015C, 7 }, { 0xE1C67A9C, 0x0000015C, 7 },
};
#define T4_NWENG (sizeof(t4_weng) / sizeof(t4_weng[0]))
static uint32_t t4_wdelta(uint32_t a)
{
    for (unsigned k = 0; k < T4_NWENG; k++)
        if (t4_weng[k].a == a)
            switch (t4_weng[k].kind)
            {
                case 1: return T4_DCOLS;
                case 2: return 2 * T4_DCOLS;
                case 3: return T4_DCOLS / 8;
                case 4: return (uint32_t)((int)T4_DHD / 2 - (int)(T4_DCOLS / 8));   /* blank (v4.96: + HD/2 growth) */
                case 5: return T4_WINC << 16;                                                  /* v5.02: window width (W4) */
                case 6: return T4_DCOLS / 4;                                                   /* w/4 + c */
                case 7: return (uint32_t)(2 * ((int)T4_DHD / 2 - (int)(T4_DCOLS / 8)));       /* 2 * blank + c */
            }
    return 0;
}
static int t4s_i74f = -1, t4s_i75f = -1, t4s_i60f = -1, t4s_i74t = -1, t4s_i75t = -1;
static uint32_t t4s_o74f, t4s_o75f, t4s_o60f, t4s_o74t, t4s_o75t;

static volatile int t4_running;
static int t4_tap = 1;           /* v4.66: 0 = no raw tap (no lv_save_raw, no 10-bit, no reflex): A/B for the hang */
static int t4_trace_ms;          /* v4.65: breadcrumb window after the first magnify exit */
/* v4.69: the live 4K list word to restore once magnify is active (lv7 is then not the list being sent) */
static volatile uint32_t *t4_pend_lv;
static uint32_t t4_pend_val;
/* v4.70: everything the revert writes, so it can run while magnify is active (camera v4.69 froze when the
 * init values were restored under the running taller path: some are evidently used per frame) */
static volatile int t4_pend_all;
static volatile int t4_pend_apply, t4_applied, t4_apply_fail;   /* v4.72: apply only while magnify is active */
static void (*t4_restore_fn)(void);
static char t4_result[80];

static void t4_log(const char *fmt, ...)
{
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    FILE *f = FIO_CreateFileOrAppend(T4_LOG);
    if (f) { FIO_WriteFile(f, b, n); FIO_CloseFile(f); }
}

static int t4_ram_ok(uint32_t a) { return a >= 0x40001000 && a < 0x7f000000 && !(a & 3); }

/* index of the word carrying reg r in a 0xffffffff-terminated list of n words, -1 if none */
static int t4_find(volatile uint32_t *l, int n, int r)
{
    for (int i = 0; i < n; i++) { if (l[i] == 0xffffffff) return -1; if ((l[i] >> 22) == (uint32_t)r) return i; }
    return -1;
}

/* write one list word through the cached alias and clean it, so cached and uncached readers both see it */
static void t4_put(volatile uint32_t *unc, uint32_t v)
{
    uint32_t *c = (uint32_t *)((uint32_t)unc & ~0x40000000);
    *c = v;
    romremap_flush(c, 4);
    if (*unc != v) *unc = v;
}

static volatile uint32_t *t4_live_lv7(void)
{
    uint32_t p = MEM(T4_LVP);
    if (p < 0x1000 || p >= 0x80000000 || (p & 3)) return 0;
    return (volatile uint32_t *)(p + 0x1bac + 7 * 0xac);
}
/* v5.17: V2 below is now the Wide layout (Debug entry removed; V1 code kept, unreachable).
 * v5.16 Wide AF test (desk D5, wider-desk.md): Canon's movie AF fails in the Wide heights (camera v5.15: hunts, then
 * orange / red at once; 16:9 / Tall fine). D5 cause [decomp]: the dual-pixel A window is placed from the AF point with
 * the 4K window start hard-coded (FUN_e06cc56e: sensor 0x70 = 48 + (cmosStart + 1320) / 4, 1320 = (378 - 48) * 4), and
 * the A+B pixels are cut from the main line at column 144 + cmosStart. Wide moves the main window start 0x74 from 378
 * to 351 units, so A and A+B sit 108 px apart. Debug > Taller 4K tests > Wide AF test (not saved):
 *   V1  4K frame height 16:9 / Tall plus sensor 0x76 = 0 (the Wide region code, Canon's FHD value): AF still fine =
 *       0x76 is not the AF breaker.
 *   V2  Wide heights with the window 378..1457 (all 216 extra px on the right) instead of 351..1430: A / A+B line up
 *       again with Canon's own constants. Screen framing = normal 4K (valid x 272); the recorded picture's optical
 *       centre moves 108 px left of the frame centre. Centre screen view only.
 * Always (read-only): the AF readout words are logged at the plan (normal 4K), after the rebuild and on change while
 * held (capped). */
static int t4_aft, t4_aft_run;          /* menu: 0 OFF, 1 V1, 2 V2 */
static void t4_af_log(const char *when)
{
    volatile uint32_t *l = t4_live_lv7();
    int i70 = l ? t4_find(l, 43, 0x70) : -1, i71 = l ? t4_find(l, 43, 0x71) : -1, i74 = l ? t4_find(l, 43, 0x74) : -1;
    int i75 = l ? t4_find(l, 43, 0x75) : -1, i76 = l ? t4_find(l, 43, 0x76) : -1;
    t4_log("AF %s: lv7 70 %x 71 %x 74 %x 75 %x 76 %x, cmosStart %d, dafcom %x, type %d, ef74 %x\n", when,
           i70 >= 0 ? (int)(l[i70] & 0x3fffff) : -1, i71 >= 0 ? (int)(l[i71] & 0x3fffff) : -1, i74 >= 0 ? (int)(l[i74] & 0x3fffff) : -1,
           i75 >= 0 ? (int)(l[i75] & 0x3fffff) : -1, i76 >= 0 ? (int)(l[i76] & 0x3fffff) : -1,
           (int)MEM(0x69628), (int)MEM(0x697D0), (int)MEM(0xF1D8), (int)MEM(0xEF74));
}
static uint32_t t4_af_sig(void)
{
    volatile uint32_t *l = t4_live_lv7();
    int i70 = l ? t4_find(l, 43, 0x70) : -1;
    return (i70 >= 0 ? l[i70] : 0) * 31u + MEM(0x69628) * 7u + MEM(0xF1D8);
}

static uint32_t t4_rowsum(int row)
{
    volatile uint32_t *r = (volatile uint32_t *)(T4_MEM1 + row * T4_PITCH);
    uint32_t h = 0;
    for (int i = 0; i < 256; i += 4) h = h * 31 + r[i];
    return h;
}

/* keep the pack setup consistent with whatever width Canon just wrote; returns 1 if it acted */
static int t4_reflex(int *narrowed, int *reflex14)
{
    if (!t4_tap) return 0;
    /* v4.98: the wider rebuild writes +18 = WN (4320): narrow to its own 10-bit field; normal 4K keeps 4256 -> 3040 */
    uint32_t w18 = MEM(T4_PATH + 0x18), f2 = MEM(T4_PATH + 0x6c);
    int is4k = w18 == T4_W || (T4_DCOLS && w18 == T4_WN);
    uint32_t wset = w18 == T4_W ? T4_WSET : T4_WSETN;
    int is10 = w18 == T4_WSET || (T4_DCOLS && w18 == T4_WSETN);
    if (is4k && f2 == 0)                                /* 4K rebuild: re-narrow for 10-bit */
    {
        uint32_t o = cli(); MEM(T4_PATH + 0x18) = wset; sei(o);
        (*narrowed)++;
        return 1;
    }
    if (!is4k && !is10 && f2 == 0)                      /* other mode (magnify): no 10-bit width -> 14-bit */
    {
        uint32_t o = cli(); MEM(T4_PATH + 0x6c) = 2; MEM(T4_PATH + 0x70) = 1; sei(o);
        (*reflex14)++;
        return 1;
    }
    if (is4k && f2 == 2)                                /* back in 4K at 14-bit: 10-bit */
    {
        uint32_t o = cli(); MEM(T4_PATH + 0x18) = wset; MEM(T4_PATH + 0x6c) = 0; MEM(T4_PATH + 0x70) = 0; sei(o);
        (*narrowed)++;
        return 1;
    }
    return 0;
}

/* wait for a magnify-in/-out cycle (m_SensorMode 13 then 12) while running the reflex; 0 = done, 1 = cancel, 2 = timeout */
static uint32_t t4s_base; static volatile uint32_t *t4s_full, *t4s_lvt; static int t4s_i69f, t4s_i97f, t4s_i69t;
static uint32_t t4s_o69f, t4s_o97f, t4s_o69t, t4s_orec_h; static int t4s_i68f = -1, t4s_i68t = -1; static uint32_t t4s_o68f, t4s_o68t; static uint32_t *t4s_rec_ram; static volatile uint16_t *t4s_geo, *t4s_rod;
static const uint8_t t4s_rod_slots[4] = { 2, 3, 4, 9 };
static int t4s_slot;
static uint32_t t4s_sd;                 /* v4.96: SensorDrive table (RAM) */
static void t4_sdw(uint32_t field, uint32_t v)
{
    uint16_t *c = (uint16_t *)((t4s_sd + field + 11 * 0x1a + 4 * 2) & ~0x40000000);
    *c = v; romremap_flush(c, 2);
}
static void t4_apply_all(void)
{
    t4s_rec_ram[1] = T4_H + T4_DROWS; romremap_flush(&t4s_rec_ram[1], 4);
    t4_put(&t4s_full[t4s_i69f], t4s_o69f + t4_d69);
    t4_put(&t4s_full[t4s_i97f], t4s_o97f + T4_DROWS / 2);
    t4_put(&t4s_lvt[t4s_i69t], t4s_o69t + t4_d69);
    if (t4_d68) { t4_put(&t4s_full[t4s_i68f], t4s_o68f - t4_d68); t4_put(&t4s_lvt[t4s_i68t], t4s_o68t - t4_d68); }
    uint16_t *gc = (uint16_t *)((uint32_t)&t4s_geo[1] & ~0x40000000);
    *gc = T4_H + T4_DROWS; romremap_flush(gc, 2);
    for (int k = 0; k < 4; k++)
    {
        uint16_t *rc2 = (uint16_t *)((uint32_t)&t4s_rod[t4s_rod_slots[k]] & ~0x40000000);
        if (t4s_rod_slots[k] == t4s_slot || T4_DROWS <= 40) { *rc2 = 1110 + T4_DROWS / 2; romremap_flush(rc2, 2); }
    }
    for (unsigned k = 0; k < T4_NENG; k++)
        t4_put((volatile uint32_t *)(t4s_base + (t4_eng[k].a - T4_FROM)), t4_eng_new(t4_eng[k].v) + t4_wdelta(t4_eng[k].a));
    if (T4_DCOLS || T4_DHD)
    {
        /* v4.93: width-only engine values (the shared ones got their delta above), records, sensor window + blank */
        for (unsigned k = 0; k < T4_NWENG; k++)
        {
            int shared = 0;
            for (unsigned j = 0; j < T4_NENG; j++) if (t4_eng[j].a == t4_weng[k].a) shared = 1;
            if (!shared) t4_put((volatile uint32_t *)(t4s_base + (t4_weng[k].a - T4_FROM)), t4_weng[k].v + t4_wdelta(t4_weng[k].a));
        }
        t4s_rec_ram[0] = T4_W + T4_DCOLS; romremap_flush(&t4s_rec_ram[0], 4);
        uint16_t *gw = (uint16_t *)((uint32_t)&t4s_geo[0] & ~0x40000000);
        *gw = T4_W + T4_DCOLS; romremap_flush(gw, 2);
        t4_put(&t4s_full[t4s_i74f], (t4s_o74f & ~0x3fffff) | t4_hpos(378 - T4_LU));
        t4_put(&t4s_full[t4s_i75f], (t4s_o75f & ~0x3fffff) | t4_hpos(1403 + T4_RU));
        t4_put(&t4s_lvt[t4s_i74t], (t4s_o74t & ~0x3fffff) | t4_hpos(378 - T4_LU));
        t4_put(&t4s_lvt[t4s_i75t], (t4s_o75t & ~0x3fffff) | t4_hpos(1403 + T4_RU));
        t4_put(&t4s_full[t4s_i60f], (t4s_o60f & ~0x3fffff) | (0x10000 | (2 * (167 + T4_DHD / 2 - T4_DCOLS / 8) + 6)));
        if (t4_r76 >= 0)
        {
            t4_put(&t4s_full[t4s_i76f], (t4s_o76f & ~0x3fffff) | (uint32_t)t4_r76);
            t4_put(&t4s_lvt[t4s_i76t], (t4s_o76t & ~0x3fffff) | (uint32_t)t4_r76);
        }
    }
    if (t4_r76 >= 0 && !(T4_DCOLS || T4_DHD) && t4s_i76f >= 0)      /* v5.16 Wide AF test V1: 0x76 alone */
    {
        t4_put(&t4s_full[t4s_i76f], (t4s_o76f & ~0x3fffff) | (uint32_t)t4_r76);
        t4_put(&t4s_lvt[t4s_i76t], (t4s_o76t & ~0x3fffff) | (uint32_t)t4_r76);
    }
    if (T4_DHD)
    {
        /* v4.96: line time + frame length (all inactive until the magnify exit rebuilds 4K) */
        t4_put((volatile uint32_t *)(t4s_base + (T4_TG98 - T4_FROM)), 0x5a3 + T4_DHD);
        t4_put((volatile uint32_t *)(t4s_base + (T4_TG9C - T4_FROM)), 0x5a3 + T4_DHD);
        t4_put(&t4s_full[t4s_i51f], (t4s_o51f & ~0x3fffff) | (0x2000 | ((1444 + T4_DHD) / 2 - 1)));
        t4_sdw(0x820, 1444 + T4_DHD); t4_sdw(0, T4_VD); t4_sdw(0x618, T4_RPS); t4_sdw(0xa28, T4_FA28);
        t4_put((volatile uint32_t *)T4_AELINE, 20 * (1444 + T4_DHD));
    }
    for (int k = 0; k < T4_NYUV; k++)          /* v4.82: Canon's display crop follows the centred window */
    {
        volatile uint32_t *e = (volatile uint32_t *)(T4_YUV + k * 0x20);
        t4_put(&e[1], T4_H + T4_DROWS);
        t4_put(&e[5], 58 + 2 * t4_d68);
    }
    for (int k = 0; k < 2; k++)
        if (t4s_var[k])
        {
            t4s_var[k][1] = T4_H + T4_DROWS;
            if (t4_preview) { t4s_var[k][4] = 47; t4s_var[k][6] = t4s_var[k][10] = 2166 + T4_DROWS; }
            else t4s_var[k][4] = 47 + 2 * t4_d68;
            if (T4_DCOLS && t4_wlv)
            {
                t4s_var[k][0] = T4_WN;
                if (t4_wlv == 2) t4s_var[k][3] = 272 + 4 * T4_LU;
                if (t4_wlv == 3) t4s_var[k][3] = (272 + 4 * T4_LU + 15) & ~15u;   /* v5.07 test: x on 16 px (Canon's 4K 272 = 17 * 16) */
            }
            if (t4_wl >= 2 && t4_wl <= 4) t4s_var[k][3] = T4_WL_X;   /* v5.79 Wide view test P / P16 / PV1 */
            romremap_flush(t4s_var[k], 44);
            if (t4_preview == 2 && t4s_vout[k]) { t4s_vout[k][2] = t4_fit_w(); t4s_vout[k][12] = t4_fit_w() / t4s_vout[k][5]; romremap_flush(t4s_vout[k], 68); }
        }
    if (t4_wf && t4s_pk && t4s_var[0] && t4s_vout[0])
    {
        /* v5.14 whole-frame view: PostDev k, PostDev entry 0, develop record, MvDev entry 1 ... */
        t4s_pk[0] = t4s_pk[1] = T4_WF_K; romremap_flush(t4s_pk, 8);
        for (int i = 0; i < T4_NWF; i++)
            if (t4s_wf[i]) { *t4s_wf[i] = t4_wftab[i].wf; romremap_flush(t4s_wf[i], 4); }
        /* ... then the Viton window and, last, the cut (it enlarges what reaches the raw buffer). Record 0 only:
         * the twin records belong to flag3 = 1 (FHD from 4K crop), which never runs in 4K standby. */
        t4s_vout[0][0] = (T4_WF_CW - 3840) / 2; t4s_vout[0][1] = (T4_WF_CH - 2160) / 2; romremap_flush(t4s_vout[0], 68);
        t4s_var[0][3] = t4_wf_x; t4s_var[0][4] = t4_wf_y;
        t4s_var[0][5] = t4s_var[0][9] = T4_WF_CW; t4s_var[0][6] = t4s_var[0][10] = T4_WF_CH;
        romremap_flush(t4s_var[0], 44);
    }
    if (t4_og && t4s_pk && t4s_var[0] && t4s_vout[0])
    {
        /* v5.72 Open gate view test: k record, PostDev entry, sub-output, prefilter, develop record ... */
        if (t4_og == 1 || t4_og == 4) t4s_pk[0] = T4_OG_K;
        if (t4_og >= 3) t4s_pk[1] = T4_OG_K;
        romremap_flush(t4s_pk, 8);
        if (t4_og >= 2)
        {
            for (int i = 0; i < T4_NOG; i++)
            {
                uint32_t *w = t4s_wf[t4_ogtab[i].i];
                if (t4_og >= t4_ogtab[i].st && w) { *w = t4_ogtab[i].v; romremap_flush(w, 4); }
            }
            /* ... then the cut (its rows size the raw buffer write) and, last, the Viton window row */
            t4s_var[0][3] = t4_og_x; t4s_var[0][4] = t4_og_y;
            t4s_var[0][6] = t4s_var[0][10] = T4_OG_CH;
            romremap_flush(t4s_var[0], 44);
            t4s_vout[0][1] = (T4_OG_CH - 2160) / 2; romremap_flush(t4s_vout[0], 68);
        }
    }
    if (t4_wl >= 5 && t4s_pk && t4s_var[0] && t4s_vout[0])
    {   /* v5.80 Wide letterbox stages, desk order (see t4_wlt); v5.81 N variants with their own tables */
        if (T4_WLN(t4_wl))
        {
            for (int i = 0; i < T4_NWN; i++)
            {
                uint32_t *w = t4s_wf[t4_wntab[i].i];
                if (w) { *w = t4_wntab[i].v; romremap_flush(w, 4); }
            }
        }
        else
            for (int i = 0; i < T4_NWL; i++)
            {
                uint32_t *w = t4s_wf[t4_wltab[i].i];
                if (t4_wl >= t4_wltab[i].st && w) { *w = t4_wltab[i].v; romremap_flush(w, 4); }
            }
        t4s_var[0][3] = t4_wl_sx(t4_wl); romremap_flush(t4s_var[0], 44);   /* x first: 272 + 4328 > 4480 */
        t4s_var[0][5] = t4s_var[0][9] = t4_wl_cw(t4_wl); romremap_flush(t4s_var[0], 44);
        t4s_vout[0][0] = (t4_wl_cw(t4_wl) - 3840) / 2; romremap_flush(t4s_vout[0], 68);
        if (t4_wl >= 6) { t4s_pk[0] = t4_wl_k(t4_wl); romremap_flush(t4s_pk, 8); }
        if (t4_wl == 7)
            for (int i = 0; i < T4_NWLPY; i++)
                if (t4s_wlpy[i]) { *t4s_wlpy[i] = t4_wlpy[i].v; romremap_flush(t4s_wlpy[i], 4); }
        if (T4_WLN(t4_wl))
            for (int i = 0; i < T4_NWNPY; i++)
                if (t4s_wnpy[i]) { *t4s_wnpy[i] = t4_wnpy[i].v; romremap_flush(t4s_wnpy[i], 4); }
        if (T4_WLLB(t4_wl) && t4_os_wl && t4_os_p0 && MEM(T4_OS_PTR) == t4_os_p0)
        {
            for (int i = 0; i < 0x308 / 4; i++) t4_os_blob[i] = MEM(t4_os_p0 + 4 * i);
            t4_os_blob[0x3C / 4] = (682 - t4_wl_ph(t4_wl)) / 2;   /* screen y 85 / 71 */
            t4_os_blob[0x2C / 4] = t4_wl_ph(t4_wl);                /* picture H = 2160 x 1024 / develop w */
            romremap_flush(t4_os_blob, 0x308);
            t4_os_filled = 1;
            MEM(T4_OS_PTR) = T4_OS_OURS;
            romremap_flush((void *)T4_OS_PTR, 4);
        }
    }
    if (t4_os >= 2 && t4_og == 3)               /* v5.74 3:2 screen test, in t4_ostab order */
        for (int i = 0; i < T4_NOS; i++)
            if (i < 5 && t4s_os[i] && t4_os_writes(i, t4_os)) { *t4s_os[i] = t4_os_val(i, t4_os); romremap_flush(t4s_os[i], 4); }
    if (t4_evs1 == 1 && t4_os == 4 && t4_og == 3)   /* v5.94 EVF S1: index 20 is idle in magnify */
    {
        for (int i = 0; i < T4_NEV; i++) if (t4s_ev[i]) { *t4s_ev[i] = t4_evtab[i].val; romremap_flush(t4s_ev[i], 4); }
        t4_evs1 = 2;
    }
    if (t4_evsh == 1 && t4_os == 4 && t4_og == 3)   /* v5.95 EVF Fit H: index 20 is idle in magnify */
    {
        for (int i = 0; i < T4_NEH; i++) if (t4s_eh[i]) { *t4s_eh[i] = t4_ehtab[i].val; romremap_flush(t4s_eh[i], 4); }
        t4_evsh = 2;
    }
    if ((t4_os == 2 || t4_os == 4) && t4_og == 3 && t4_os_p0 && MEM(T4_OS_PTR) == t4_os_p0)
    {   /* v5.75: our copy of Canon's blob, patched, then the pointer (the record is idle in magnify) */
        for (int i = 0; i < 0x308 / 4; i++) t4_os_blob[i] = MEM(t4_os_p0 + 4 * i);
        t4_os_blob[0x3C / 4] = t4_os_val(5, t4_os);   /* screen y */
        t4_os_blob[0x2C / 4] = t4_os_val(6, t4_os);   /* picture H */
        if (t4_evft_run == 2 && t4_os == 4)
        {   /* v5.93 EVF P1: EVF record (+0xA0) screen y 67 -> 0, Canon's photo 3:2 EVF value; only if it is Canon's */
            int ok = t4_os_blob[0xA0 / 4] == 1280 && t4_os_blob[0xA4 / 4] == 960 && t4_os_blob[0xAC / 4] == 720 && t4_os_blob[0xBC / 4] == 67;
            if (ok) t4_os_blob[0xBC / 4] = 0;
            t4_evf_p1 = ok ? 1 : -1;
        }
        if (t4_evfit_mode() == 2 && t4_evsh == 2 && t4_os == 4)
        {   /* v5.95 Fit centre: EVF record (+0xA0) picture W 1280 -> 1096, screen x 0 -> 92 (x before W: 92 + 1280 would
             * pass the 1280 screen; DISP needs even x / W); only if the record is Canon's */
            int ok = t4_os_blob[0xA0 / 4] == 1280 && t4_os_blob[0xA4 / 4] == 960 && t4_os_blob[0xA8 / 4] == 1280 && t4_os_blob[0xAC / 4] == 720
                  && t4_os_blob[0xB0 / 4] == 0 && t4_os_blob[0xB4 / 4] == 0 && t4_os_blob[0xB8 / 4] == 0 && t4_os_blob[0xBC / 4] == 67;
            if (ok) { t4_os_blob[0xA8 / 4] = 1096; t4_os_blob[0xB8 / 4] = 92; }
            t4_evcen = ok ? 1 : -1;
        }
        romremap_flush(t4_os_blob, 0x308);
        t4_os_filled = 1;
        MEM(T4_OS_PTR) = T4_OS_OURS;
        romremap_flush((void *)T4_OS_PTR, 4);
    }
    if (t4_fast) fro_apply();                   /* v5.119: AF-off line last (D041224C after the height words) */
}

/* v5.76: camera v5.75: delivInit fetches the four display blobs again at every LV start, so the pointer set in magnify
 * was replaced by Canon's on the way out (magnify itself reads 0x845C, not 0x8464). Point it at our copy again after
 * the rebuild and whenever Canon re-fetches it while held. One aligned word; our copy differs from Canon's only in
 * y / H, both inside the 1024x682 VRAM (DISP checks only the source rectangle). A missed restore heals itself at the
 * next LV start (Canon's fetch). Returns 1 when it re-pointed. */
static int t4_os_repoint(void)
{
    if (!(t4_os == 2 || t4_os == 4 || t4_os_wl) || !t4_os_p0 || !t4_os_filled) return 0;   /* v5.80: + Wide S3 */
    if (MEM(T4_OS_PTR) != t4_os_p0) return 0;
    MEM(T4_OS_PTR) = T4_OS_OURS;
    romremap_flush((void *)T4_OS_PTR, 4);
    vram_params_set_dirty();                /* v5.77: ML's LV geometry follows (vram.c, t4_lcd32_on) */
    return 1;
}

/* v5.82: riz (v5.81): "a bar along the bottom of the screen flickering" during the switch. delivInit restores
 * Canon's display blob at the LV start after magnify, and ML re-pointed only after ~4 s of post-switch logging:
 * meanwhile Canon showed 576 rows of a 540-row picture (stale rows at the bottom). Now re-pointed every 5 ms from
 * the magnify exit (trace and settle loops of the apply cycle). Cleared by t4_restore_all. */
static int t4_os_early, t4_os_early_n, t4_os_early_ms;
static void t4_os_early_rp(uint32_t t1)
{
    if (!t4_os_early || !t4_applied) return;
    if (t4_os_repoint())
    {
        if (!t4_os_early_n) t4_os_early_ms = (int)(get_ms_clock() - t1);
        t4_os_early_n++;
    }
}

/* v5.77: vram.c: the LCD shows our 1024x672 record at y 5 (pointer ours, S2) */
int t4_lcd32_on(void)
{
    return t4_os == 4 && t4_os_filled && MEM(T4_OS_PTR) == T4_OS_OURS;
}
/* v5.80: vram.c: the LCD shows our 1024x512 Wide letterbox at y 85 (S3, pointer ours) */
int t4_lcdwl_on(void)               /* v5.81: returns the picture height (512 / 540) or 0 */
{
    return t4_os_wl && t4_os_filled && MEM(T4_OS_PTR) == T4_OS_OURS ? t4_wl_ph(t4_wl) : 0;
}
#ifdef RT_RESEARCH
/* v5.93 EVF32 L0 (desk evf32-desk.md 1.4 / 7.1), read-only. Canon's display controller type (DV_DISP_TYPE) flips at
 * the eye switch before the LV job follows; the job's type / shrink flag then re-run the Orca mode set (FA30, Pary).
 * On every DV_DISP_TYPE change while held: sample every 20 ms for 0.5 s, then every 100 ms to 3 s, into RAM; write the
 * series in one file write (the loop keeps its 5-ms pace). At most 8 series per hold. */
#define T4_EVN 52
static uint32_t t4_evs[T4_EVN][30];
static int t4_evn, t4_evser, t4_ev_on, t4_ev_init;
static uint32_t t4_evt0, t4_evlast, t4_evdisp;
static void t4_ev_sample(uint32_t now)
{
    if (t4_evn >= T4_EVN) return;
    uint32_t *w = t4_evs[t4_evn++], p = MEM(0xD160);   /* vram state: +0x98 job display type, +0xCC EVF shrink */
    if ((p & 3) || p < 0x1000 || p >= 0x7f000000) p = 0;
    w[0] = now - t4_evt0; w[1] = DV_DISP_TYPE; w[2] = CURRENT_GUI_MODE; w[3] = lv; w[4] = MEM(T4_STATE + 0xc);
    w[5] = p ? MEM(p + 0x98) : 0xEEEE; w[6] = p ? MEM(p + 0xCC) : 0xEEEE;
    w[7] = MEM(0x213D0); w[8] = MEM(0x213D8); w[9] = MEM(0x213D4);   /* PostDev mode cache: Panel, I, Line */
    w[10] = MEM(0xFA28); w[11] = MEM(0xFA30); w[12] = MEM(0xFA34); w[13] = MEM(T4_OS_PTR);
    w[14] = MEM(0xD0455504); w[15] = MEM(0xD045551C); w[16] = MEM(0xD0455604);   /* Pary V ratio, rows div 1, out size */
    w[17] = MEM(0xD0455304); w[18] = MEM(0xD045531C); w[19] = MEM(0xD0455344);   /* Pary H */
    w[20] = DV_VRAM_EVF; w[21] = DV_VRAM_PANEL;
    /* v5.95 L1 (evffit-desk.md 6.1), read-only: DISP layer 0 RAM shadow (0x4F89C: +0x1C screen x | y << 16, +0x20 src,
     * +0x24 W | H << 16, +0x28 flags), the layer-0 registers (one bank for LCD and EVF) and the LCD / EVF write gate */
    w[22] = MEM(0x4F89C + 0x1C); w[23] = MEM(0x4F89C + 0x20); w[24] = MEM(0x4F89C + 0x24); w[25] = MEM(0x4F89C + 0x28);
    w[26] = MEM(0xD030423C); w[27] = MEM(0xD0304238); w[28] = MEM(0xD0304230); w[29] = MEM(0xD010B0C0);
}
static void t4_ev_flush(const char *why)
{
    static char b[12288];
    int n = snprintf(b, sizeof(b), "EVF series %d (%s), %d samples: +ms disp gui lv mode | job shrink | 213D0 D8 D4 | FA28 FA30 FA34 | ptr | V504 51C 604 | H304 31C 344 | evf panel"
                     " || L1 layer0 shadow xy src wh flags | 423C 4238 4230 | B0C0\n",
                     t4_evser, why, t4_evn);
    for (int i = 0; i < t4_evn && n < (int)sizeof(b) - 240; i++)
    {
        uint32_t *w = t4_evs[i];
        n += snprintf(b + n, sizeof(b) - n, "  +%d %x %d %d %d | %x %d | %d %d %d | %d %d %d | %x | %x %x %x | %x %x %x | %x %x || %x %x %x %x | %x %x %x | %x\n",
                      (int)w[0], (int)w[1], (int)w[2], (int)w[3], (int)w[4], (int)w[5], (int)w[6], (int)w[7], (int)w[8], (int)w[9],
                      (int)w[10], (int)w[11], (int)w[12], (int)w[13], (int)w[14], (int)w[15], (int)w[16], (int)w[17], (int)w[18],
                      (int)w[19], (int)w[20], (int)w[21], (int)w[22], (int)w[23], (int)w[24], (int)w[25], (int)w[26], (int)w[27],
                      (int)w[28], (int)w[29]);
    }
    uint32_t v = DV_VRAM_EVF;
    if ((DV_DISP_TYPE & 0x10) && v >= 0x1000 && !(v & 3) && n < (int)sizeof(b) - 160)
    {   /* EVF VRAM luma (UYVY, pitch 2560), cols 256..1023: rows past 720 that hold picture = the Panel port wrote more */
        static const int rows[6] = { 300, 700, 715, 730, 800, 900 };
        int m[6], mx[6];
        for (int k = 0; k < 6; k++)
        {
            volatile uint8_t *r = (volatile uint8_t *)(v + rows[k] * 2560);
            int s = 0, hi = 0;
            for (int x = 256; x < 1024; x += 4) { int y = r[2 * x + 1]; s += y; if (y > hi) hi = y; }
            m[k] = s / 192; mx[k] = hi;
        }
        n += snprintf(b + n, sizeof(b) - n, "  EVF VRAM %x Y mean/max r300 %d/%d r700 %d/%d r715 %d/%d r730 %d/%d r800 %d/%d r900 %d/%d\n", (int)v,
                      m[0], mx[0], m[1], mx[1], m[2], mx[2], m[3], mx[3], m[4], mx[4], m[5], mx[5]);
    }
    if (n > (int)sizeof(b) - 1) n = sizeof(b) - 1;
    FILE *f = FIO_CreateFileOrAppend(T4_LOG);
    if (f) { FIO_WriteFile(f, b, n); FIO_CloseFile(f); }
    t4_ev_on = 0; t4_evn = 0;
}
static void t4_ev_tick(void)                /* hold loop, every pass while held */
{
    if (!t4_evft_run) return;
    uint32_t now = get_ms_clock(), d = DV_DISP_TYPE;
    if (!t4_ev_init) { t4_ev_init = 1; t4_evdisp = d; return; }
    if (d != t4_evdisp)
    {
        if (t4_ev_on) t4_ev_flush("next switch");
        t4_evdisp = d;
        if (t4_evser >= 8) return;
        t4_evser++; t4_ev_on = 1; t4_evn = 0; t4_evt0 = now;
        t4_ev_sample(now); t4_evlast = now;
        return;
    }
    if (!t4_ev_on) return;
    uint32_t e = now - t4_evt0;
    if (e >= 3000) { t4_ev_flush("3 s"); return; }
    if (now - t4_evlast >= (e < 500 ? 20u : 100u)) { t4_ev_sample(now); t4_evlast = now; }
}
static void t4_ev_end(void) { if (t4_ev_on) t4_ev_flush("hold ended"); t4_ev_init = 0; t4_evser = 0; }
#else
static void t4_ev_tick(void) {}
static void t4_ev_end(void) {}
#endif
/* v5.82 research F1 (desk WL2, wl2-desk.md 4): raw2yuvInit registers the YUV slots with a memif window from
 * LvMode_MemifWidth: 0x2000 B (4096 px) for 4K 8-bit, so develop cols >= 4096 alias (the v5.80 copy). The cbz at
 * 0xE00D0AEA (word 0xE00D0AE8 = 0xB110FD2B) skips Canon's 10-bit width 0x1400 for LV modes 3 / 0xB / 0xC; a nop there
 * gives 0x2800 (5120 px x 2176 lines = exactly the 22,282,240-B slot; develop h <= 2176 only). Code page 0xE00D0000
 * (research romremap only, RR_P2). Written in magnify, both cores' I-caches invalidated (as hfrtall's code patches),
 * restored in magnify. Widths logged from the memif table (RAM 0x742A8 + 12 ch + 4, ch 4..7 = the YUV slots). */
#define T4_F1_W     0xE00D0AE8u
#define T4_F1_OLD   0xB110FD2Bu
#define T4_F1_NEW   0xBF00FD2Bu
#define T4_F1_MW(ch) (0x742A8u + 12u * (ch) + 4u)
static int t4_f1_set(int on)
{
    uint16_t *h = (uint16_t *)romremap_ram(T4_F1_W + 2);
    if (!h) return -1;
    *h = on ? 0xBF00 : 0xB110; romremap_flush(h, 2);
    _sync_caches();
    int c = -1, n = 0; uint32_t v = 0;
    romremap_cpu1(0, &c, &v, &n);       /* cpu1 runs ICIALLU in the probe */
    t4_f1_on = on;
    if (on && !t4_wl_dflt_run)
    {   /* v5.83 research diagnostics (v5.82's failure was a build fault; kept for the research tests) */
        uint32_t o[10], q[10];
        romremap_diag(T4_F1_W, o);
        romremap_diag(0xE08F3A44, q);   /* control: an HFR code page that works on camera (section 0xE0800000) */
        t4_log("  F1 diag: RAM alias %x now %x, ROM view %x; TTBR0 %x TTBR1 %x TTBCR %x, our L1 %x\n", (int)o[9],
               o[9] ? (int)*(volatile uint32_t *)(o[9] & ~3u) : -1, (int)MEM(T4_F1_W), (int)o[0], (int)o[1], (int)o[2], (int)o[3]);
        t4_log("  F1 diag 0xE00D0: live L1 %x L2 %x, ours L1 %x L2 %x, probe %d; control 0xE08F3: live L1 %x L2 %x, ours L1 %x L2 %x, probe %d\n",
               (int)o[4], (int)o[5], (int)o[6], (int)o[7], (int)o[8], (int)q[4], (int)q[5], (int)q[6], (int)q[7], (int)q[8]);
    }
    return 0;
}
/* v5.83 research F2 (desk WL2 route 2): no ROM page. Once the 4K LV runs again after the magnify exit (and every 5 ms
 * while held), any YUV window (ch 4..7) Canon (re)registered at 0x2000 B is re-registered by ML at 0x2800 through
 * Canon's own Memif_SetWindow(ch, width, base) (0xE0671998, Thumb; asserts width % 0x400, base % 0x10000; the same
 * call raw2yuvInit makes). Live change: 1-2 torn frames expected. Stops at the ending magnify (t4_restore_all). */
#define T4_MW_TAB   0x742A8u
static int (*const t4_memif_setwindow)(int ch, uint32_t width, uint32_t base) = (void *)(0xE0671998u | 1);
static void t4_f2_check(uint32_t t1)
{
    if (!t4_f2_on) return;
    for (int ch = 4; ch <= 7; ch++)
    {
        uint32_t w = MEM(T4_MW_TAB + 12u * ch + 4u), b = MEM(T4_MW_TAB + 12u * ch + 8u);
        if (w != 0x2000 || !b || (b & 0xFFFF)) continue;
        t4_memif_setwindow(ch, 0x2800, b);
        t4_f2_n++;
        if (!t4_f2_ms) t4_f2_ms = (int)(get_ms_clock() - t1);
        if (t4_f2_n <= 12) t4_log("  F2: ch %d width %x -> %x (base %x) at +%d ms\n", ch, (int)w, (int)MEM(T4_MW_TAB + 12u * ch + 4u), (int)b,
                                  (int)(get_ms_clock() - t1));
    }
}

/* v5.85 research P1 (desk WL3, wl3-desk.md 4): the right-edge LV tint is SAP HIVSHD's horizontal shading gains: for
 * 4K FUN_e08f39ec loads `mov.w r0,#0x110` (272 halfwords = 2 planes x 68 nodes at 64 px, last node MEM1 4288) at
 * 0xE08F3A20 (ROM 0x7088F44F; page 0xE08F3000, remapped in every build for the HFR code patches). P1 writes 0x7086F44F
 * (268 = 67 nodes) in magnify: predicted, the colour ramp moves one node (64 px) left and the logs read 0x10C /
 * 0x00430000. Restored in magnify. Read-only checks after the rebuild: RAM 0x1B07C (count), 0x1B0C8 (list value of
 * the node register), register 0xD0413200 (breadcrumb first). Never with HFR tall (same page, other words). */
#define T4_P1_W     0xE08F3A20u
#define T4_P1_OLD   0x7088F44Fu
#define T4_P1_NEW   0x7086F44Fu
static int t4_p1_set(int on)
{
    uint32_t *w = (uint32_t *)romremap_ram(T4_P1_W);
    if (!w) return -1;
    *w = on ? T4_P1_NEW : T4_P1_OLD; romremap_flush(w, 4);
    _sync_caches();
    int c = -1, n = 0; uint32_t v = 0;
    romremap_cpu1(0, &c, &v, &n);       /* cpu1 runs ICIALLU in the probe */
    t4_p1_on = on;
    return 0;
}
static void t4_p1_log(const char *when)
{
    t4_log("P1 %s: code word %x (RAM %x), RAM 1B07C %x 1B0C8 %x; reading 0xD0413200\n", when, (int)MEM(T4_P1_W),
           romremap_ram(T4_P1_W) ? (int)*(uint32_t *)romremap_ram(T4_P1_W) : -1, (int)MEM(0x1B07C), (int)MEM(0x1B0C8));
    t4_log("P1 %s: node register 0xD0413200 %x\n", when, (int)MEM(0xD0413200));
}

static void t4_f1_log(const char *when)
{
    t4_log("F1 %s: code word %x (RAM %x), memif ch4..7 width %x %x %x %x\n", when, (int)MEM(T4_F1_W),
           romremap_ram(T4_F1_W) ? (int)*(uint32_t *)romremap_ram(T4_F1_W) : -1, (int)MEM(T4_F1_MW(4)), (int)MEM(T4_F1_MW(5)),
           (int)MEM(T4_F1_MW(6)), (int)MEM(T4_F1_MW(7)));
}

/* v5.80: Wide letterbox words back to Canon's, exactly the reverse of the apply order (values only: safe in any state;
 * called first in t4_restore_all, which then restores everything else as before) */
static void t4_wl_restore(void)
{
    t4_f2_on = 0;                           /* v5.83: no more F2 calls (Canon re-registers its own windows at the LV start) */
    if (t4_p1_on) t4_p1_set(0);             /* v5.85 */
    if (t4_f1_on) t4_f1_set(0);             /* v5.82: the code word first */
    for (int i = T4_NWLPY - 1; i >= 0; i--)
        if (t4s_wlpy[i] && *t4s_wlpy[i] != t4_wlpy[i].old) { *t4s_wlpy[i] = t4_wlpy[i].old; romremap_flush(t4s_wlpy[i], 4); }
    for (int i = T4_NWNPY - 1; i >= 0; i--)
        if (t4s_wnpy[i] && *t4s_wnpy[i] != t4_wnpy[i].old) { *t4s_wnpy[i] = t4_wnpy[i].old; romremap_flush(t4s_wnpy[i], 4); }
    if (t4_wl < 5) return;
    if (t4s_pk && (t4s_pk[0] == T4_WL_K || (T4_WLN(t4_wl) && t4s_pk[0] == T4_WF_K))) { t4s_pk[0] = 0; romremap_flush(t4s_pk, 8); }
    if (t4s_vout[0]) { t4s_vout[0][0] = 4; romremap_flush(t4s_vout[0], 68); }
    if (t4s_var[0]) { t4s_var[0][5] = t4s_var[0][9] = 3848; romremap_flush(t4s_var[0], 44); t4s_var[0][3] = 272; romremap_flush(t4s_var[0], 44); }
    if (T4_WLN(t4_wl))
        for (int i = T4_NWN - 1; i >= 0; i--)
        {
            uint32_t *w = t4s_wf[t4_wntab[i].i];
            if (w) { *w = t4_wftab[t4_wntab[i].i].old; romremap_flush(w, 4); }
        }
    else
        for (int i = T4_NWL - 1; i >= 0; i--)
        {
            uint32_t *w = t4s_wf[t4_wltab[i].i];
            if (w) { *w = t4_wftab[t4_wltab[i].i].old; romremap_flush(w, 4); }
        }
}

static void t4_restore_all(void)
{
    /* v5.119: the fast line first: its D041224C goes back to this height's value, then the height words to Canon's */
    if (t4_fast && fro_restore()) t4_log("  fast readout: restore differs (see FASTRO.TXT)\n");
    /* v5.74 3:2 screen test: display H, screen y, then the resizer rows before its ratio (reverse apply order). Old
     * values only, so this is safe whatever stage ran. The display record is live: it goes back first. */
    t4_os_early = 0;                            /* v5.82 */
    if (t4_os_p0 && MEM(T4_OS_PTR) == T4_OS_OURS) { MEM(T4_OS_PTR) = t4_os_p0; romremap_flush((void *)T4_OS_PTR, 4); vram_params_set_dirty(); }   /* v5.75 */
    t4_wl_restore();                            /* v5.80 */
    for (int i = T4_NOS - 1; i >= 0; i--)
        if (t4s_os[i] && *t4s_os[i] != t4_ostab[i].old) { *t4s_os[i] = t4_ostab[i].old; romremap_flush(t4s_os[i], 4); }
    for (int i = T4_NEV - 1; i >= 0; i--)       /* v5.94 EVF S1: rows first, Num before Den (1 / 18 between) */
        if (t4s_ev[i] && *t4s_ev[i] != t4_evtab[i].old) { *t4s_ev[i] = t4_evtab[i].old; romremap_flush(t4s_ev[i], 4); }
    t4_evs1 = 0;
    for (int i = T4_NEH - 1; i >= 0; i--)       /* v5.95 EVF Fit H: 2^21 / Num, Num, Den (1 / 480 between), ..., widths */
        if (t4s_eh[i] && *t4s_eh[i] != t4_ehtab[i].old) { *t4s_eh[i] = t4_ehtab[i].old; romremap_flush(t4s_eh[i], 4); }
    t4_evsh = 0;
    /* v5.72 Open gate view test: the Viton row goes back before the cut rows (row 183 needs the 2526-row cut) */
    if (t4_og >= 2 && t4s_vout[0]) { t4s_vout[0][1] = 3; romremap_flush(t4s_vout[0], 68); }
    /* v5.13: the cut size first (it sizes the raw buffer write) */
    if (t4s_var[0]) { t4s_var[0][5] = t4s_var[0][9] = 3848; t4s_var[0][6] = t4s_var[0][10] = 2166; romremap_flush(t4s_var[0], 44); }
    if (t4_og >= 2)                             /* v5.72: its words in reverse apply order (Y divisions before NumV before DenV) */
        for (int i = T4_NOG - 1; i >= 0; i--)
        {
            uint32_t *w = t4s_wf[t4_ogtab[i].i];
            if (w) { *w = t4_wftab[t4_ogtab[i].i].old; romremap_flush(w, 4); }
        }
    t4s_rec_ram[1] = t4s_orec_h; romremap_flush(&t4s_rec_ram[1], 4);
    t4_put(&t4s_full[t4s_i69f], t4s_o69f); t4_put(&t4s_full[t4s_i97f], t4s_o97f); t4_put(&t4s_lvt[t4s_i69t], t4s_o69t);
    if (t4s_i68f >= 0) { t4_put(&t4s_full[t4s_i68f], t4s_o68f); t4_put(&t4s_lvt[t4s_i68t], t4s_o68t); }
    uint16_t *gc = (uint16_t *)((uint32_t)&t4s_geo[1] & ~0x40000000);
    *gc = T4_H; romremap_flush(gc, 2);
    for (int k = 0; k < 4; k++)
    {
        uint16_t *rc2 = (uint16_t *)((uint32_t)&t4s_rod[t4s_rod_slots[k]] & ~0x40000000);
        *rc2 = 1110; romremap_flush(rc2, 2);
    }
    for (unsigned k = 0; k < T4_NENG; k++)
        t4_put((volatile uint32_t *)(t4s_base + (t4_eng[k].a - T4_FROM)), t4_eng[k].v);
    if (T4_DCOLS || T4_DHD)
    {
        for (unsigned k = 0; k < T4_NWENG; k++)
            t4_put((volatile uint32_t *)(t4s_base + (t4_weng[k].a - T4_FROM)), t4_weng[k].v);
        t4s_rec_ram[0] = T4_W; romremap_flush(&t4s_rec_ram[0], 4);
        uint16_t *gw = (uint16_t *)((uint32_t)&t4s_geo[0] & ~0x40000000);
        *gw = T4_W; romremap_flush(gw, 2);
        t4_put(&t4s_full[t4s_i74f], t4s_o74f); t4_put(&t4s_full[t4s_i75f], t4s_o75f);
        t4_put(&t4s_lvt[t4s_i74t], t4s_o74t); t4_put(&t4s_lvt[t4s_i75t], t4s_o75t);
        t4_put(&t4s_full[t4s_i60f], t4s_o60f);
        if (t4_r76 >= 0) { t4_put(&t4s_full[t4s_i76f], t4s_o76f); t4_put(&t4s_lvt[t4s_i76t], t4s_o76t); }
    }
    if (t4_r76 >= 0 && !(T4_DCOLS || T4_DHD) && t4s_i76f >= 0) { t4_put(&t4s_full[t4s_i76f], t4s_o76f); t4_put(&t4s_lvt[t4s_i76t], t4s_o76t); }
    if (T4_DHD)
    {
        t4_put((volatile uint32_t *)(t4s_base + (T4_TG98 - T4_FROM)), 0x5a3);
        t4_put((volatile uint32_t *)(t4s_base + (T4_TG9C - T4_FROM)), 0x5a3);
        t4_put(&t4s_full[t4s_i51f], t4s_o51f);
        t4_sdw(0x820, 1444); t4_sdw(0, 1444); t4_sdw(0x618, 1409); t4_sdw(0xa28, 842);
        t4_put((volatile uint32_t *)T4_AELINE, 28880);
    }
    for (int k = 0; k < T4_NYUV; k++)
    {
        volatile uint32_t *e = (volatile uint32_t *)(T4_YUV + k * 0x20);
        t4_put(&e[1], T4_H);
        t4_put(&e[5], 58);
    }
    for (int k = 0; k < 2; k++)
        if (t4s_var[k])
        {
            t4s_var[k][0] = T4_W; t4s_var[k][1] = T4_H; t4s_var[k][3] = 272; t4s_var[k][4] = 47;
            t4s_var[k][5] = t4s_var[k][9] = 3848; t4s_var[k][6] = t4s_var[k][10] = 2166;
            romremap_flush(t4s_var[k], 44);
            if (t4s_vout[k]) { t4s_vout[k][0] = 4; t4s_vout[k][1] = 3; t4s_vout[k][2] = 3840; t4s_vout[k][12] = 3840 / t4s_vout[k][5]; romremap_flush(t4s_vout[k], 68); }
        }
    for (int i = T4_NWF - 1; i >= 0; i--)      /* v5.13: MvDev entry, develop record, PostDev entry back to Canon's */
        if (t4s_wf[i]) { *t4s_wf[i] = t4_wftab[i].old; romremap_flush(t4s_wf[i], 4); }
    if (t4s_pk) { t4s_pk[0] = 0; t4s_pk[1] = 0; romremap_flush(t4s_pk, 8); }
}

/* v5.72 Open gate view test: the words as cpu1 sees them, one per touched page plus both k words. A stale first probe
 * is normal (v5.68): up to 2 more tries 20 ms apart while still in magnify, writing the set again if cpu0's own view
 * lost a word. 0 = every word as planned on both cores. */
static int t4_og_c1(void)
{
    /* v5.74: + the resizer Den; v5.75: + Canon's display pointer and our copy's screen y (P1 / S2) */
    const int os = (t4_os >= 2 && t4_og == 3) ? t4_os : 0;
    const int dp = (os == 2 || os == 4) && t4_os_p0;
    const uint32_t a[8] = { T4_PK, T4_PK + 4, 0xE11D41D0, 0xE1239CF0, 0xE12250D0, 0xE0F65BAC, T4_OS_PTR, T4_OS_OURS + 0x3C };
    const uint32_t want[8] = { (t4_og == 1 || t4_og == 4) ? T4_OG_K : 0, t4_og >= 3 ? T4_OG_K : 0,
                               t4_og >= 2 ? 2519 : 2159, t4_og >= 2 ? 2520 : 2160, t4_og >= 2 ? T4_OG_CH : 2166,
                               t4_os_val(0, os), dp ? T4_OS_OURS : t4_os_p0, t4_os_val(5, os) };
    int bad = 0;
    for (int i = 0; i < (dp ? 8 : os ? 6 : 5); i++)
    {
        int c = -1, n = 0, rc = 0, k = 0; uint32_t v = 0;
        for (k = 0; k < 3; k++)
        {
            rc = romremap_cpu1(a[i], &c, &v, &n);
            if (rc || (v == want[i] && MEM(a[i]) == want[i]) || MEM(T4_STATE + 0xc) != 13) break;
            if (MEM(a[i]) != want[i]) t4_apply_all();
            msleep(20);
        }
        int b = rc || v != want[i] || MEM(a[i]) != want[i];
        t4_log("  OG cpu1 %x: cpu0 %x cpu1 %x want %x rc %x tries %d %s\n", (int)a[i], (int)MEM(a[i]), (int)v, (int)want[i], rc, k + 1, b ? "MISMATCH" : "ok");
        bad |= b;
    }
    return bad;
}

/* v5.80 Wide letterbox: one word per touched page (+ both display words in S3) as cpu1 sees them, as t4_og_c1 */
static int t4_wl_c1(void)
{
    const int s3 = T4_WLLB(t4_wl) && t4_os_wl && t4_os_p0, dw = t4_wl_dw(t4_wl);
    const uint32_t a[8] = { T4_PK, 0xE11D41CC, 0xE1239CEC, t4_va[0] + 20, t4_va[0] + 12, 0xE0F65BAC, T4_OS_PTR, T4_OS_OURS + 0x3C };
    const uint32_t want[8] = { t4_wl >= 6 ? t4_wl_k(t4_wl) : 0, dw - 1, dw, t4_wl_cw(t4_wl), t4_wl_sx(t4_wl),
                               t4_wl == 7 ? 135 : T4_WLN(t4_wl) ? 4 : 15, T4_OS_OURS, (682 - t4_wl_ph(t4_wl)) / 2 };
    int bad = 0;
    for (int i = 0; i < (s3 ? 8 : 6); i++)
    {
        int c = -1, n = 0, rc = 0, k = 0; uint32_t v = 0;
        for (k = 0; k < 3; k++)
        {
            rc = romremap_cpu1(a[i], &c, &v, &n);
            if (rc || (v == want[i] && MEM(a[i]) == want[i]) || MEM(T4_STATE + 0xc) != 13) break;
            if (MEM(a[i]) != want[i]) t4_apply_all();
            msleep(20);
        }
        int b = rc || v != want[i] || MEM(a[i]) != want[i];
        t4_log("  WL cpu1 %x: cpu0 %x cpu1 %x want %x rc %x tries %d %s\n", (int)a[i], (int)MEM(a[i]), (int)v, (int)want[i], rc, k + 1, b ? "MISMATCH" : "ok");
        bad |= b;
    }
    return bad;
}

static int t4_nocancel;                 /* v4.75: hold: the ML menu must not end the wait */
static int t4_auto = 1;                 /* v4.77: 1 ML requests magnify in/out itself (v4.88: always; 0 = manual, R_TESTS menu) */
static volatile int t4_end_req;         /* v4.77: menu "End taller 4K" while holding */
/* v4.79 persistent mode (Debug > Taller 4K mode, kept in magic.cfg): a watcher switches 4K 23.98p movie LV to the
 * taller frame by itself and back before anything that could rebuild 4K at another size or rate. */
CONFIG_INT("t4.mode", t4_pmode, 0);       /* 0 OFF, 1 +200 (4256x2414, 16:9 in post), 2 +480 (4256x2694), 3 wide 4480x2214 (v5.03), 4 wide +264 rows 4480x2478 (v5.05),
                                           * 5 open gate 3:2 = mode 2's frame, recorder crops 3840x2560 (v5.70, riz) */
static int t4_persist_run;              /* the running t4_task was started by the watcher */
static int t4_pmode_run;
int tall4k_open_gate(void) { return t4_holding && t4_pmode_run == 5; }   /* v5.70: rectest_r.c records the 3840x2560 crop */
int tall4k_held_mode(void) { return t4_holding ? t4_pmode_run : 0; }     /* v5.107: rectest_r.c readout figure (mode held now) */
static int t4_wlv_run;                  /* v5.06 */                /* the mode value the running switch was started for */
/* v5.18: the recorded picture (MLV active area) of the running 4K frame height, for messages: same names as the menu */
static const char *t4_picname(void)
{
    switch (t4_pmode_run)
    {
        case 1: return "4K 16:9 4104x2312";
        case 2: return "4K Tall 4104x2648";
        case 3: return "4K Wide 4320x2168";
        case 4: return "4K Wide 16:9 4320x2430";
        case 5: return "4K Open gate 3840x2560";   /* v5.70: Tall frame, recorder crop */
    }
    return "4K height";
}
static int t4_dump = 1;                 /* row dump after the switch (test entries only) */
static volatile int t4_key_pend;        /* key held back until normal 4K is back, then re-sent */
static volatile int t4_soon;            /* v4.86: the watcher is counting down to a switch (REC held back) */
static int t4_gm0;                      /* Canon GUI mode when the hold started (v4.79: idle value unverified) */
static volatile int t4_suspend;
static int t4_c1retry;                  /* v5.08: one automatic retry after a cpu1 check failure */         /* watcher: stop auto switching until the mode is changed (after a failure) */
#define T4_PND "ML/SETTINGS/TALL4K.PND"  /* crash marker: exists only while a switch is in progress */
static void t4_marker(int on)
{
    if (on) { FILE *f = FIO_CreateFile(T4_PND); if (f) { FIO_WriteFile(f, "t4", 2); FIO_CloseFile(f); } }
    else FIO_RemoveFile(T4_PND);
    if (t4_fast) fro_marker(on);            /* v5.119: a freeze with the fast line also turns Fast readout OFF at boot */
}
/* v4.78: on the R PROP_LV_DISPSIZE is 8 bytes (camera v4.77: ML's length check asserted "correct:8 called:4" and
 * nothing was sent). Canon's LVGMT handler (FUN_e04b46b4, case 0x80050015) takes word 0 = zoom and stores word 1 at
 * its +0x504, passing both to FUN_e02cd6e6; word 1's meaning is unknown, so keep Canon's current value. */
static volatile uint32_t t4_dz[2], t4_dz_len, t4_dz_n;
PROP_HANDLER(PROP_LV_DISPSIZE)
{
    t4_dz_len = len;
    t4_dz[0] = buf[0];
    t4_dz[1] = len >= 8 ? buf[1] : 0;
    t4_dz_n++;
}
static void t4_zoom(int z)
{
    uint32_t v[2] = { (uint32_t)z, t4_dz[1] };
    t4_log("  zoom request %d (current %x/%x, len %d, seen %d; mode %d)\n", z, (int)t4_dz[0], (int)t4_dz[1],
           (int)t4_dz_len, (int)t4_dz_n, (int)MEM(T4_STATE + 0xc));
    if (t4_dz_len != 8 || !t4_dz_n) { t4_log("  zoom: property not seen as 8 bytes: not sent\n"); return; }
    if (t4_persist_run && z != 1) t4_marker(1);     /* v4.79: a switch starts (apply or end) */
    prop_request_change(PROP_LV_DISPSIZE, v, 8);
}
/* v5.11: why Canon didn't magnify. LVGMT's gate FUN_e04b1096 (decompiled 2026-11-22) refuses or defers a zoom request
 * while: continuous shooting, recording, FE lock, flicker detection, LVGMT state 5 (mode change), the AF state object
 * not idle (FUN_e02ee258() != 0, log "Magnify Save (AfSeq)") or a DTS flag +0x520 == 0 ("Magnify Save (AutoK)").
 * Camera v5.09 / v5.10: the property went to 5 but m_SensorMode stayed 12 for 22 s, five switches in a row. Both
 * getters are read-only (a state-object read; a table pointer). */
extern int is_continuous_af(void);
static char t4_nomag[56];
static void t4_nomag_why(void)
{
    int afseq = ((int (*)(void))0xE02EE259)();
    uint32_t d = ((uint32_t (*)(void))0xE04FFF9B)();
    int dok = !(d & 3) && ((d >= 0x1000 && d < 0x40000000) || (d >= 0x40001000 && d < 0x7f000000) || (d >= 0xE0000000 && d < 0xE2000000));
    int autok = dok ? (int)MEM(d + 0x520) : -1;
    int servo = is_continuous_af();
    t4_log("  no magnify: Canon AF state busy %d, AutoK flag %d (table %x), Movie Servo AF %d, dispsize prop %d, GUI mode %d\n",
           afseq, autok, (int)d, servo, (int)t4_dz[0], (int)CURRENT_GUI_MODE);
    /* v5.12: camera v5.11 (2 runs): AF idle, AutoK 1, servo off, and the phone photo shows neither Canon's AF frame nor
     * its magnify icon (both present in the working runs' photos): suspect AF method Face+Tracking. Values unverified
     * on the R, logged to learn them. Short texts: the v5.11 message ran off the screen and wrapped over itself. */
    t4_log("  no magnify: af_mode %x, lv_af_system %x\n", (int)af_mode, (int)lv_af_system);
    snprintf(t4_nomag, sizeof(t4_nomag), "%s", afseq ? (servo ? "Movie Servo AF is on" : "Canon AF is busy")
             : autok == 0 ? "Canon blocks zoom (AutoK)" : "Canon refused zoom");
}
/* v5.119 fastro_r.c (Fast readout in normal 4K) drives the same magnify detour */
int tall4k_zoom(int z)
{
    if (t4_dz_len != 8 || !t4_dz_n) return -1;
    uint32_t v[2] = { (uint32_t)z, t4_dz[1] };
    prop_request_change(PROP_LV_DISPSIZE, v, 8);
    return 0;
}
const char *tall4k_nomag(void) { t4_nomag_why(); return t4_nomag; }
int tall4k_fast_held(void) { return t4_holding && t4_fast; }
int tall4k_busy(void) { return t4_running; }
static volatile int t4_tapunsafe;       /* v5.121: an ending left the path tall with the tap stopped (power-cycle advised) */
int tall4k_tap_unsafe(void) { return t4_tapunsafe; }
int tall4k_switching(void) { return t4_running && !t4_holding; }   /* v5.121 zebra.c: overlays pause during a switch */
/* v5.79 Wide view test: read-only log and dump (see t4_wlt) */
extern int rawrec_running(void);
#define T4_WL_RAW   0x658A0000u         /* MEMNAVI 0x10012 (uncached alias): the 12-bit cut, w * 12 / 8 B per row */
#define T4_WL_YUV   0x60000000u         /* MEMNAVI 0x10000 YUV slot 0 (uncached alias), 0x1540000 B */
#define T4_WL_FA    0x7CAFCu            /* Vram.c FrameAddress struct (lv-survey stage 2): +0xC8.. MEM1, 0x10012, Viton */
static void t4_wl_log(const char *when)
{
    if (t4_f1_run || t4_f2_run) t4_f1_log(when);   /* v5.82; v5.83 F2 */
    if (t4_p1_run) t4_p1_log(when);         /* v5.85 */
    if (t4_wl_dflt_run || (t4_wlt_run == 8 && !t4_wlt)) { t4_wf_log(when); t4_os_log(when); return; }   /* v5.82: default: no register reads */
    t4_log("WL %s: reading LTKIDS / Opti registers\n", when);   /* breadcrumb: a hang on the reads leaves this line */
    uint32_t l0 = MEM(0xD041E088), l1 = MEM(0xD041E094), l2 = MEM(0xD041E09C), l3 = MEM(0xD041E0A8);
    t4_log("WL %s: LTKIDS 088 %x 094 %x 09C %x 0A8 %x; Opti 348 %x 34C %x 350 %x 354 %x\n", when, (int)l0, (int)l1, (int)l2,
           (int)l3, (int)MEM(0xD0450348), (int)MEM(0xD045034C), (int)MEM(0xD0450350), (int)MEM(0xD0450354));
    t4_log("WL %s: valid x %d / twin %d, in_w %d, y %d, cut %d %d, Viton %d %d; MEM1 %dx%d; FA %x %x %x %x\n", when,
           (int)MEM(t4_va[0] + 12), (int)MEM(t4_va[1] + 12), (int)MEM(t4_va[0]), (int)MEM(t4_va[0] + 16), (int)MEM(t4_va[0] + 20),
           (int)MEM(t4_va[0] + 24), (int)MEM(t4_vo[0]), (int)MEM(t4_vo[0] + 4), (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14),
           (int)MEM(T4_WL_FA + 0xC8), (int)MEM(T4_WL_FA + 0xCC), (int)MEM(T4_WL_FA + 0xD0), (int)MEM(T4_WL_FA + 0xD4));
    t4_wf_log(when);
    t4_os_log(when);
}
static int t4_wl_copy(FILE *f, uint8_t *buf, uint32_t src, int bytes)
{
    /* aligned word reads only (VRAM window, uncached RAM), 64 KB at a time through a fio buffer */
    int done = 0;
    while (done < bytes)
    {
        int n = MIN(bytes - done, 0x10000);
        volatile uint32_t *sp = (volatile uint32_t *)(src + done);
        uint32_t *d = (uint32_t *)buf;
        for (int i = 0; i < n / 4; i++) d[i] = sp[i];
        if (FIO_WriteFile(f, buf, n) != n) break;
        done += n;
    }
    return done;
}
static void t4_wl_dump(void)
{
    uint32_t pan = DV_VRAM_PANEL;
    int pok = pan >= 0x1000 && !(pan & 3);
    int cw = (int)MEM(t4_va[0] + 20), rawp = cw * 12 / 8, m1p = (int)T4_PITCHN;
    const uint32_t sec[4][5] = {            /* kind, source, rows, pitch, first row */
        { 1, T4_MEM1 + 1000 * m1p, 64, m1p, 1000 },
        { 2, T4_WL_RAW + 953 * rawp, 64, rawp, 953 },
        { 3, T4_WL_YUV + 0x800000, 16, 0x20000, 0 },
        { 4, pan, pok ? 682 : 0, 2048, 0 },
    };
    if (cw < 3000 || cw > 4400 || (rawp & 3)) { t4_log("WL dump: cut w %d unexpected, not saved\n", cw); return; }
    uint8_t *buf = fio_malloc(0x10000);
    char fn[32]; uint32_t fsz = 0;
    for (int k = 0; k < 100; k++)       /* v5.80: next free name (v5.79's per-boot counter overwrote a dry run's dumps) */
    {
        snprintf(fn, sizeof(fn), "ML/LOGS/WL%d_%02d.BIN", (t4_f1_run || t4_f2_run) ? t4_wlt_sel : t4_wl, (t4_wl_n + k) % 100);
        if (FIO_GetFileSize(fn, &fsz) != 0) { t4_wl_n += k + 1; break; }
    }
    FILE *f = buf ? FIO_CreateFile(fn) : 0;
    if (!f) { t4_log("WL dump: no buffer or file\n"); if (buf) fio_free(buf); return; }
    uint32_t h[64] = { 0x31444C57 /* "WLD1" */, 1, (t4_f1_run || t4_f2_run) ? t4_wlt_sel : t4_wl, t4_pmode_run, T4_WN, T4_H + T4_DROWS, MEM(t4_va[0] + 12),
                       MEM(t4_va[0] + 16), cw, MEM(t4_va[0] + 24), MEM(t4_va[0]), DV_DISP_TYPE, get_ms_clock(),
                       MEM(T4_PATH + 0x10), MEM(T4_PATH + 0x14), (uint32_t)t4_r76 };
    for (int i = 0; i < 4; i++) for (int j = 0; j < 5; j++) h[16 + 5 * i + j] = sec[i][j];
    h[36] = MEM(T4_WL_FA + 0xC8); h[37] = MEM(T4_WL_FA + 0xCC); h[38] = MEM(T4_WL_FA + 0xD0); h[39] = MEM(T4_WL_FA + 0xD4);
    h[40] = MEM(0xD041E088); h[41] = MEM(0xD041E094); h[42] = MEM(0xD041E09C); h[43] = MEM(0xD041E0A8);
    h[44] = MEM(0xD0450348); h[45] = MEM(0xD0450350); h[46] = MEM(t4_va[1] + 12);
    h[47] = MEM(T4_F1_MW(4)); h[48] = MEM(T4_F1_MW(5)); h[49] = MEM(T4_F1_MW(6)); h[50] = MEM(T4_F1_MW(7)); h[51] = MEM(T4_F1_W);   /* v5.82 */
    int tot = FIO_WriteFile(f, h, sizeof(h)) == sizeof(h) ? (int)sizeof(h) : 0;
    uint32_t t0 = get_ms_clock();
    for (int i = 0; i < 4 && tot; i++) tot += t4_wl_copy(f, buf, sec[i][1], (int)(sec[i][2] * sec[i][3]));
    FIO_CloseFile(f);
    fio_free(buf);
    t4_log("WL dump %s: %d B in %d ms (MEM1 %x pitch %d, raw %x pitch %d, YUV %x, panel %x%s)\n", fn, tot,
           (int)(get_ms_clock() - t0), (int)sec[0][1], m1p, (int)sec[1][1], rawp, (int)sec[2][1], (int)pan, pok ? "" : " NOT read");
    if (t4_f1_run || t4_f2_run) NotifyBox(8000, "Wide test %s: dump saved, memif %x", t4_wl_name(t4_wl), (int)MEM(T4_F1_MW(4)));   /* v5.82 */
    else NotifyBox(5000, "Wide test %s: dump saved (%d KB)", t4_wl_name(t4_wl), tot / 1024);
}

extern int rawrec_on(void);             /* v5.23: the frame height only applies while Movie > RAW video (R) is ON */
static int t4_cycle(int timeout_ms, int *narrowed, int *reflex14)
{
    int seen13 = 0, rq5 = 0, rq1 = 0, ending = 0, dlg_warned = 0, mchg = 0, afn = 0, oslog = 0, osrp = 0, wldone = 0;
    uint32_t afsig = 0, aft = 0;            /* v5.16 AF log while held */
    uint32_t t0 = get_ms_clock(), t13 = 0, trq = 0, tstop = 0;
    while (get_ms_clock() - t0 < (uint32_t)timeout_ms)
    {
        if (gui_menu_shown() && !t4_nocancel) return 1;
        /* v4.77 auto magnify: in, wait until this cycle's apply/restore has run, then out. While holding, only
         * after "End taller 4K". A request that changes nothing is retried once after 3 s, then given up. */
        if (t4_persist_run && t4_holding && !ending)
        {
            /* v4.86: decided when the menu closes, so a value cycled through and back (SET pressed on the entry to
             * "confirm") keeps the frame; v4.85 ended it on the first change and the next clip came out normal 4K */
            int ch = t4_pmode != t4_pmode_run || t4_preview != t4_preview_run || t4_wlv != t4_wlv_run || t4_view != t4_view_run || t4_aft != t4_aft_run
                     || (T4_OGM(t4_pmode_run) && t4_ogv_eff() != t4_ogv_run)   /* v5.72; v5.77 effective; v5.78 Tall */
                     || (T4_OGM(t4_pmode_run) && t4_ogs_eff() != t4_ogs_run)   /* v5.74 */
                     || (T4_OGM(t4_pmode_run) && t4_evft != t4_evft_run)       /* v5.93 */
                     || t4_wlt_eff() != t4_wlt_sel                             /* v5.79; v5.82 sel */
                     || (t4_fast_want() != t4_fast_req && !rawrec_running())   /* v5.119: Fast readout / lens MF changed (after REC) */
                     || !rawrec_on();   /* v5.23: RAW video switched OFF ends it too (at menu close) */   /* v4.89: a preview change re-applies too; v5.10: zoom proof */
            if (ch != mchg)
            {
                mchg = ch;
                t4_log(ch ? "  height %d / preview %d changed while held (ends when the menu closes)\n" : "  height %d / preview %d back: stays on\n", t4_pmode, t4_preview);
            }
            if (mchg && !gui_menu_shown())
            {
                ending = 1;
                t4_log("  menu closed: ending for height %d / preview %d\n", t4_pmode, t4_preview);
                NotifyBox(3000, "4K height changed: normal 4K first...");
            }
        }
        if (t4_end_req) ending = 1;                 /* kept after t4_end_req is cleared at magnify */
        if (t4_holding && !seen13 && t4_os_repoint() && osrp++ < 20)   /* v5.76: Canon re-fetched the display blob while held */
            t4_log("  OGS: Canon's display pointer back at +%d ms: ours set again (%d)\n", (int)(get_ms_clock() - t0), osrp);
        if (t4_holding && t4_os && !seen13 && !oslog && get_ms_clock() - t0 > 2000) { oslog = 1; t4_os_log("held 2 s"); }   /* v5.74 */
        if (t4_holding && !seen13) t4_f2_check(t0);   /* v5.83: Canon re-registered a window while held */
        if (t4_holding && !seen13) t4_ev_tick(); else t4_ev_end();   /* v5.93 EVF L0 switch log (research) */
        if (t4_holding && t4_wl && !t4_wl_dflt_run && !seen13 && !wldone && get_ms_clock() - t0 > 3000 && !gui_menu_shown() && lv_dispsize == 1)
        {   /* v5.79 Wide view test: once per switch, never while recording */
            wldone = 1;
            if (rawrec_running() || RECORDING) t4_log("WL held 3 s: recording, no dump\n");
            else { t4_wl_log("held 3 s"); t4_wl_dump(); }
        }
        if (t4_holding && !seen13)
        {   /* v5.16: AF readout words on change while held (AF-ON moves cmosStart), at most every 100 ms, 60 lines */
            uint32_t sg = t4_af_sig();
            if (sg != afsig && afn < 60 && get_ms_clock() - aft >= 100) { afsig = sg; aft = get_ms_clock() | 1; afn++; t4_af_log("held"); }
        }
        if (t4_holding && !seen13)
        {
            /* v4.79: LV stopped or another sensor mode (photo LV, FHD): the 4K path is not running, so Canon's
             * values can go back at once (the rule is only: never under a running 4K path) */
            int mm = MEM(T4_STATE + 0xc);
            if (!lv || (mm != 12 && mm != 13))
            {
                if (!tstop) tstop = get_ms_clock();
                else if (get_ms_clock() - tstop > 300)
                {
                    if (t4_pend_all && t4_restore_fn) { t4_restore_fn(); t4_pend_all = 0; }
                    t4_holding = 0;
                    t4_log("  4K path stopped while held (lv %d, mode %d): Canon's values restored\n", lv, mm);
                    return 3;
                }
            }
            else tstop = 0;
            /* a Canon dialog opened anyway (e.g. touch Q): try to end via magnify, log what happens */
            if (CURRENT_GUI_MODE != t4_gm0 && !gui_menu_shown() && !dlg_warned)
            {
                dlg_warned = 1;
                t4_log("  Canon dialog %d opened while held: ending taller 4K\n", (int)CURRENT_GUI_MODE);
                NotifyBox(5000, "4K height: Canon screen opened, ending");
                ending = 1;
            }
        }
        int autonow = ending || (t4_auto && !t4_holding);
        if (autonow && !seen13 && (!rq5 || (rq5 == 1 && get_ms_clock() - trq > 3000)) && !gui_menu_shown())
        { rq5++; trq = get_ms_clock(); t4_zoom(5); }
        if (autonow && !seen13 && rq5 >= 2 && get_ms_clock() - trq > 2500 && !t4_holding && t4_pend_apply)
        {
            /* v5.11: two requests, ~5.5 s, no magnify: give up with Canon's reason instead of waiting 30 s (v5.09 /
             * v5.10: the user powered off mid-wait, which left the crash marker). Nothing was applied yet. */
            t4_nomag_why();
            if (t4_dz[0] != 1) { uint32_t v[2] = { 1, t4_dz[1] }; prop_request_change(PROP_LV_DISPSIZE, v, 8); t4_log("  dispsize back to 1 requested\n"); }
            return 2;
        }
        if (autonow && seen13 && !rq1 && MEM(T4_STATE + 0xc) == 13 && !t4_pend_apply && !t4_pend_all && !t4_pend_lv
            && get_ms_clock() - t13 > 700)
        { rq1 = 1; t4_zoom(1); }
        if (t4_reflex(narrowed, reflex14))
            t4_log("  +%d ms reflex: mode %d, +18 %d, f2 %d, m1 %dx%d\n", (int)(get_ms_clock() - t0),
                   (int)MEM(T4_STATE + 0xc), (int)MEM(T4_PATH + 0x18), (int)MEM(T4_PATH + 0x6c),
                   (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14));
        int m = MEM(T4_STATE + 0xc);
        if (m == 13) { if (!seen13) { t13 = get_ms_clock(); t4_log("  magnify seen at +%d ms (lv_dispsize %d)\n", (int)(t13 - t0), lv_dispsize); } seen13 = 1; t4_holding = 0; t4_end_req = 0; }
        if (!seen13 && t4_pend_apply)
        {
            static uint32_t hb;
            if (get_ms_clock() - hb >= 1000) { hb = get_ms_clock(); t4_log("  waiting for magnify: +%d ms, mode %d\n", (int)(hb - t0), m); }
        }
        if (m == 13 && t4_pend_apply)
        {
            /* v4.72 (camera v4.71 froze at +560 before magnify, with every value already patched under the running
             * normal 4K path): apply everything only while magnify is active, then check cpu1 sees the record */
            msleep(200);
            if (MEM(T4_STATE + 0xc) != 13) { t4_log("  magnify left within 200 ms: not applied\n"); t4_pend_apply = 0; continue; }
            t4_apply_all();
            t4_applied = 1; t4_pend_apply = 0;
            t4_os_early = t4_os == 2 || t4_os == 4 || t4_os_wl; t4_os_early_n = 0; t4_os_early_ms = 0;   /* v5.82 */
            if (t4_wl && t4_f1_run) t4_f1_set(1);   /* v5.82 research F1 */
            if (t4_wl && t4_p1_run) t4_p1_set(1);   /* v5.85 research P1 */
            if (t4_wl && t4_f2_run) { t4_f2_on = 1; t4_f2_n = 0; t4_f2_ms = 0; }   /* v5.83: calls start after the magnify exit */
            uint32_t h0 = t4s_rec_ram[1], hrom0 = MEM(T4_REC + 4);   /* v5.08: record right after the apply */
            int c1 = -1, calls = 0; uint32_t v1 = 0;
            int r1 = romremap_cpu1(T4_REC + 4, &c1, &v1, &calls);
            /* v5.08: the probe result gets its own line (the long line below is cut at 200 chars, so the v5.06/v5.07
             * refusals had no rc / cpu / h in the log) */
            t4_log("  cpu1 probe (op %d): rc %x cpu %d calls %d h %d (want %d); record after apply RAM %d / ROM view %d, now RAM %d / ROM %d\n",
                   romremap_probe_op, r1, c1, calls, (int)v1, T4_H + T4_DROWS, (int)h0, (int)hrom0, (int)t4s_rec_ram[1], (int)MEM(T4_REC + 4));
            /* v5.68: camera v5.67: cpu0's RAM record word itself was back at Canon's value around a failed probe (write
             * lost, see romremap_r.c). Up to 2 more tries while still in magnify: write everything again if the word was
             * lost (all writes are plain stores of fixed values), then probe again. Logged per try. */
            for (int k = 1; k <= 2 && !r1 && v1 != (uint32_t)(T4_H + T4_DROWS) && MEM(T4_STATE + 0xc) == 13; k++)
            {
                uint32_t hr = t4s_rec_ram[1];
                int lost = hr != (uint32_t)(T4_H + T4_DROWS);
                if (lost) t4_apply_all();
                msleep(20);
                r1 = romremap_cpu1(T4_REC + 4, &c1, &v1, &calls);
                t4_log("  cpu1 re-probe %d: RAM was %d (%s), cpu1 h %d (rc %x), now RAM %d\n", k, (int)hr,
                       lost ? "write lost: applied again" : "kept", (int)v1, r1, (int)t4s_rec_ram[1]);
            }
            if (T4_DCOLS || T4_DHD)
                t4_log("  D0510: B30 %d B34 %d 800 %d 820 %d; D0411158 %x D0411188 %x; 0x60 %x 0x51 %x; TG %x\n",
                       (int)MEM(t4s_base + (0xE1C684B4 - T4_FROM)), (int)MEM(t4s_base + (0xE1C684BC - T4_FROM)),
                       (int)MEM(t4s_base + (0xE1C67A64 - T4_FROM)), (int)MEM(t4s_base + (0xE1C67A84 - T4_FROM)),
                       (int)MEM(t4s_base + (0xE1C689A4 - T4_FROM)), (int)MEM(t4s_base + (0xE1C689AC - T4_FROM)),
                       (int)t4s_full[t4s_i60f], (int)(t4s_i51f >= 0 ? t4s_full[t4s_i51f] : 0),
                       (int)MEM(t4s_base + (T4_TG98 - T4_FROM)));
            t4_log("  magnify active: applied +%d rows; record %d (RAM %d), YUV crop h %d y %d, AF area h %d y %d (area h %d, out w %d), full 0x68 %x 0x69 %x 0x97 %x, template 0x68 %x 0x69 %x, "
                   "ROD %d; cpu1 probe rc %x cpu %d h %d\n", T4_DROWS, (int)MEM(T4_REC + 4), (int)t4s_rec_ram[1],
                   (int)MEM(T4_YUV + 4), (int)MEM(T4_YUV + 20), (int)MEM(t4_va[0] + 4), (int)MEM(t4_va[0] + 16), (int)MEM(t4_va[0] + 24), (int)MEM(t4_vo[0] + 8),
                   (int)t4s_full[t4s_i68f],
                   (int)t4s_full[t4s_i69f], (int)t4s_full[t4s_i97f], (int)t4s_lvt[t4s_i68t], (int)t4s_lvt[t4s_i69t],
                   t4s_rod[t4s_slot], r1, c1, (int)v1);
            int wfc1 = 0;
            if (t4_wf)
            {
                /* v5.10 / v5.13: the three whole-frame pages as cpu1 sees them (k, origin word, develop width) */
                int c3 = -1, n3 = 0; uint32_t v2 = 0, v3 = 0, v4 = 0;
                int r2 = romremap_cpu1(T4_PK, &c3, &v2, &n3), r3 = romremap_cpu1(0xE11D41A0, &c3, &v3, &n3), r4 = romremap_cpu1(0xE1239CEC, &c3, &v4, &n3);
                wfc1 = r2 || r3 || r4 || v2 != T4_WF_K || v3 != 0x00800402 || v4 != 4096
                       || MEM(T4_PK) != v2 || MEM(0xE11D41A0) != v3 || MEM(0xE1239CEC) != v4;
                t4_log("  WF applied: cpu0 / cpu1 k %d %d, origin %x %x, develop w %d %d (rc %x %x %x): %s\n", (int)MEM(T4_PK), (int)v2,
                       (int)MEM(0xE11D41A0), (int)v3, (int)MEM(0xE1239CEC), (int)v4, r2, r3, r4, wfc1 ? "MISMATCH" : "ok");
                t4_log("  WF valid area in %d %d x %d y %d cut %d %d win28 %d %d, Viton window %d %d\n", (int)MEM(t4_va[0]), (int)MEM(t4_va[0] + 4),
                       (int)MEM(t4_va[0] + 12), (int)MEM(t4_va[0] + 16), (int)MEM(t4_va[0] + 20), (int)MEM(t4_va[0] + 24), (int)MEM(t4_va[0] + 36),
                       (int)MEM(t4_va[0] + 40), (int)MEM(t4_vo[0]), (int)MEM(t4_vo[0] + 4));
                t4_wf_log("in magnify");
            }
            if (t4_og && !r1 && v1 == (uint32_t)(T4_H + T4_DROWS))
            {
                wfc1 = t4_og_c1();             /* v5.72 */
                t4_log("  OG %s valid area x %d y %d cut %d %d win28 %d %d, Viton window %d %d\n", t4_og_name(t4_og), (int)MEM(t4_va[0] + 12),
                       (int)MEM(t4_va[0] + 16), (int)MEM(t4_va[0] + 20), (int)MEM(t4_va[0] + 24), (int)MEM(t4_va[0] + 36), (int)MEM(t4_va[0] + 40),
                       (int)MEM(t4_vo[0]), (int)MEM(t4_vo[0] + 4));
                t4_wf_log("in magnify");
            }
            if (t4_wl >= 5 && !r1 && v1 == (uint32_t)(T4_H + T4_DROWS))
            {
                wfc1 |= t4_wl_c1();         /* v5.80 */
                t4_log("  WL %s valid x %d cut %d %d win28 %d, Viton x0 %d\n", t4_wl_name(t4_wl), (int)MEM(t4_va[0] + 12),
                       (int)MEM(t4_va[0] + 20), (int)MEM(t4_va[0] + 24), (int)MEM(t4_va[0] + 36), (int)MEM(t4_vo[0]));
                t4_wf_log("in magnify");
            }
            if (t4_wl && t4_p1_run)
            {   /* v5.85: P1 code word as cpu1 sees it */
                int c = -1, n = 0; uint32_t v = 0;
                int rcp = romremap_cpu1(T4_P1_W, &c, &v, &n);
                int b = !t4_p1_on || rcp || v != T4_P1_NEW || MEM(T4_P1_W) != T4_P1_NEW;
                t4_log("  P1 code word cpu0 %x cpu1 %x (rc %x): %s\n", (int)MEM(T4_P1_W), (int)v, rcp, b ? "MISMATCH" : "ok");
                wfc1 |= b;
            }
            if (t4_wl && t4_f1_run)
            {   /* v5.82: F1 code word as cpu1 sees it */
                int c = -1, n = 0; uint32_t v = 0;
                int rcf = romremap_cpu1(T4_F1_W, &c, &v, &n);
                int b = !t4_f1_on || rcf || v != T4_F1_NEW || MEM(T4_F1_W) != T4_F1_NEW;
                t4_log("  F1 code word cpu0 %x cpu1 %x (rc %x): %s\n", (int)MEM(T4_F1_W), (int)v, rcf, b ? "MISMATCH" : "ok");
                wfc1 |= b;
            }
            if (t4_wl >= 2 && t4_wl <= 4 && !r1 && v1 == (uint32_t)(T4_H + T4_DROWS))
            {   /* v5.79 Wide view test: x as cpu1 sees it (valid-record page), up to 3 tries as t4_og_c1 */
                int c = -1, n = 0, rc5 = 0, k = 0; uint32_t v = 0;
                for (k = 0; k < 3; k++)
                {
                    rc5 = romremap_cpu1(t4_va[0] + 12, &c, &v, &n);
                    if (rc5 || (v == T4_WL_X && MEM(t4_va[0] + 12) == T4_WL_X) || MEM(T4_STATE + 0xc) != 13) break;
                    if (MEM(t4_va[0] + 12) != T4_WL_X) t4_apply_all();
                    msleep(20);
                }
                int b = rc5 || v != T4_WL_X || MEM(t4_va[0] + 12) != T4_WL_X || MEM(t4_va[1] + 12) != T4_WL_X;
                t4_log("  WL %s valid x cpu0 %d / twin %d, cpu1 %d (rc %x, tries %d), in_w %d, cut %d: %s\n", t4_wl_name(t4_wl),
                       (int)MEM(t4_va[0] + 12), (int)MEM(t4_va[1] + 12), (int)v, rc5, k + 1, (int)MEM(t4_va[0]), (int)MEM(t4_va[0] + 20),
                       b ? "MISMATCH" : "ok");
                wfc1 |= b;
            }
            if (t4_fast && !r1 && v1 == (uint32_t)(T4_H + T4_DROWS) && fro_verify())
            {   /* v5.119: the fast line's words / flag patch not as planned: the whole switch is refused (restored below) */
                t4_log("  fast readout: check failed (see FASTRO.TXT)\n");
                wfc1 = 1;
            }
            if (r1 || v1 != T4_H + T4_DROWS || wfc1)
            {
                t4_restore_all(); t4_applied = 0; t4_apply_fail = 1;
                t4_log("  cpu1 does not see the record: restored (still in magnify)\n");
                NotifyBox(5000, "4K height: cpu1 check failed");
            }
            else if (!t4_auto) NotifyBox(5000, "Taller 4K +%d: now exit magnify", T4_DROWS);
        }
        if (m == 13 && t4_pend_all && t4_restore_fn)
        {
            msleep(200);
            t4_restore_fn();
            t4_pend_all = 0;
            t4_log("  magnify active: all values restored\n");
        }
        if (m == 13 && t4_pend_lv)
        {
            /* v4.69 (camera v4.68 froze when the live 4K list went back to 2214 rows while the taller path ran):
             * restore it only now, while magnify's own list is the one being sent */
            msleep(200);
            t4_put(t4_pend_lv, t4_pend_val);
            t4_log("  magnify active: live 4K list 0x69 restored -> %x\n", (int)*t4_pend_lv);
            t4_pend_lv = 0;
        }
        if (seen13 && m == 12 && t4_trace_ms)
        {
            /* v4.65: magnify exit seen: breadcrumb every 50 ms (file closed each time) while running the reflex,
             * so a hang shows how far the taller path got */
            uint32_t t1 = get_ms_clock(), tl = 0, s0 = t4_rowsum(1100), nchg = 0;
            while (get_ms_clock() - t1 < (uint32_t)t4_trace_ms)
            {
                t4_reflex(narrowed, reflex14);
                t4_os_early_rp(t1);         /* v5.82 */
                if (get_ms_clock() - t1 > 300) t4_f2_check(t1);   /* v5.83 */
                uint32_t now = get_ms_clock(), sr = t4_rowsum(1100);
                if (sr != s0) { s0 = sr; nchg++; }
                if (now - tl >= 50)
                {
                    tl = now;
                    t4_log("  trace +%d: mode %d m1 %dx%d +18 %d +1c %d f2 %d unit %x frames %d (tap %d)\n", (int)(now - t1),
                           (int)MEM(T4_STATE + 0xc), (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14),
                           (int)MEM(T4_PATH + 0x18), (int)MEM(T4_PATH + 0x1c), (int)MEM(T4_PATH + 0x6c),
                           (int)MEM(T4_UNIT), (int)nchg, t4_tap);
                    if (t4_wf || t4_og) t4_wf_log("trace");    /* v5.13: a hang then shows which sizes the rebuild took */
                }
                msleep(5);
            }
            t4_trace_ms = 0;
        }
        if (seen13 && m == 12 && MEM(T4_PATH + 0x1c) != 1496 && MEM(T4_PATH + 0x14) != 1496)
        {
            /* back in 4K and port 3 reprogrammed: give it 1 s of reflexes to settle */
            uint32_t t1 = get_ms_clock();
            while (get_ms_clock() - t1 < 1000) { t4_reflex(narrowed, reflex14); t4_os_early_rp(t1); t4_f2_check(t1); msleep(5); }
            if (t4_f2_on) t4_log("  F2: %d window calls, first at +%d ms after the 4K LV start\n", t4_f2_n, t4_f2_ms);
            if (t4_os_early_n) t4_log("  display pointer re-pointed early: %d x, first at +%d ms after the magnify exit\n", t4_os_early_n, t4_os_early_ms);
            return 0;
        }
        msleep(5);
    }
    return 2;
}

static void t4_task(void *unused)
{
    int raw = 0, packed = 0, patched = 0, narrowed = 0, reflex14 = 0, rc = 0, rebuilt = 0, held = 0, wf_bad = 0, os_bad = 0, wl_bad = 0;
    static uint32_t base; uint32_t orig_pack[5] = {0}, w0 = 0;
    base = 0;
    static volatile uint32_t *full, *lvt;
    full = 0; lvt = 0;
    static int i69f, i97f, i69t;
    i69f = i97f = i69t = -1;
    static uint32_t o69f, o97f, o69t, orec_h;
    o69f = o97f = o69t = orec_h = 0;
    static uint32_t *rec_ram;
    rec_ram = 0;
    t4_result[0] = 0;
    if (!t4_persist_run) t4_view_run = 0;   /* the whole-frame view only rides on the 4K frame height mode */
    if (!t4_persist_run) t4_ogv_run = 0;
    if (!t4_persist_run) t4_ogs_run = 0;
    if (!t4_persist_run) t4_evft_run = 0;   /* v5.93 */
    if (!t4_persist_run) { t4_wlt_run = 0; t4_wlt_sel = 0; t4_wl_dflt_run = 0; t4_f1_run = 0; t4_f2_run = 0; t4_p1_run = 0; }
    if (!t4_persist_run) t4_fast_req = 0;   /* v5.119: Fast readout rides on the 4K tall/wide mode only */
    t4_fast = 0;
    t4_f2_on = 0;
    t4_log("=== taller 4K v5.96 %s at %d ms\n", t4_persist_run ? "mode (auto)" : "test", (int)get_ms_clock());
    if (t4_os_p0 && MEM(T4_OS_PTR) == T4_OS_OURS)
    {   /* v5.75: a previous switch ended without its restore: Canon's display record back first (live, safe any time) */
        MEM(T4_OS_PTR) = t4_os_p0; romremap_flush((void *)T4_OS_PTR, 4);
        t4_log("OGS: display pointer was still ours: Canon's %x restored\n", (int)t4_os_p0);
    }
    t4_wf = 0; t4_wf_why[0] = 0; t4_og = 0; t4_os = 0; t4_os_why[0] = 0; t4_os_p0 = 0; t4_os_filled = 0; t4_wl = 0; t4_wl_why[0] = 0; t4_os_wl = 0; t4_os_early = 0;
    for (int k = 0; k < 100 && gui_menu_shown(); k++) msleep(100);
    if (gui_menu_shown() || !lv) { snprintf(t4_result, sizeof(t4_result), "menu open or no LV: not started"); goto out; }

    /* 1. checks (read-only) */
    uint32_t sd = MEM(T4_SDRV + 0x6c);
    base = sd - (T4_SDTBL - T4_FROM);
    t4_log("sdrv table ptr %x -> FROM blob base %x\n", (int)sd, (int)base);
    if (!t4_ram_ok(sd) || !t4_ram_ok(base)) { snprintf(t4_result, sizeof(t4_result), "sdrv ptr %x unexpected", (int)sd); goto out; }
    for (int i = 0; i < 16; i++)
        if (MEM(sd + i * 4) != MEM(T4_SDTBL + i * 4))
        { snprintf(t4_result, sizeof(t4_result), "sdrv table != ROM at word %d", i); goto out; }
    full = (volatile uint32_t *)(base + (T4_FULL - T4_FROM));
    lvt = (volatile uint32_t *)(base + (T4_LVT - T4_FROM));
    /* v4.62: camera v4.61 found 13 of 151 words different (calibration written after boot?). Accept the RAM copy
     * when the layout is identical (same register in every word, same terminator), at most 16 values differ, and
     * the words this test patches equal ROM (checked below via the expected values). Log every difference. */
    int bad = 0, layout = 0;
    for (int k = 0; k < 2; k++)
    {
        volatile uint32_t *l = k ? lvt : full;
        uint32_t rom = k ? T4_LVT : T4_FULL;
        int n = k ? T4_NLVT : T4_NFULL;
        for (int i = 0; i <= n; i++)
        {
            uint32_t a = l[i], b = MEM(rom + i * 4);
            if (a == b) continue;
            if ((a >> 22) != (b >> 22) || i == n) layout++;
            else bad++;
            t4_log("  %s[%d] RAM %x ROM %x (reg %x)\n", k ? "template" : "full", i, (int)a, (int)b, (int)(b >> 22));
        }
    }
    t4_log("RAM lists: full %x, LV template %x: %d values differ from ROM, %d layout differences\n", (int)full, (int)lvt,
           bad, layout);
    if (layout || bad > 16)
    { snprintf(t4_result, sizeof(t4_result), "RAM lists != ROM (%d values, %d layout): not touched", bad, layout); goto out; }
    i69f = t4_find(full, T4_NFULL, 0x69); i97f = t4_find(full, T4_NFULL, 0x97); i69t = t4_find(lvt, T4_NLVT, 0x69);
    if (i69f < 0 || i97f < 0 || i69t < 0) { snprintf(t4_result, sizeof(t4_result), "regs not found"); goto out; }
    o69f = full[i69f]; o97f = full[i97f]; o69t = lvt[i69t];
    t4_log("full[%d] = %x, full[%d] = %x, template[%d] = %x\n", i69f, (int)o69f, i97f, (int)o97f, i69t, (int)o69t);
    if ((o69f & 0x3fffff) != 0x6aa || (o97f & 0x3fffff) != 0x453 || (o69t & 0x3fffff) != 0x6aa)
    { snprintf(t4_result, sizeof(t4_result), "reg values unexpected"); goto out; }
    /* v4.74: window start 0x68 (centred placement moves it up by half the extra rows) */
    t4s_i68f = t4_find(full, T4_NFULL, 0x68); t4s_i68t = t4_find(lvt, T4_NLVT, 0x68);
    if (t4s_i68f < 0 || t4s_i68t < 0) { snprintf(t4_result, sizeof(t4_result), "reg 0x68 not found"); goto out; }
    t4s_o68f = full[t4s_i68f]; t4s_o68t = lvt[t4s_i68t];
    t4_d68 = t4_place ? (int)T4_DROWS / 4 : 0;
    t4_d69 = (int)T4_DROWS / 2 - t4_d68;
    t4_log("placement %s: 0x68 full[%d] %x template[%d] %x -> -%d, 0x69 -> +%d (2-row units)\n",
           t4_place ? "centred" : "bottom", t4s_i68f, (int)t4s_o68f, t4s_i68t, (int)t4s_o68t, t4_d68, t4_d69);
    if ((t4s_o68f & 0x3fffff) != 0x26e || (t4s_o68t & 0x3fffff) != 0x26e || (T4_DROWS % 4) || 0x26e - t4_d68 < 0x27)
    { snprintf(t4_result, sizeof(t4_result), "0x68 unexpected (%x): not touched", (int)t4s_o68f); goto out; }
    if (MEM(T4_REC) != T4_W || MEM(T4_REC + 4) != T4_H) { snprintf(t4_result, sizeof(t4_result), "MEM1 record unexpected"); goto out; }
    static volatile uint16_t *geo, *rod;
    geo = (volatile uint16_t *)(base + (T4_GEOM - T4_FROM));
    rod = (volatile uint16_t *)(sd + T4_ROD_OFF);
    t4_log("geometry RAM %x: %d x %d (ROM %d x %d); ROD slots 2/3/4/9: %d %d %d %d\n", (int)geo, geo[0], geo[1],
           *(volatile uint16_t *)T4_GEOM, *(volatile uint16_t *)(T4_GEOM + 2), rod[2], rod[3], rod[4], rod[9]);
    if (geo[0] != T4_W || geo[1] != T4_H || rod[2] != 1110 || rod[3] != 1110 || rod[4] != 1110 || rod[9] != 1110)
    { snprintf(t4_result, sizeof(t4_result), "geometry/ROD unexpected: not touched"); goto out; }
    /* v4.71: timing check for the chosen height in the active fps slot (SensorDrive state +0x70) */
    static int slot;
    slot = (int)MEM(T4_SDRV + 0x70);
    {
        int vd = (slot >= 0 && slot < 13) ? *(volatile uint16_t *)(sd + 11 * 0x1a + slot * 2) : 0;
        int rps = (slot >= 0 && slot < 13) ? *(volatile uint16_t *)(sd + 0x618 + 11 * 0x1a + slot * 2) : 0;
        int rodn = 1110 + T4_DROWS / 2;
        t4_log("step +%d rows (h %d): fps slot %d, VD %d, RPS %d, ROD 1110 -> %d (gap %d)\n", T4_DROWS, T4_H + T4_DROWS,
               slot, vd, rps, rodn, vd - rodn);
        if (T4_DHD) t4_log("  with the longer line: VD %d, RPS %d -> gap %d\n", T4_VD, T4_RPS, T4_VD - rodn);
        if ((slot != 4 && slot != 9 && T4_DROWS > 40) || vd - rodn < 45 || rodn > rps - 10
            || (T4_DHD && (T4_VD - rodn < 45 || rodn > T4_RPS - 10)))
        { snprintf(t4_result, sizeof(t4_result), "+%d rows needs 23.98p (slot %d): not touched", T4_DROWS, slot); goto out; }
    }
    {
        int ebad = 0;
        for (unsigned k = 0; k < T4_NENG; k++)
        {
            uint32_t ram = MEM(base + (t4_eng[k].a - T4_FROM)), reg = MEM(base + (t4_eng[k].a - 4 - T4_FROM));
            if (ram != t4_eng[k].v || (reg >> 20) != 0xD04) { ebad++; t4_log("  engine value %x: RAM %x reg %x (want %x)\n", (int)t4_eng[k].a, (int)ram, (int)reg, (int)t4_eng[k].v); }
        }
        for (int k = 0; k < T4_NYUV; k++)
        {
            volatile uint32_t *e = (volatile uint32_t *)(T4_YUV + k * 0x20);
            if (e[0] != T4_W || e[1] != T4_H || e[2] != 3840 || e[3] != 2144 || e[4] != 276 || e[5] != 58)
            { ebad++; t4_log("  YUV crop entry %d: %d %d %d %d %d %d (want 4256 2214 3840 2144 276 58)\n", k, (int)e[0],
                             (int)e[1], (int)e[2], (int)e[3], (int)e[4], (int)e[5]); }
        }
        if (T4_DCOLS || T4_DHD)
        {
            /* v4.93 width test: every value it writes must be Canon's (ROM) value, behind a 0xD04 engine register */
            for (unsigned k = 0; k < T4_NWENG; k++)
            {
                uint32_t ram = MEM(base + (t4_weng[k].a - T4_FROM)), reg = MEM(base + (t4_weng[k].a - 4 - T4_FROM));
                uint32_t want_reg = t4_weng[k].kind >= 6 ? 0xD05 : 0xD04;
                if (ram != t4_weng[k].v || (reg >> 20) != want_reg) { ebad++; t4_log("  width value %x: RAM %x reg %x (want %x)\n", (int)t4_weng[k].a, (int)ram, (int)reg, (int)t4_weng[k].v); }
            }
            t4s_i74f = t4_find(full, T4_NFULL, 0x74); t4s_i75f = t4_find(full, T4_NFULL, 0x75); t4s_i60f = t4_find(full, T4_NFULL, 0x60);
            t4s_i74t = t4_find(lvt, T4_NLVT, 0x74); t4s_i75t = t4_find(lvt, T4_NLVT, 0x75);
            if (t4s_i74f < 0 || t4s_i75f < 0 || t4s_i60f < 0 || t4s_i74t < 0 || t4s_i75t < 0) { ebad++; t4_log("  width regs not found\n"); }
            else
            {
                t4s_o74f = full[t4s_i74f]; t4s_o75f = full[t4s_i75f]; t4s_o60f = full[t4s_i60f];
                t4s_o74t = lvt[t4s_i74t]; t4s_o75t = lvt[t4s_i75t];
                if ((t4s_o74f & 0x3fffff) != 0x72a || (t4s_o75f & 0x3fffff) != 0x1d0b || (t4s_o60f & 0x3fffff) != 0x10154
                    || (t4s_o74t & 0x3fffff) != 0x72a || (t4s_o75t & 0x3fffff) != 0x1d0b)
                { ebad++; t4_log("  width regs unexpected: 74 %x 75 %x 60 %x / 74 %x 75 %x\n", (int)t4s_o74f, (int)t4s_o75f, (int)t4s_o60f, (int)t4s_o74t, (int)t4s_o75t); }
            }
            if (t4_r76 >= 0)
            {
                t4s_i76f = t4_find(full, T4_NFULL, 0x76); t4s_i76t = t4_find(lvt, T4_NLVT, 0x76);
                t4s_o76f = t4s_i76f >= 0 ? full[t4s_i76f] : 0; t4s_o76t = t4s_i76t >= 0 ? lvt[t4s_i76t] : 0;
                if (t4s_i76f < 0 || t4s_i76t < 0 || (t4s_o76f & 0x3fffff) != 0xff || (t4s_o76t & 0x3fffff) != 0xff)
                { ebad++; t4_log("  0x76 unexpected: full[%d] %x template[%d] %x\n", t4s_i76f, (int)t4s_o76f, t4s_i76t, (int)t4s_o76t); }
                else t4_log("0x76 plan: full[%d] / template[%d] 0xff -> %x\n", t4s_i76f, t4s_i76t, t4_r76);
            }
            int sl = (int)MEM(T4_SDRV + 0x70);
            if (T4_DCOLS && t4_lunits >= 0 && (((378 - T4_LU) % 3) || T4_WINC > T4_DCOLS))
            { ebad++; t4_log("  window start %d..%d not on a 12-px group (or wider than +%d)\n", 378 - T4_LU, 1403 + T4_RU, T4_DCOLS); }
            if ((T4_DCOLS % 8) || T4_DCOLS > 448 || (sl != 4 && sl != 9)) { ebad++; t4_log("  width +%d needs a multiple of 8 <= 448 and 23.98/24p (slot %d)\n", T4_DCOLS, sl); }
            if (T4_DHD)
            {
                /* v4.96 timing: Canon's values, slot 4 (23.98) only, blank must not shrink below 167 */
                volatile uint16_t *t = (volatile uint16_t *)(sd + 11 * 0x1a + 4 * 2);
                uint32_t tg98 = MEM(base + (T4_TG98 - T4_FROM)), tg9c = MEM(base + (T4_TG9C - T4_FROM));
                uint32_t r98 = MEM(base + (T4_TG98 - 4 - T4_FROM)), r9c = MEM(base + (T4_TG9C - 4 - T4_FROM));
                t4s_i51f = t4_find(full, T4_NFULL, 0x51);
                t4s_o51f = t4s_i51f >= 0 ? full[t4s_i51f] : 0;
                t4_log("timing: slot %d, VD %d SetP %d ROD %d RPS %d HD %d FA28 %d, TG %x=%x %x=%x, 0x51 %x, AE line %d ns\n", sl,
                       t[0], t[0x104], t[0x208], t[0x30c], t[0x410], t[0x514], (int)r98, (int)tg98, (int)r9c, (int)tg9c, (int)t4s_o51f,
                       (int)MEM(T4_AELINE));
                if (sl != 4 || t[0] != 1444 || t[0x208] != 1110 || t[0x30c] != 1409 || t[0x410] != 1444 || t[0x514] != 842
                    || r98 != 0xD0406198 || r9c != 0xD040619C || tg98 != 0x5a3 || tg9c != 0x5a3 || t4s_i51f < 0
                    || (t4s_o51f & 0x3fffff) != 0x22d1 || MEM(T4_AELINE) != 28880 || (T4_DHD != 16 && T4_DHD != 56)
                    || 167 + T4_DHD / 2 < 167 + T4_DCOLS / 8)
                { ebad++; t4_log("  timing values unexpected (or not 23.98p): not touched\n"); }
                else t4_log("timing plan: HD 1444 -> %d (TG %x, 0x51 %x), VD %d, RPS %d, FA28 %d, AE %d ns, blank %d\n",
                            1444 + T4_DHD, 0x5a3 + T4_DHD, 0x2000 | ((1444 + T4_DHD) / 2 - 1), T4_VD, T4_RPS, T4_FA28, 20 * (1444 + T4_DHD),
                            167 + T4_DHD / 2 - T4_DCOLS / 8);
            }
            t4_log("width +%d cols: MEM1 w %d, 0x74/0x75 %x/%x -> %x/%x, 0x60 %x -> %x (blank 167 -> %d), %d width values\n",
                   T4_DCOLS, T4_W + T4_DCOLS, 0x72a, 0x1d0b, (int)t4_hpos(378 - T4_LU), (int)t4_hpos(1403 + T4_RU),
                   0x10154, 0x10000 | (2 * (167 + T4_DHD / 2 - T4_DCOLS / 8) + 6), 167 + T4_DHD / 2 - T4_DCOLS / 8, (int)T4_NWENG);
        }
        if (t4_r76 >= 0 && !(T4_DCOLS || T4_DHD))
        {   /* v5.16 Wide AF test V1 */
            t4s_i76f = t4_find(full, T4_NFULL, 0x76); t4s_i76t = t4_find(lvt, T4_NLVT, 0x76);
            t4s_o76f = t4s_i76f >= 0 ? full[t4s_i76f] : 0; t4s_o76t = t4s_i76t >= 0 ? lvt[t4s_i76t] : 0;
            if (t4s_i76f < 0 || t4s_i76t < 0 || (t4s_o76f & 0x3fffff) != 0xff || (t4s_o76t & 0x3fffff) != 0xff)
            { ebad++; t4s_i76f = -1; t4_log("  AF test V1: 0x76 unexpected: full %x template %x\n", (int)t4s_o76f, (int)t4s_o76t); }
            else t4_log("AF test V1: 0x76 0xff -> 0 at 4K width (full[%d], template[%d])\n", t4s_i76f, t4s_i76t);
        }
        if (T4_DCOLS) t4_log("Wide window %d..%d (start kept at Canon's 378 for AF)\n", 378 - (int)T4_LU, 1403 + (int)T4_RU);
        t4_af_log("plan (4K)");
        t4_log("engine init values + %d YUV crop entries: %d checked, %d unexpected\n", T4_NYUV, (int)T4_NENG, ebad);
        if (ebad) { snprintf(t4_result, sizeof(t4_result), "engine values unexpected: not touched"); goto out; }
    }
    rc = romremap_init();
    rec_ram = (uint32_t *)romremap_ram(T4_REC);
    for (int k = 0; k < 2; k++)
    {
        uint32_t *v = rc ? 0 : (uint32_t *)romremap_ram(t4_va[k]);
        t4s_var[k] = 0;
        if (!v || v[0] != T4_W || v[1] != T4_H || v[2] != 1 || v[3] != 272 || v[4] != 47 || v[5] != 3848 || v[6] != 2166)
        {
            t4_log("valid-area record %x: %s %d %d %d %d %d %d %d\n", (int)t4_va[k], v ? "unexpected" : "not mapped",
                   v ? (int)v[0] : 0, v ? (int)v[1] : 0, v ? (int)v[2] : 0, v ? (int)v[3] : 0, v ? (int)v[4] : 0,
                   v ? (int)v[5] : 0, v ? (int)v[6] : 0);
            snprintf(t4_result, sizeof(t4_result), "AF area record unexpected: not touched"); goto out;
        }
        t4s_var[k] = v;
        uint32_t *o = (uint32_t *)romremap_ram(t4_vo[k]);
        t4s_vout[k] = 0;
        /* v4.90: the two 4K output records differ: 0xE1225288 {.., 1, 1, 1, 1, 0x10001, 3840, 0, 0, 3840, 2160 ..},
         * 0xE1225354 {.., 1, 2, 1, 2, 0x20002, 1920, 0, 0, 1920, 1080 ..} (half size): v4.89 expected the first layout
         * for both and refused (mode paused). Check sizes / scale per record; Fit scales [12] by [5]. */
        if (!o || o[0] != 4 || o[1] != 3 || o[2] != 3840 || o[3] != 2160 || (o[5] != 1 && o[5] != 2)
            || o[9] * o[5] != 3840 || o[12] * o[5] != 3840 || o[13] * o[5] != 2160)
        {
            t4_log("output record %x: %s %d %d %d %d %d %d %d\n", (int)t4_vo[k], o ? "unexpected" : "not mapped", o ? (int)o[0] : 0,
                   o ? (int)o[1] : 0, o ? (int)o[2] : 0, o ? (int)o[3] : 0, o ? (int)o[9] : 0, o ? (int)o[12] : 0, o ? (int)o[13] : 0);
            snprintf(t4_result, sizeof(t4_result), "LV output record unexpected: not touched"); goto out;
        }
        t4s_vout[k] = o;
    }
    t4_preview = 0;                        /* v5.10: in every build. Squeeze overran Canon's raw buffer (desk D2), Fit froze */
    t4s_pk = (uint32_t *)romremap_ram(T4_PK);
    for (int i = 0; i < T4_NWF; i++) t4s_wf[i] = rc ? 0 : (uint32_t *)romremap_ram(t4_wftab[i].a);
    int ogreq = (t4_persist_run && T4_OGM(t4_pmode_run)) ? t4_ogv_run : 0;   /* v5.72 Open gate view test: replaces the view; v5.78 Tall */
    t4_og_x = t4_pmode_run == 2 ? T4_OG_XT : T4_OG_X;
    if ((t4_view_run && !t4_wlt_run) || ogreq)   /* v5.79: the Wide view test runs on the centre view */
    {
        /* v5.14 whole-frame view: use it only when every word holds Canon's value, the plain 4K entries are the ones
         * in use and the cut fits this height; otherwise the centre view stays and the menu line says why (the reason
         * is short: it also has to fit a NotifyBox). Cut origin: Canon's / ML's window start for this height, moved
         * so that the 4096x2304 develop is centred on the recorded picture (16:9: 148 / 75; Wide 16:9: 252 / 107). */
        const char *why = 0;
        int wbad = 0;
        for (int i = 0; i < T4_NWF; i++)
            if (!t4s_wf[i] || *t4s_wf[i] != t4_wftab[i].old)
            {
                wbad++;
                t4_log("WF word %x: %s %x (want %x)\n", (int)t4_wftab[i].a, t4s_wf[i] ? "is" : "not mapped", t4s_wf[i] ? (int)*t4s_wf[i] : 0, (int)t4_wftab[i].old);
            }
        if (!t4s_pk || t4s_pk[0] || t4s_pk[1] || t4s_pk[2] != 103 || t4s_pk[3] != 103 || t4s_pk[4] != 308 || MEM(T4_PKPTR) != T4_PK) wbad++;
        if (t4s_var[0] && (t4s_var[0][7] || t4s_var[0][8] || t4s_var[0][9] != 3848 || t4s_var[0][10] != 2166)) wbad++;
        if (ogreq && (!t4s_var[0] || !t4s_vout[0] || t4s_vout[0][0] != 4 || t4s_vout[0][1] != 3)) wbad++;
        t4_og_y = 47 + 2 * t4_d68 - (T4_OG_CH - 2166) / 2;   /* centred on the recorded picture: 107 in the Tall frame */
        t4_wf_x = (T4_DCOLS ? 252 : 148);   /* v5.17: Wide = picture cols 144..4464 -> 144 + (4320 - 4104) / 2, whatever the window start */
        t4_wf_y = 47 + 2 * t4_d68 - (T4_WF_CH - 2166) / 2;
        t4_wf_log("plan");
        t4_wf_pdsize_ok = MEM(T4_PDSTATE + 0xB0) == 3839 && MEM(T4_PDSTATE + 0xB4) == 2159;
        if (wbad) why = "table differs";
        else if (MEM(T4_PDSTATE + 0x78) != T4_PDE0 || MEM(T4_MDSTATE + 0x24) != T4_MDE1) why = "digital IS on?";
        else if (MEM(T4_10BIT)) why = "Canon 10-bit on";
        else if (slot != 4) why = "23.98p only";
        else if (ogreq) { if (T4_DCOLS || T4_H + (int)T4_DROWS != 2694 || t4_og_y != 107 || (t4_og_x & 3) || t4_og_x + 3848 > (int)T4_WN) why = "placement"; }
        else if (T4_DCOLS && t4_wlv_run != 2) why = "Wide screen fix";
        else if (t4_wf_y < 0 || t4_wf_y + T4_WF_CH > T4_H + (int)T4_DROWS) why = "height too small";
        else if ((t4_wf_x & 3) || t4_wf_x + T4_WF_CW > (int)T4_WN || !(t4_wf_y & 1)) why = "placement";
        if (!ogreq)
            t4_log("WF plan: %s; cut %dx%d at %d / %d of %dx%d (raw 14220360 B of 14585844), %d words, %d unexpected, fps slot %d\n",
                   why ? why : "whole frame", T4_WF_CW, T4_WF_CH, t4_wf_x, t4_wf_y, (int)T4_WN, T4_H + (int)T4_DROWS, T4_NWF, wbad, slot);
        else
            t4_log("OG view plan: test %d %s: %s; cut 3848x%d at %d / %d of %dx%d (raw %d B of 14585844), %d unexpected\n", ogreq, t4_og_name(ogreq),
                   why ? why : "ok", ogreq >= 2 ? T4_OG_CH : 2166, ogreq >= 2 ? t4_og_x : 272, ogreq >= 2 ? t4_og_y : 47 + 2 * t4_d68,
                   (int)T4_WN, T4_H + (int)T4_DROWS, 5772 * (ogreq >= 2 ? T4_OG_CH : 2166), wbad);
        if (why) snprintf(t4_wf_why, sizeof(t4_wf_why), "%s", why);
        else if (ogreq) t4_og = ogreq;
        else t4_wf = 1;
    }
    if (t4_og == 3 && t4_ogs_run)
    {
        /* v5.74 3:2 screen test: every gate read-only, before anything is written. Old words through the remap page
         * (the RAM alias) and through the ROM address, the records' other words, Canon's pointer, Orca modes and the
         * panel being the display. Any mismatch: the stage is refused, Fill runs as in v5.73. */
        const char *why = 0;
        int obad = 0;
        t4_os_log("plan");
        for (int i = 0; i < T4_NOS; i++)
        {
            t4s_os[i] = rc ? 0 : (uint32_t *)romremap_ram(t4_ostab[i].a);
            if (!t4s_os[i] || *t4s_os[i] != t4_ostab[i].old || MEM(t4_ostab[i].a) != t4_ostab[i].old)
            {
                obad++;
                t4_log("OGS word %x: %s %x / ROM view %x (want %x)\n", (int)t4_ostab[i].a, t4s_os[i] ? "RAM" : "not mapped",
                       t4s_os[i] ? (int)*t4s_os[i] : 0, (int)MEM(t4_ostab[i].a), (int)t4_ostab[i].old);
            }
        }
        for (int i = 0; i < 14; i++) if (MEM(T4_OS_PARY + 4 * i) != t4_os_pary_old[i]) obad++;
        for (int i = 0; i < 8; i++) if (MEM(T4_OS_DREC + 4 * i) != t4_os_drec_old[i]) obad++;
        for (int i = 0; i < 15; i++) if (MEM(T4_OS_ROW + 4 * i) != t4_os_row_old[i]) obad++;
        if (MEM(0xE067B1F8) != 0xE0F6DA38 || MEM(0xE067B258) != 0xE0F6577C) obad++;   /* Orca Panel table / Pary V table pointers */
        if (obad) why = "table differs";
        else if ((DV_DISP_TYPE & 0x11) != 0x01) why = "not on the LCD";   /* v5.93: before the blob branch (desk EVF32: */
        else if (MEM(0xFA28) != 1 || MEM(0xFA30) != 6) why = "Orca modes differ";   /* S2 / P1 skipped both before) */
        else if (t4_ogs_run == 2 || t4_ogs_run == 4)
        {   /* v5.75: Canon's blob (RAM copy or ROM) must equal ROM's 24 records; we patch our own copy of it */
            uint32_t p = MEM(T4_OS_PTR); int d = 0;
            if (!t4_os_ptr_ok(p) || p == T4_OS_OURS) d = -1;
            else for (int i = 0; i < 0x300 / 4; i++) if (MEM(p + 4 * i) != MEM(T4_OS_PROP + 4 * i)) d++;
            t4_log("OGS blob at %x: %d words differ from ROM %x\n", (int)p, d, (int)T4_OS_PROP);
            if (d) why = "display rec differs";
            else t4_os_p0 = p;
        }
        t4_log("OGS plan: stage %s: %s; %d unexpected, ptr %x\n", t4_os_name(t4_ogs_run), why ? why : "ok", obad, (int)MEM(T4_OS_PTR));
        t4_evs1 = 0;
        if (t4_evft_run == 3)
        {   /* v5.94 EVF S1 gates, read-only: the 11 words (RAM alias + ROM view), the whole index 20 record, Orca row
             * {1,7}; and only on top of a planned LCD S2 (the hold and restore paths are S2's) */
            int ebad = 0;
            for (int i = 0; i < T4_NEV; i++)
            {
                t4s_ev[i] = rc ? 0 : (uint32_t *)romremap_ram(t4_evtab[i].a);
                if (!t4s_ev[i] || *t4s_ev[i] != t4_evtab[i].old || MEM(t4_evtab[i].a) != t4_evtab[i].old)
                {
                    ebad++;
                    t4_log("EVF S1 word %x: %s %x / ROM view %x (want %x)\n", (int)t4_evtab[i].a, t4s_ev[i] ? "RAM" : "not mapped",
                           t4s_ev[i] ? (int)*t4s_ev[i] : 0, (int)MEM(t4_evtab[i].a), (int)t4_evtab[i].old);
                }
            }
            for (int i = 0; i < 14; i++) if (MEM(0xE0F65BDC + 4 * i) != t4_ev_rec20[i]) ebad++;
            for (int i = 0; i < 15; i++) if (MEM(0xE0F6DEE8 + 4 * i) != t4_ev_row7[i]) ebad++;
            if (!ebad && !why && t4_ogs_run == 4) t4_evs1 = 1;
            else for (int i = 0; i < T4_NEV; i++) t4s_ev[i] = 0;
            t4_log("EVF S1 plan: %s; %d unexpected\n", t4_evs1 ? "ok, index 20 -> 7 / 18 (420 + 420 rows) in magnify" : ebad ? "REFUSED, table differs" : "REFUSED, LCD 3:2 screen not S2", ebad);
        }
        t4_evsh = 0;
        if (t4_evfit_mode())
        {   /* v5.95 EVF Fit gates, read-only: the 10 H words (RAM alias + ROM view), the whole H and V index 20 records,
             * Orca row {1,7}; on top of a planned LCD S2. v5.96: every build, default on (t4_evfit_mode) */
            int ebad = 0;
            for (int i = 0; i < T4_NEH; i++)
            {
                t4s_eh[i] = rc ? 0 : (uint32_t *)romremap_ram(t4_ehtab[i].a);
                if (!t4s_eh[i] || *t4s_eh[i] != t4_ehtab[i].old || MEM(t4_ehtab[i].a) != t4_ehtab[i].old)
                {
                    ebad++;
                    t4_log("EVF Fit word %x: %s %x / ROM view %x (want %x)\n", (int)t4_ehtab[i].a, t4s_eh[i] ? "RAM" : "not mapped",
                           t4s_eh[i] ? (int)*t4s_eh[i] : 0, (int)MEM(t4_ehtab[i].a), (int)t4_ehtab[i].old);
                }
            }
            for (int i = 0; i < 18; i++) if (MEM(0xE0F61428 + 4 * i) != t4_eh_rec20[i]) ebad++;
            for (int i = 0; i < 14; i++) if (MEM(0xE0F65BDC + 4 * i) != t4_ev_rec20[i]) ebad++;
            for (int i = 0; i < 15; i++) if (MEM(0xE0F6DEE8 + 4 * i) != t4_ev_row7[i]) ebad++;
            if (!ebad && !why && t4_ogs_run == 4) t4_evsh = 1;
            else for (int i = 0; i < T4_NEH; i++) t4s_eh[i] = 0;
            t4_log("EVF Fit plan: %s%s; %d unexpected\n", t4_evsh ? "ok, H index 20 -> 137 / 480 (548 + 548 px) in magnify" : ebad ? "REFUSED, table differs" : "REFUSED, LCD 3:2 screen not S2",
                   t4_evsh && t4_evfit_mode() == 2 ? " + centre (blob W 1096, x 92)" : "", ebad);
        }
        if (t4_evft_run) t4_log("EVF test plan: %s; EVF record %d %d %d %d y %d, shrunk %d %d y %d\n",
                                t4_evft_run == 5 ? "L1 + Fit 1096 centred" : t4_evft_run == 4 ? "L1 + Fit 1096 left" : t4_evft_run == 3 ? "L0 + S1 (EVF 840 rows)" : t4_evft_run == 2 ? "L0 + P1 (y 67 -> 0)" : "L0 log",
                                (int)MEM(T4_OS_PROP + 0xA0), (int)MEM(T4_OS_PROP + 0xA4), (int)MEM(T4_OS_PROP + 0xA8), (int)MEM(T4_OS_PROP + 0xAC),
                                (int)MEM(T4_OS_PROP + 0xBC), (int)MEM(T4_OS_PROP + 0x128), (int)MEM(T4_OS_PROP + 0x12C), (int)MEM(T4_OS_PROP + 0x13C));
        if (why) snprintf(t4_os_why, sizeof(t4_os_why), "%s", why);
        else t4_os = t4_ogs_run;
    }
    if (t4_wlt_run)
    {   /* v5.79 Wide view test: records already checked above (x 272, cut 3848x2166 in both) */
        const char *why = 0;
        int inw = (T4_DCOLS && t4_wlv) ? (int)T4_WN : T4_W;
        if (t4_wf || t4_og) why = "view test on";
        else if (!t4s_var[0] || !t4s_var[1]) why = "records";
        else if (t4_wlt_run >= 2 && t4_wlt_run <= 4 && T4_WL_X + 3848 > inw) why = "placement";
        else if (t4_wlt_run >= 5)
        {   /* v5.80 letterbox stages: every word Canon's, the plain 4K entries, 23.98p, no 10-bit, V2 Wide layout */
            int wbad = 0;
            for (int i = 0; i < T4_NWF; i++)
                if (!t4s_wf[i] || *t4s_wf[i] != t4_wftab[i].old || MEM(t4_wftab[i].a) != t4_wftab[i].old)
                {
                    wbad++;
                    t4_log("WL word %x: %s %x (want %x)\n", (int)t4_wftab[i].a, t4s_wf[i] ? "is" : "not mapped", t4s_wf[i] ? (int)*t4s_wf[i] : 0, (int)t4_wftab[i].old);
                }
            if (!t4s_pk || t4s_pk[0] || t4s_pk[1] || t4s_pk[2] != 103 || t4s_pk[3] != 103 || t4s_pk[4] != 308 || MEM(T4_PKPTR) != T4_PK) wbad++;
            if (t4s_var[0][7] || t4s_var[0][8] || t4s_var[0][9] != 3848 || t4s_var[0][10] != 2166 || t4s_var[0][11] != 2304) wbad++;
            if (!t4s_vout[0] || t4s_vout[0][0] != 4 || t4s_vout[0][1] != 3 || t4s_vout[0][2] != 3840) wbad++;
            if (MEM(0xE11D4178) || MEM(0xE11D414C) != 1920 || MEM(0xE11D4154) != 1920) wbad++;   /* +0x5C 0, output divisions */
            t4_wl_pdsize_ok = MEM(T4_PDSTATE + 0xB0) == 3839 && MEM(T4_PDSTATE + 0xB4) == 2159;
            if (wbad) why = "table differs";
            else if (MEM(T4_PDSTATE + 0x78) != T4_PDE0 || MEM(T4_MDSTATE + 0x24) != T4_MDE1) why = "digital IS on?";
            else if (MEM(T4_10BIT)) why = "Canon 10-bit on";
            else if (slot != 4) why = "23.98p only";
            else if (T4_DCOLS != 224 || t4_wlv_run != 2 || T4_WN != 4480 || T4_H + T4_DROWS != 2214 || T4_LU != 0) why = "placement";
            else if (t4_wl_sx(t4_wlt_run) + t4_wl_cw(t4_wlt_run) > inw) why = "placement";
            t4_log("WL S plan: %s; cut %dx2166 at %d / 47 of %d (raw %d B of 14585844), develop %dx2160, %d unexpected\n",
                   why ? why : "ok", t4_wl_cw(t4_wlt_run), t4_wl_sx(t4_wlt_run), inw, t4_wl_cw(t4_wlt_run) * 12 / 8 * 2166, t4_wl_dw(t4_wlt_run), wbad);
            if (!why && T4_WLLB(t4_wlt_run))
            {   /* S3: the 3:2 screen test's gates, with the shrink words (old through the RAM alias and the ROM view) */
                int obad = 0;
                for (int i = 0; i < T4_NWLPY; i++)
                {
                    t4s_wlpy[i] = rc ? 0 : (uint32_t *)romremap_ram(t4_wlpy[i].a);
                    if (!t4s_wlpy[i] || *t4s_wlpy[i] != t4_wlpy[i].old || MEM(t4_wlpy[i].a) != t4_wlpy[i].old) obad++;
                }
                for (int i = 0; i < T4_NWNPY; i++)   /* v5.81 */
                {
                    t4s_wnpy[i] = rc ? 0 : (uint32_t *)romremap_ram(t4_wnpy[i].a);
                    if (!t4s_wnpy[i] || *t4s_wnpy[i] != t4_wnpy[i].old || MEM(t4_wnpy[i].a) != t4_wnpy[i].old) obad++;
                }
                if (t4_wlt_run != 7) for (int i = 0; i < T4_NWLPY; i++) t4s_wlpy[i] = 0;   /* only one set may move */
                if (!T4_WLN(t4_wlt_run)) for (int i = 0; i < T4_NWNPY; i++) t4s_wnpy[i] = 0;
                for (int i = 0; i < 14; i++) if (MEM(T4_OS_PARY + 4 * i) != t4_os_pary_old[i]) obad++;
                for (int i = 0; i < 8; i++) if (MEM(T4_OS_DREC + 4 * i) != t4_os_drec_old[i]) obad++;
                for (int i = 0; i < 15; i++) if (MEM(T4_OS_ROW + 4 * i) != t4_os_row_old[i]) obad++;
                if (MEM(0xE067B1F8) != 0xE0F6DA38 || MEM(0xE067B258) != 0xE0F6577C) obad++;
                uint32_t bp = MEM(T4_OS_PTR); int d = 0;
                if (!t4_os_ptr_ok(bp) || bp == T4_OS_OURS) d = -1;
                else for (int i = 0; i < 0x300 / 4; i++) if (MEM(bp + 4 * i) != MEM(T4_OS_PROP + 4 * i)) d++;
                t4_log("WL S3 plan: %d unexpected, blob at %x: %d words differ from ROM, disp %x, Orca %d / %d\n", obad, (int)bp, d,
                       (int)DV_DISP_TYPE, (int)MEM(0xFA28), (int)MEM(0xFA30));
                if (obad) why = "Pary table differs";
                else if (d) why = "display rec differs";
                else if ((DV_DISP_TYPE & 0x11) != 0x01) why = "not on the LCD";
                else if (MEM(0xFA28) != 1 || MEM(0xFA30) != 6) why = "Orca modes differ";
                else { t4_os_p0 = bp; t4_os_wl = 1; }
            }
        }
        else if (t4_wlt_run == 4 && t4_r76 != 0) why = "0x76 plan";
        if (!why && t4_f1_run)
        {   /* v5.82: F1 word Canon's through the RAM alias and the ROM view; Wide only (develop h 2160 <= 2176) */
            uint32_t *f = (uint32_t *)romremap_ram(T4_F1_W);
            if (!f) why = "F1 page not mapped";
            else if (*f != T4_F1_OLD || MEM(T4_F1_W) != T4_F1_OLD) why = "F1 word differs";
            else if (t4_pmode_run != 3) why = "F1: Wide only";
            t4_f1_log("plan");
        }
        if (!why && t4_p1_run)
        {   /* v5.85: P1 word Canon's through the RAM alias and the ROM view */
            uint32_t *w = (uint32_t *)romremap_ram(T4_P1_W);
            if (!w) why = "P1 page not mapped";
            else if (*w != T4_P1_OLD || MEM(T4_P1_W) != T4_P1_OLD) why = "P1 word differs";
            t4_p1_log("plan");
        }
        if (!why && t4_f2_run)
        {   /* v5.83: the four YUV windows as Canon registered them: 0x2000, 64 KB-aligned bases */
            for (int ch = 4; ch <= 7; ch++)
            {
                uint32_t w = MEM(T4_MW_TAB + 12u * ch + 4u), b = MEM(T4_MW_TAB + 12u * ch + 8u);
                if (w != 0x2000 || !b || (b & 0xFFFF)) why = "F2: memif table differs";
            }
            if (t4_pmode_run != 3) why = "F2: Wide only";
            t4_log("F2 plan: bases %x %x %x %x: %s\n", (int)MEM(T4_MW_TAB + 56), (int)MEM(T4_MW_TAB + 68), (int)MEM(T4_MW_TAB + 80),
                   (int)MEM(T4_MW_TAB + 92), why ? why : "ok");
            t4_f1_log("plan");
        }
        int wx = t4_wlt_run >= 5 ? t4_wl_sx(t4_wlt_run) : t4_wlt_run >= 2 ? T4_WL_X : 272, ww = t4_wlt_run >= 5 ? t4_wl_cw(t4_wlt_run) : 3848;
        t4_log("WL plan: test %s: %s; valid x 272 -> %d (%s), cut ends at %d of in_w %d, 0x76 %d, fps slot %d\n",
               t4_wl_name(t4_wlt_run), why ? why : "ok", wx, t4_wlt_run >= 5 ? "record 0" : "both records", wx + ww, inw, t4_r76, slot);
        t4_wl_log("plan");
        if (why) snprintf(t4_wl_why, sizeof(t4_wl_why), "%s", why);
        else t4_wl = t4_wlt_run;
    }
    if (T4_DCOLS) t4_log("wide screen fix %d: valid area in_w %d -> %d, x 272 -> %d\n", t4_wlv, T4_W, t4_wlv ? (int)T4_WN : T4_W,
                         t4_wlv == 2 ? 272 + 4 * (int)T4_LU : t4_wlv == 3 ? (int)((272 + 4 * T4_LU + 15) & ~15u) : 272);
    t4_log("preview: %s (valid area y %d h %d, output w %d)\n", t4_preview == 2 ? "fit" : t4_preview ? "squeeze" : "centre",
           t4_preview ? 47 : 47 + 2 * t4_d68, t4_preview ? 2166 + (int)T4_DROWS : 2166, t4_preview == 2 ? (int)t4_fit_w() : 3840);
    t4_log("romremap %d (%s), record RAM %x\n", rc, romremap_stage(), (int)rec_ram);
    if (rc || !rec_ram) { snprintf(t4_result, sizeof(t4_result), "ROM remap failed (%d)", rc); goto out; }
    if (t4_fast_req)
    {   /* v5.119: read-only checks in running 4K; a refusal only drops the fast line, the frame still switches */
        const char *fw = fro_plan(T4_DROWS);
        t4_fast = !fw;
        t4_log("fast readout plan (+%d rows): %s\n", T4_DROWS, fw ? fw : "ok, line 1270 with the frame");
    }

    /* 2. raw tap + 10-bit (v4.66: skipped in the no-tap variant; MEM1 is then never written) */
    t4_log("variant: %s; tap flags 0x1311c+4 %d, Mem1Path +40 %d, +50 %d\n", t4_tap ? "raw tap + 10-bit" : "NO raw tap",
           (int)MEM(0x1311C + 4), (int)MEM(T4_PATH + 0x40), (int)MEM(T4_PATH + 0x50));
    if ((T4_DCOLS || T4_DHD) && t4_tap && T4_DCOLS != 0 && T4_DCOLS != 64 && T4_DCOLS != 56 && T4_DCOLS != 224) { snprintf(t4_result, sizeof(t4_result), "tapped width test: +56 / +64 only"); goto out; }
    if (!t4_tap && (MEM(0x1311C + 4) || MEM(T4_PATH + 0x40)))
    {
        /* v4.67: camera v4.66 ran "no tap" with the tap on (RAW zebras/histogram keep lv_save_raw on in movie LV) */
        snprintf(t4_result, sizeof(t4_result), "raw tap in use (RAW zebras?): set Global Draw OFF");
        goto out;
    }
    if (t4_tap) { call("lv_save_raw", 1); raw = 1; msleep(500); }
    for (int i = 0; i < 5; i++) orig_pack[i] = MEM(T4_PATH + 0x64 + 4 * i);
    w0 = MEM(T4_PATH + 0x18);
    t4_log("MEM1 %dx%d, +18 %d, mode %d, pack {%d,%d,%d,%d,%d}, m_SensorMode %d\n", (int)MEM(T4_PATH + 0x10),
           (int)MEM(T4_PATH + 0x14), (int)w0, (int)MEM(T4_PATH), (int)orig_pack[0], (int)orig_pack[1], (int)orig_pack[2],
           (int)orig_pack[3], (int)orig_pack[4], (int)MEM(T4_STATE + 0xc));
    if ((t4_tap && (MEM(T4_PATH + 0x10) != T4_W || MEM(T4_PATH + 0x14) != T4_H || w0 != T4_W)) || MEM(T4_STATE + 0xc) != 12)
    { snprintf(t4_result, sizeof(t4_result), "not movie 4K (MEM1 %dx%d)", (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14)); goto out; }
    if (orig_pack[0] != 0 || orig_pack[1] != 1 || orig_pack[2] != 2 || orig_pack[3] != 1 || orig_pack[4] != 0)
    { snprintf(t4_result, sizeof(t4_result), "pack cfg not Canon's default"); goto out; }
    if (t4_tap)
    {
        uint32_t o = cli();
        MEM(T4_PATH + 0x18) = T4_WSET; MEM(T4_PATH + 0x6c) = 0; MEM(T4_PATH + 0x70) = 0;
        sei(o);
        packed = 1;
        msleep(300);
    }
    t4_log("10-bit: MEM1 w %d, unit %x\n", (int)MEM(T4_PATH + 0x10), (int)MEM(T4_UNIT));

    /* 3. v4.72: nothing is patched here (normal 4K is running); everything is applied while magnify is active */
    orec_h = rec_ram[1];
    t4s_base = base; t4s_full = full; t4s_lvt = lvt; t4s_i69f = i69f; t4s_i97f = i97f; t4s_i69t = i69t;
    t4s_o69f = o69f; t4s_o97f = o97f; t4s_o69t = o69t; t4s_orec_h = orec_h; t4s_rec_ram = rec_ram; t4s_geo = geo;
    t4s_rod = rod; t4s_slot = slot; t4s_sd = sd;
    t4_restore_fn = t4_restore_all;
    t4_log("plan: record h %d -> %d, 0x69 %x -> %x, 0x97 %x -> %x, ROD slot %d -> %d, %d engine values; applied in magnify\n",
           T4_H, T4_H + T4_DROWS, (int)o69f, (int)(o69f + t4_d69), (int)o97f, (int)(o97f + T4_DROWS / 2), slot,
           1110 + T4_DROWS / 2, (int)T4_NENG);
    /* cpu1 onto the remap now (record still Canon's: cpu1 must read 2214); the probe after the apply needs 2214+N */
    {
        int c1 = -1, calls = 0; uint32_t v1 = 0;
        t4_log("cpu1 switch via RPC: requesting\n");
        int r1 = romremap_cpu1(T4_REC + 4, &c1, &v1, &calls);
        t4_log("cpu1 switch: rc %x, callee cpu %d, calls %d, cpu1 reads record h %d (want %d)\n", r1, c1, calls, (int)v1, T4_H);
        if (r1 || v1 != T4_H)
        { snprintf(t4_result, sizeof(t4_result), "cpu1 switch failed (rc %x cpu %d h %d)", r1, c1, (int)v1); goto out; }
    }
    t4_applied = 0; t4_apply_fail = 0; t4_pend_apply = 1; t4_nomag[0] = 0;
    t4_trace_ms = t4_tap ? 2000 : 4000;
    if (t4_auto) NotifyBox(5000, "4K height: switching...");
    else NotifyBox(5000, "Taller 4K +%d: magnify x5, then WAIT for the exit prompt", T4_DROWS);

    /* 4. rebuild via magnify in/out */
    if (t4_persist_run) t4_marker(1);
    rc = t4_cycle(30000, &narrowed, &reflex14);
    t4_log("cycle 1: %s, narrowed %d, 14-bit reflex %d\n", rc == 0 ? "done" : rc == 1 ? "cancelled" : "timeout",
           narrowed, reflex14);
    t4_pend_apply = 0;
    patched = t4_applied;
    if (rc) { snprintf(t4_result, sizeof(t4_result), "%s", rc == 1 ? "cancelled before the rebuild" : t4_nomag[0] ? t4_nomag : "no magnify seen"); goto revert; }
    if (!patched) { snprintf(t4_result, sizeof(t4_result), "%s", t4_apply_fail ? "cpu1 check failed: not applied" : "magnify too short: not applied"); goto revert; }
    rebuilt = 1;

    /* 5. measure */
    uint32_t m1w = MEM(T4_PATH + 0x10), m1h = MEM(T4_PATH + 0x14);
    volatile uint32_t *l7 = t4_live_lv7();
    int i68 = l7 ? t4_find(l7, 43, 0x68) : -1, i69 = l7 ? t4_find(l7, 43, 0x69) : -1;
    if (l7)
    {
        int i74 = t4_find(l7, 43, 0x74), i75 = t4_find(l7, 43, 0x75), i76 = t4_find(l7, 43, 0x76);
        t4_log("after rebuild: live lv7 0x76 %x\n", i76 >= 0 ? (int)l7[i76] : -1);
        t4_af_log("after rebuild");
        t4_log("after rebuild: live lv7 0x74 %x 0x75 %x; Mem1Path +10 %d +14 %d +18 %d +1c %d; record w %d (RAM %d)\n",
               i74 >= 0 ? (int)l7[i74] : -1, i75 >= 0 ? (int)l7[i75] : -1, (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14),
               (int)MEM(T4_PATH + 0x18), (int)MEM(T4_PATH + 0x1c), (int)MEM(T4_REC), (int)t4s_rec_ram[0]);
    }
    if (t4_wf)
    {
        t4_wf_log("after rebuild");
        wf_bad = MEM(T4_PDSTATE + 0x78) != T4_PDE0 || MEM(T4_MDSTATE + 0x24) != T4_MDE1
                 || (t4_wf_pdsize_ok && (MEM(T4_PDSTATE + 0xB0) != 4095 || MEM(T4_PDSTATE + 0xB4) != 2303));
        t4_log("WF verdict: %s\n", wf_bad ? "state MISMATCH" : "state as planned");
    }
    if (t4_og)
    {
        /* v5.72: the sizes Canon's rebuild took (RAM state) and, as the effect, Opti's origin and rectangle registers
         * (read-only; 0xD0450098..A4 / ..350 / ..5A0 were read on the camera before: v5.59, v5.63). T0 and later want
         * origin 0x00B40000 and rectangle 0, 0, 0xEFF, 0x9D7. */
        t4_wf_log("after rebuild");
        wf_bad = MEM(T4_PDSTATE + 0x78) != T4_PDE0 || MEM(T4_MDSTATE + 0x24) != T4_MDE1
                 || (t4_og >= 2 && ((t4_wf_pdsize_ok && (MEM(T4_PDSTATE + 0xB0) != 3839 || MEM(T4_PDSTATE + 0xB4) != 2519))
                                    || MEM(T4_DSSIZE) != 3840 || MEM(T4_DSSIZE + 4) != 2520));
        t4_log("OG Opti regs: origin %x %x, rectangle %x %x %x %x\n", (int)MEM(0xD0450350), (int)MEM(0xD04505A0),
               (int)MEM(0xD0450098), (int)MEM(0xD045009C), (int)MEM(0xD04500A0), (int)MEM(0xD04500A4));
        t4_log("OG view verdict (%s): %s\n", t4_og_name(t4_og), wf_bad ? "state MISMATCH" : "state as planned");
    }
    if (t4_os)
    {
        /* v5.74 3:2 screen test, read-only: did the resizer take the new rows (registers per desk 6.1) and does Canon's
         * pointer show the patched record? L0 has no verdict. */
        uint32_t p0 = MEM(T4_OS_PTR);
        int rp = t4_os_repoint();               /* v5.76 */
        if (t4_os == 2 || t4_os == 4) t4_log("OGS pointer after rebuild %x: %s\n", (int)p0, rp ? "Canon's again, ours set" : p0 == T4_OS_OURS ? "still ours" : "neither: left alone");
        if (rp) msleep(300);                    /* a few frames with our record before the read-back */
        t4_os_log("after rebuild");
        uint32_t p = MEM(T4_OS_PTR);
        int s1 = t4_os == 3 || t4_os == 4;
        int regs_new = MEM(0xD0455504) == 0x000E002D && MEM(0xD045551C) == 0x014F0000 && MEM(0xD045553C) == 0x014F0000
                       && MEM(0xD0455604) == 0x014F01FF && MEM(0xD045560C) == 0x014F01FF;
        int regs_old = MEM(0xD0455504) == 0x0004000F && MEM(0xD045551C) == 0x011F0000 && MEM(0xD045553C) == 0x011F0000;
        const int dw = t4_os == 2 || t4_os == 4;   /* v5.75: only P1 / S2 move the picture (v5.74 also asked it of S1) */
        int drec_ok = dw && p == T4_OS_OURS && MEM(p + 0x3C) == t4_os_val(5, t4_os) && MEM(p + 0x2C) == t4_os_val(6, t4_os);
        os_bad = (dw && !drec_ok) || (s1 && !regs_new) || MEM(0xFA28) != 1 || MEM(0xFA30) != 6;
        t4_log("OGS verdict (%s): Pary regs %s, display record %s, Orca %d / %d: %s\n", t4_os_name(t4_os),
               regs_new ? "NEW" : regs_old ? "old" : "other", !dw ? "Canon's (not used)" : drec_ok ? "ours, as planned" : p == T4_OS_OURS ? "ours, WRONG" : "NOT ours",
               (int)MEM(0xFA28), (int)MEM(0xFA30), t4_os == 1 ? "log only" : os_bad ? "state MISMATCH" : "state as planned");
        if (t4_evft_run || t4_evfit_mode())   /* v5.93; v5.96 also the product EVF Fit */
            t4_log("EVF test after rebuild: P1 %s, S1 %s, Fit H %s, centre %s; our EVF record W %d H %d x %d y %d, ptr %s; V20 Den %d Num %d rows %d %d; H20 %d/%d px %d %d\n",
                   t4_evf_p1 > 0 ? "written" : t4_evf_p1 < 0 ? "REFUSED (record not Canon's)" : "not asked",
                   t4_evs1 == 2 ? "written" : t4_evft_run == 3 ? "NOT written" : "not asked",
                   t4_evsh == 2 ? "written" : t4_evfit_mode() ? "NOT written" : "not asked",
                   t4_evcen > 0 ? "written" : t4_evcen < 0 ? "REFUSED (record not Canon's)" : "not asked",
                   (int)t4_os_blob[0xA8 / 4], (int)t4_os_blob[0xAC / 4], (int)t4_os_blob[0xB8 / 4], (int)t4_os_blob[0xBC / 4], MEM(T4_OS_PTR) == T4_OS_OURS ? "ours" : "Canon's",
                   (int)MEM(0xE0F65BE4), (int)MEM(0xE0F65BE0), (int)MEM(0xE0F65BF4), (int)MEM(0xE0F65C04),
                   (int)MEM(0xE0F6142C), (int)MEM(0xE0F61430), (int)MEM(0xE0F61440), (int)MEM(0xE0F61458));
    }
    if (t4_wl >= 5)
    {   /* v5.80 letterbox verdict (read-only; desk 7 gates). S3: our display copy first, as the 3:2 stage */
        int rp = t4_os_repoint();
        if (rp) msleep(300);
        t4_wf_log("after rebuild");
        uint32_t p = MEM(T4_OS_PTR);
        const int dw = t4_wl_dw(t4_wl), ph = t4_wl_ph(t4_wl), pr = ph / 2 - 1;   /* Pary rows per division - 1 */
        const uint32_t nd = T4_WLN(t4_wl) ? 0x00010004 : 0x00200087;
        int sz_ok = MEM(T4_PDSTATE + 0x78) == T4_PDE0 && MEM(T4_MDSTATE + 0x24) == T4_MDE1 && MEM(T4_DSSIZE) == (uint32_t)dw && MEM(T4_DSSIZE + 4) == 2160
                    && (!t4_wl_pdsize_ok || (MEM(T4_PDSTATE + 0xB0) == (uint32_t)dw - 1 && MEM(T4_PDSTATE + 0xB4) == 2159));
        int k_ok = MEM(T4_PK) == (t4_wl >= 6 ? t4_wl_k(t4_wl) : 0);
        int py_ok = !T4_WLLB(t4_wl) || (MEM(0xD0455504) == nd && MEM(0xD045551C) == (uint32_t)pr << 16 && MEM(0xD045553C) == (uint32_t)pr << 16
                                  && MEM(0xD0455604) == ((uint32_t)pr << 16 | 0x1FF) && MEM(0xD045560C) == ((uint32_t)pr << 16 | 0x1FF));
        int dr_ok = !T4_WLLB(t4_wl) || (t4_os_wl && p == T4_OS_OURS && MEM(p + 0x3C) == (uint32_t)(682 - ph) / 2 && MEM(p + 0x2C) == (uint32_t)ph);
        int mw_ok = !t4_f1_run || (MEM(T4_F1_MW(4)) == 0x2800 && MEM(T4_F1_MW(5)) == 0x2800 && MEM(T4_F1_MW(6)) == 0x2800 && MEM(T4_F1_MW(7)) == 0x2800);
        if (!mw_ok) t4_log("WL verdict: F1 memif widths %x %x %x %x (want 2800)\n", (int)MEM(T4_F1_MW(4)), (int)MEM(T4_F1_MW(5)), (int)MEM(T4_F1_MW(6)), (int)MEM(T4_F1_MW(7)));
        wl_bad = !sz_ok || !k_ok || !py_ok || !dr_ok || !mw_ok;   /* v5.84: + the F1 window widths */
        t4_log("WL Opti regs: in %x k %x origin %x %x, rectangle %x %x %x %x\n", (int)MEM(0xD0450348), (int)MEM(0xD045034C),
               (int)MEM(0xD0450350), (int)MEM(0xD04505A0), (int)MEM(0xD0450098), (int)MEM(0xD045009C), (int)MEM(0xD04500A0), (int)MEM(0xD04500A4));
        t4_log("WL verdict (%s): sizes %s, k %s, Pary %s, display %s (ptr %x, repointed %d): %s\n", t4_wl_name(t4_wl), sz_ok ? "ok" : "BAD",
               k_ok ? "ok" : "BAD", !T4_WLLB(t4_wl) ? "-" : py_ok ? "NEW" : "BAD", !T4_WLLB(t4_wl) ? "-" : dr_ok ? "ours" : "BAD", (int)p, rp,
               wl_bad ? "state MISMATCH" : "state as planned");
    }
    if (t4_wl) t4_wl_log("after rebuild");   /* v5.79 */
    t4_log("after rebuild: MEM1 %dx%d (+18 %d, +1c %d), f2 %d, unit %x, live lv7 0x68 %x 0x69 %x\n", (int)m1w, (int)m1h,
           (int)MEM(T4_PATH + 0x18), (int)MEM(T4_PATH + 0x1c), (int)MEM(T4_PATH + 0x6c), (int)MEM(T4_UNIT),
           i68 >= 0 ? (int)l7[i68] : -1, i69 >= 0 ? (int)l7[i69] : -1);
    if (i69 >= 0 && (l7[i69] & 0x3fffff) == (o69t & 0x3fffff))
    {
        t4_log("live lv7 0x69 still Canon's after the rebuild (not written: v4.72)\n");
    }
    /* v4.63: camera v4.62 showed Canon's rebuild still used h 2214 (the record is read where the cpu0-only remap
     * doesn't reach, presumably cpu1). So program the size ourselves, as Canon's SAP block setup does: find the
     * {engine register, value} pairs that hold the 4K size word (h-1) << 16 | (w/2 - 1) << 1 in the block structs
     * (RAM 0x1af80..0x1b400, written by FUN_e06b92b4), write the +40-row value to register and struct, then
     * Mem1Path +0x1c (port 3 height, copied to +0x14 every frame by FUN_e0638b7a). Only at 10-bit. */
    int np = 0, nscaled = 0, stalled = 0;
    uint32_t *pa[16];
    const uint32_t v_old = ((T4_H - 1) & 0x3fff) << 16 | (((T4_W >> 1) - 1) & 0x3fff) << 1;
    const uint32_t v_new = ((T4_H + T4_DROWS - 1) & 0x3fff) << 16 | (((T4_W >> 1) - 1) & 0x3fff) << 1;
    for (uint32_t a = 0x1af80; a < 0x1b400; a += 4)
    {
        uint32_t r = MEM(a), v = MEM(a + 4);
        if (r < 0xD0400000 || r >= 0xD0500000 || (r & 3)) continue;
        if (v == v_old)
        {
            t4_log("  size pair at %x: reg %x = %x\n", (int)a, (int)r, (int)v);
            if (np < 16) pa[np++] = (uint32_t *)a;
        }
        else if (((v >> 16) & 0x3fff) == T4_H - 1 || ((v >> 16) & 0x3fff) == T4_H)
        {
            nscaled++;
            t4_log("  other pair with h at %x: reg %x = %x (not patched)\n", (int)a, (int)r, (int)v);
        }
    }
    t4_log("size pairs %x: %d found (other h pairs %d); new value %x\n", (int)v_old, np, nscaled, (int)v_new);
    int blocks_ok = np >= 3 && MEM(T4_PATH + 0x6c) == 0 && MEM(T4_PATH + 0x18) == T4_WSET && MEM(T4_PATH + 0x1c) == T4_H
                    && MEM(T4_STATE + 0xc) == 12;
    int blocks_on = 0;
    int rlo = T4_H + T4_DROWS - 14;
    uint32_t s1100 = t4_rowsum(1100), s2240 = t4_rowsum(rlo);
    if (0 && blocks_ok)   /* v4.64: never write the SAP size registers live (v4.63 froze the camera) */
    {
        uint32_t o = cli();
        for (int k = 0; k < np; k++) { uint32_t r = pa[k][0]; MEM(r) = v_new; pa[k][1] = v_new; }
        MEM(T4_PATH + 0x1c) = T4_H + T4_DROWS;
        sei(o);
        blocks_on = 1;
        t4_log("blocks + Mem1Path +1c written (%d regs)\n", np);
    }
    else t4_log("block patch skipped (pairs %d, f2 %d, +18 %d, +1c %d, mode %d)\n", np, (int)MEM(T4_PATH + 0x6c),
                (int)MEM(T4_PATH + 0x18), (int)MEM(T4_PATH + 0x1c), (int)MEM(T4_STATE + 0xc));
    /* frame interval and stall check (row 1100) + do the new rows get written (row 2240), 1.5 s */
    {
        uint32_t t0 = get_ms_clock(), last = s1100, last2 = s2240, lt = t0, nchg = 0, nchg2 = 0, maxgap = 0;
        while (get_ms_clock() - t0 < 1500)
        {
            t4_reflex(&narrowed, &reflex14);
            uint32_t sa = t4_rowsum(1100), sb = t4_rowsum(rlo), now = get_ms_clock();
            if (sa != last) { if (now - lt > maxgap) maxgap = now - lt; last = sa; lt = now; nchg++; }
            if (sb != last2) { last2 = sb; nchg2++; }
            if (t4_tap && now - lt > 1000) { stalled = 1; break; }
            msleep(2);
        }
        t4_log("row 1100 changed %d x, row %d changed %d x in 1.5 s (max gap %d ms)%s; MEM1 %dx%d\n", (int)nchg,
               rlo, (int)nchg2, (int)maxgap, stalled ? " STALLED" : "", (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14));
    }
    uint32_t m1h2 = MEM(T4_PATH + 0x14);
    if (t4_tap && t4_dump && !stalled && m1h2 == T4_H + T4_DROWS && MEM(T4_PATH + 0x6c) == 0)
    {
        /* v4.71: every 8th row of 0..2139 (whole-frame preview) + every row 2140..h-1 (old edge + new rows),
         * written in 16-row chunks (no big buffer) */
        int hh = T4_H + T4_DROWS, nsp = 2140 / 8, nct = hh - 2140, ok = 0;
        uint8_t *buf = fio_malloc(16 * T4_PITCHN);
        char fn[32]; snprintf(fn, sizeof(fn), T4_BIN, T4_DCOLS ? (int)T4_WN : hh, t4_r76 >= 0 ? "R" : T4_DCOLS ? (t4_lunits >= 0 ? "A" : "W") : T4_DHD ? "L" : t4_d68 ? "C" : "");
        FILE *f = buf ? FIO_CreateFile(fn) : 0;
        if (f)
        {
            uint32_t hdr[16] = { 0x4b344c54 /* "TL4K" */, T4_WN, hh, 10, T4_PITCHN, 0, 8, nsp, 2140, nct, 2 /* layout */ };
            FIO_WriteFile(f, hdr, 64);
            int tot = nsp + nct;
            for (int i = 0; i < tot; i += 16)
            {
                int n = MIN(16, tot - i);
                for (int k = 0; k < n; k++)
                {
                    int j = i + k, row = j < nsp ? j * 8 : 2140 + (j - nsp);
                    memcpy(buf + k * T4_PITCHN, (void *)(T4_MEM1 + row * T4_PITCHN), T4_PITCHN);
                }
                if (FIO_WriteFile(f, buf, n * (int)T4_PITCHN) != n * (int)T4_PITCHN) break;
                ok += n;
            }
            FIO_CloseFile(f);
            t4_log("saved %d of %d rows (every 8th of 0..2139, all of 2140..%d) to %s\n", ok, tot, hh - 1, fn);
        }
        else t4_log("row dump: no buffer or file\n");
        if (buf) fio_free(buf);
        snprintf(t4_result, sizeof(t4_result), "MEM1 %dx%d at 10-bit: rows saved", (int)T4_WN, (int)m1h2);
    }
    else if (t4_tap && !stalled && m1h2 == T4_H + T4_DROWS && MEM(T4_PATH + 0x6c) == 0)
        snprintf(t4_result, sizeof(t4_result), "%dx%d on", (int)T4_WN, (int)m1h2);
    else if (!t4_tap && (T4_DCOLS || T4_DHD)) snprintf(t4_result, sizeof(t4_result), "OK: survived +%d cols, HD +%d", T4_DCOLS, T4_DHD);
    else if (!t4_tap) snprintf(t4_result, sizeof(t4_result), "no tap: survived the taller rebuild (+1c %d)", (int)MEM(T4_PATH + 0x1c));
    else snprintf(t4_result, sizeof(t4_result), "%s MEM1 h %d, pairs %d", stalled ? "STALL," : "", (int)m1h2, np);
    if (blocks_on)
    {
        uint32_t o = cli();
        for (int k = 0; k < np; k++) { uint32_t r = pa[k][0]; MEM(r) = v_old; pa[k][1] = v_old; }
        if (MEM(T4_PATH + 0x1c) == T4_H + T4_DROWS) MEM(T4_PATH + 0x1c) = T4_H;
        sei(o);
        blocks_on = 0;
        msleep(200);
        t4_log("blocks reverted: MEM1 %dx%d, row 1100 %s\n", (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14),
               t4_rowsum(1100) != s1100 ? "moving" : "same");
    }

revert:
    /* 6. revert. v4.70: after a taller rebuild nothing is restored under the running taller path (v4.68 froze on
     * the live list, v4.69 on the init values); everything is restored at once while magnify is active, and the
     * magnify exit rebuilds normal 4K from Canon's values. Without a rebuild everything is inactive: restore now. */
    if (patched)
    {
        if (!rebuilt)
        {
            /* applied in magnify but no exit seen (cancel/timeout): the 4K path has not been rebuilt tall */
            t4_restore_all();
            patched = 0;
            t4_log("reverted now (no taller rebuild happened)\n");
        }
        else
        {
            t4_pend_all = 1;
            int hold = t4_hold && t4_tap && !stalled && MEM(T4_PATH + 0x14) == T4_H + T4_DROWS && MEM(T4_PATH + 0x6c) == 0;
            if (t4_persist_run && !hold) t4_suspend = 1;   /* came up wrong: no automatic retries */
            if (hold)
            {
                /* v4.75: keep the taller frame (10-bit, ML order) for Movie > RAW video; the recorder only flips the
                 * bit order for its encoder and leaves the tap on (tall4k_active). Ends with magnify, no time limit. */
                t4_ogbar_n = 0;
                t4_holding = 1; t4_nocancel = 1; t4_gm0 = CURRENT_GUI_MODE; held = 1;
                if (t4_og == 4) t4_log("OG Fit bars: setting %d (%d px of 720, 0 = off)\n", t4_ogbar, t4_ogbar ? 49 + t4_ogbar : 0);   /* v5.73 */
                t4_log("hold: Canon GUI mode %d\n", t4_gm0);
                t4_log("HOLD: taller 4K %dx%d stays on for recording; magnify x5 + exit ends it\n", (int)T4_WN, T4_H + T4_DROWS);
                t4_end_req = 0;
                if (t4_persist_run) t4_marker(0);
                if (t4_persist_run && t4_og_dflt_run)   /* v5.77: Open gate default 3:2 screen; longest ~38 chars */
                {
                    int ok32 = t4_og && !wf_bad && t4_os == 4 && !os_bad;
                    if (ok32) NotifyBox(4000, "%s, 3:2 screen%s", t4_picname(), t4_fast_sfx());
                    else
                    {
                        NotifyBox(8000, "3:2 screen off: %s", !t4_og ? (t4_wf_why[0] ? t4_wf_why : "refused") : wf_bad ? "Fill differs" : !t4_os ? (t4_os_why[0] ? t4_os_why : "refused") : "differs");
                        t4_log("OG 3:2 default: not as planned (og %d wf_bad %d os %d os_bad %d): centre view until 4K tall/wide changes\n", t4_og, wf_bad, t4_os, os_bad);
                        t4_og_dbad = t4_pmode_run;   /* the watcher in t4_cycle sees the change and switches to the centre view */
                    }
                }
                else if (t4_persist_run && t4_pmode_run == 5 && t4_ogv_run)   /* v5.72: longest 33 / 32 chars */
                {
                    if (!t4_og) NotifyBox(8000, "OG test refused: %s", t4_wf_why);
                    else if (t4_ogs_run && !wf_bad)   /* v5.74: longest "3:2 L0 log refused: display rec in RAM" 37 chars */
                    {
                        if (!t4_os) NotifyBox(8000, "3:2 %s refused: %s", t4_os_name(t4_ogs_run), t4_os_why[0] ? t4_os_why : "not Fill");
                        else NotifyBox(8000, "Fill + 3:2 %s: %s", t4_os_name(t4_os), t4_os == 1 ? "logged" : os_bad ? "differs, see log" : "on");
                    }
                    else NotifyBox(8000, "Open gate test %s: %s", t4_og_name(t4_og), wf_bad ? "BAD, off" : "on");
                    if (t4_og && wf_bad)
                    {   /* sizes did not come up as planned: leave the test through the normal switch (the watcher in
                         * t4_cycle sees the change and returns to the centre view) */
                        t4_log("OG view test: state mismatch, test set OFF (switching back to the centre view)\n");
                        t4_ogv = 0;
                    }
                }
                else if (t4_persist_run && t4_wl_dflt_run)   /* v5.82: Wide's default letterbox */
                {
                    if (t4_wl && !wl_bad) NotifyBox(4000, "%s, letterbox", t4_picname());
                    else if (!t4_wl && t4_wlt_sel == 11 && !strncmp(t4_wl_why, "F1", 2))
                    {   /* v5.84: F1 itself refused (code word / page): the 4096 letterbox needs no F1 */
                        t4_wl_dbad = 1;
                        NotifyBox(6000, "%s: 4096 letterbox next", t4_wl_why);
                        t4_log("WL default refused (%s): 4096 letterbox until 4K tall/wide changes\n", t4_wl_why);
                    }
                    else if (!t4_wl)
                    {   /* nothing applied: centre view now, retried at the next switch (no re-switch) */
                        NotifyBox(6000, "Letterbox off: %s", t4_wl_why);
                        t4_log("WL default refused (%s): centre view\n", t4_wl_why);
                    }
                    else
                    {   /* v5.84: 4320 -> 4096 letterbox -> centre view, until 4K tall/wide changes */
                        t4_wl_dbad = t4_wlt_sel == 11 ? 1 : 2;   /* the watcher sees the change and switches again */
                        NotifyBox(8000, "Letterbox differs: %s next", t4_wl_dbad == 1 ? "4096 px" : "centre view");
                        t4_log("WL default %s: not as planned: %s until 4K tall/wide changes\n", t4_wl_name(t4_wl),
                               t4_wl_dbad == 1 ? "4096 letterbox" : "centre view");
                    }
                }
                else if (t4_persist_run && t4_wlt_run)     /* v5.79: longest "Wide test PV1 refused: view test on" */
                {
                    if (t4_wl && wl_bad)
                    {   /* v5.80: leave through the normal switch (the watcher sees the change: plain Wide again) */
                        NotifyBox(8000, "Wide test %s: state MISMATCH, off", t4_wl_name(t4_wl));
                        t4_log("WL test: state mismatch, test set OFF (switching back to plain Wide)\n");
                        t4_wlt = 0;
                    }
                    else if (t4_wl) NotifyBox(6000, "Wide test %s on: wait for 'dump saved'", t4_wl_name(t4_wl));
                    else NotifyBox(8000, "Wide test %s refused: %s", t4_wl_name(t4_wlt_run), t4_wl_why);
                }
                else if (t4_persist_run && t4_view_run)    /* v5.14: say which view came up (<= ~40 chars) */
                    NotifyBox(5000, "%s, %s%s", t4_picname(), !t4_wf ? "centre view" : wf_bad ? "view BAD" : "whole view", t4_fast_sfx());
                else if (t4_persist_run) NotifyBox(4000, "%s%s", t4_picname(), t4_fast_sfx());   /* v5.18: recorded size, as in the menu */
                else NotifyBox(10000, "Taller 4K %dx%d ON: record now (LL 10-bit). End: Debug > End taller 4K", T4_W, T4_H + T4_DROWS);
            }
            else
            {
                t4_log("revert deferred until magnify is active\n");
                if (t4_auto) NotifyBox(5000, "4K height: back to normal 4K...");
                else NotifyBox(5000, "Taller 4K: magnify x5 and exit once more (restores normal 4K)");
            }
            t4_trace_ms = 3000;
            if (t4_persist_run && !hold) t4_marker(1);
            /* the hold wait has no time limit in practice (24 h); the marker goes on when the ending starts */
            rc = t4_cycle(hold ? 24 * 3600 * 1000 : 30000, &narrowed, &reflex14);
            t4_holding = 0; t4_nocancel = 0;
            if (hold) t4_log("HOLD ended (%s)\n", rc == 0 ? "magnify" : rc == 3 ? "4K path stopped" : "timeout");
            if (hold && t4_og == 4)
                t4_log("OG Fit bars: drawn %d x in this hold; last %d px at x %d and x %d, y %d, %d rows\n", t4_ogbar_n,
                       t4_ogbar_g[0], t4_ogbar_g[1], t4_ogbar_g[2], t4_ogbar_g[3], t4_ogbar_g[4]);
            if (rc == 3) snprintf(t4_result, sizeof(t4_result), "ended (LV left 4K)");
            else if (hold && rc == 0) snprintf(t4_result, sizeof(t4_result), "ended");
            t4_log("cycle 2: %s, MEM1 %dx%d, +1c %d\n", rc == 0 ? "done" : rc == 1 ? "cancelled" : rc == 3 ? "4K path stopped" : "timeout",
                   (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14), (int)MEM(T4_PATH + 0x1c));
            if (t4_pend_all)
            {
                t4_pend_all = 0;
                t4_log("not restored (no magnify seen): power-cycle the camera\n");
                snprintf(t4_result, sizeof(t4_result), "not restored: power-cycle the camera");
            }
            patched = 0;
        }
    }
out:
    if (raw && lv && MEM(T4_STATE + 0xc) == 12 && MEM(T4_PATH + 0x1c) != T4_H && MEM(T4_PATH + 0x1c) != 1496)
    {
        /* path still tall: stop the tap first, so no 14-bit frame of the taller size reaches MEM1 */
        call("lv_save_raw", 0); raw = 0;
        t4_tapunsafe = 1;               /* v5.121: RAW zebras / histogram must not switch it back on (rawlv_r.c) */
        t4_log("path still tall (+1c %d): tap stopped before restoring 14-bit; power-cycle advised\n", (int)MEM(T4_PATH + 0x1c));
    }
    if (packed)
    {
        /* pack back to Canon's default; width field back to what Canon set for this mode */
        uint32_t o2 = cli();
        if (MEM(T4_PATH + 0x18) == T4_WSET) MEM(T4_PATH + 0x18) = T4_W;
        MEM(T4_PATH + 0x6c) = orig_pack[2]; MEM(T4_PATH + 0x70) = orig_pack[3];
        sei(o2);
        msleep(100);
    }
    if (raw) call("lv_save_raw", 0);
    t4_log("end: %s; narrowed %d, 14-bit reflex %d; MEM1 %dx%d, +18 %d, f2 %d\n", t4_result, narrowed, reflex14,
           (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14), (int)MEM(T4_PATH + 0x18), (int)MEM(T4_PATH + 0x6c));
    if (t4_persist_run)
    {
        t4_marker(0);
        if (held) t4_c1retry = 0;
        if (!held && rc != 1 && t4_apply_fail && !t4_c1retry)
        {   /* v5.08: an occasional "cpu1 check failed" (2 of 8 Wide switches in v5.06, values already restored, still
             * in magnify): retry once automatically instead of pausing the mode */
            t4_c1retry = 1;
            t4_log("cpu1 check failed: retrying once\n");
        }
        else if (!held && rc != 1) t4_suspend = 1;   /* refused or came up wrong: no automatic retries until the mode changes */
        if (t4_key_pend) t4_log("key %x ended the taller frame\n", t4_key_pend);
        if (t4_suspend) NotifyBox(8000, "4K height paused: %s", t4_result);   /* v5.12: <= ~40 chars fit the R's screen */
    }
    else NotifyBox(8000, "4K height: %s", t4_result);
    t4_running = 0;
    if (t4_key_pend)
    {
        /* v4.79: the key that ended the taller frame (MENU / PLAY / Q) goes to Canon now */
        int k = t4_key_pend; t4_key_pend = 0;
        msleep(300);
        t4_log("re-sending key %x\n", k);
        fake_simple_button(k);
    }
}


/* v4.94 read-only width census (camera v4.93: +64 cols froze ~50-100 ms after the wider rebuild): record every word in
 * low RAM 0x1000..0x2400000 (mapped: TTBR0 core L1 0-32 MB, TTBR1 supersection 0x02) whose low or high 16 bits is a
 * 4K width encoding, then magnify x5 (auto) and log the ones that changed: mode-dependent width consumers. Then
 * magnify out. Writes nothing but the log (and Canon's own magnify). */
static const uint16_t t4_cw[] = { 4256, 4255, 4254, 4252, 4250, 4248, 4112, 4104, 4100, 8508, 8510, 8512, 2128, 2127, 5320, 3040 };
static int t4_cmatch(uint32_t v)
{
    uint16_t lo = v & 0xffff, hi = v >> 16;
    for (unsigned k = 0; k < sizeof(t4_cw) / 2; k++) if (lo == t4_cw[k] || hi == t4_cw[k]) return 1;
    return 0;
}
static volatile int t4_cs_running;
static void t4_census_task(void *unused)
{
    for (int k = 0; k < 100 && gui_menu_shown(); k++) msleep(100);
    t4_log("=== width census (v4.95) at %d ms: lv %d, mode %d, MEM1 %dx%d +18 %d\n", (int)get_ms_clock(), lv,
           (int)MEM(T4_STATE + 0xc), (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14), (int)MEM(T4_PATH + 0x18));
    const int NMAX = 6000;
    uint32_t *ad = malloc(NMAX * 8);
    if (!lv || gui_menu_shown() || MEM(T4_STATE + 0xc) != 12 || lv_dispsize != 1 || !ad)
    {
        t4_log("not started (needs 4K movie LV x1, menu closed; mem %d)\n", ad != 0);
        NotifyBox(5000, "Width census: needs 4K movie LV, menu closed");
        if (ad) free(ad);
        t4_cs_running = 0; return;
    }
    uint32_t *va = ad + NMAX;   /* second half: values */
    int n = 0, over = 0;
    uint32_t t0 = get_ms_clock();
    for (uint32_t a = 0x1010; a < 0x2400000 - 0x10; a += 4)   /* neighbours a-8..a+8 stay inside the mapped range */
    {
        if ((a & 0x3ffff) == 0x10) msleep(2);   /* v4.95: yield every 256 KB (v4.94: 3.5 s busy scan, magnify never came) */
        uint32_t v = MEM(a);
        if (!t4_cmatch(v)) continue;
        if ((a >= (uint32_t)ad && a < (uint32_t)(ad + 2 * NMAX))) continue;   /* our own table */
        if (n < NMAX) { ad[n] = a; va[n] = v; n++; } else over++;
    }
    t4_log("census 4K: %d hits (%d over the cap) in %d ms\n", n, over, (int)(get_ms_clock() - t0));
    msleep(1000);
    for (int tr = 0; tr < 3 && MEM(T4_STATE + 0xc) != 13; tr++)
    {
        t4_zoom(5);   /* v4.95: retried (v4.94: the one request was ignored, mode stayed 12) */
        for (int k = 0; k < 150 && MEM(T4_STATE + 0xc) != 13; k++) msleep(20);
        t4_log("magnify request %d: mode %d, lv_dispsize %d\n", tr + 1, (int)MEM(T4_STATE + 0xc), lv_dispsize);
    }
    if (MEM(T4_STATE + 0xc) != 13)
    {
        t4_log("census: magnify not reached, no comparison\n");
        NotifyBox(6000, "Width census: magnify didn't come on (no result)");
        free(ad); t4_cs_running = 0; return;
    }
    msleep(1500);
    int m = (int)MEM(T4_STATE + 0xc), nch = 0;
    t4_log("magnify: mode %d, MEM1 %dx%d +18 %d\n", m, (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14), (int)MEM(T4_PATH + 0x18));
    for (int i = 0; i < n; i++)
    {
        uint32_t now = MEM(ad[i]);
        if (now == va[i]) continue;
        nch++;
        uint32_t a = ad[i];
        t4_log("  chg %08x: %x -> %x | %x %x [%x] %x %x\n", (int)a, (int)va[i], (int)now, (int)MEM(a - 8), (int)MEM(a - 4),
               (int)now, (int)MEM(a + 4), (int)MEM(a + 8));
    }
    t4_log("census: %d of %d changed in magnify (mode %d)\n", nch, n, m);
    t4_zoom(1);
    for (int k = 0; k < 150 && !(MEM(T4_STATE + 0xc) == 12 && lv_dispsize == 1); k++) msleep(20);
    msleep(1500);
    int back = 0;
    for (int i = 0; i < n; i++) if (MEM(ad[i]) != va[i]) back++;
    t4_log("back in 4K: mode %d, %d of %d still differ from the first 4K scan\n", (int)MEM(T4_STATE + 0xc), back, n);
    free(ad);
    NotifyBox(8000, "Census: %d changed", nch);
    t4_cs_running = 0;
}
static void t4_cselect(void *priv, int delta)
{
    if (t4_running || t4_cs_running) { NotifyBox(2000, "Taller 4K test already running"); return; }
    if (t4_pmode) { NotifyBox(3000, "Set 4K tall/wide (R) OFF first"); return; }
    t4_cs_running = 1;
    task_create("t4census", 0x1e, 0x1000, t4_census_task, 0);
    NotifyBox(4000, "Width census: close the ML menu to start");
}
static void t4_wselect(void *priv, int delta)
{
    /* v4.93: Debug > Taller 4K tests > Wider 4K, no raw tap: +64 columns, normal height, no tap (Global Draw OFF).
     * v4.96: priv 1 = "Longer line, no raw tap" (HD +16, width unchanged), 2 = wider +64 with HD +16 (blank kept) */
    int v = priv ? *(int *)priv : 2;
    if (t4_running) { NotifyBox(2000, "Taller 4K test already running"); return; }
    if (t4_pmode) { NotifyBox(3000, "Set 4K tall/wide (R) OFF first"); return; }
    t4_persist_run = 0; t4_dump = 0; t4_tap = 0; t4_hold = 0;   /* v4.98: never hold a test width */
    t4_drows = 0; t4_dcols = (v == 1 || v == 5) ? 0 : (v == 4 || v == 6) ? 56 : 64; t4_dhd = 16;
    if (v == 7) t4_dcols = 0;                            /* v5.01 W4a: longer line, normal width, 0x76 = 0xaa (left half) */
    if (v == 8) t4_dcols = 56;                           /* v5.01 W4b: v5.00 aligned +56 + 0x76 = 0x00 (full width) */
    t4_lunits = (v == 6 || v == 8) ? 6 : -1;             /* v5.00: +56 with the start on a 12-px boundary (372 * 4) */
    t4_runits = -1;
    t4_r76 = v == 7 ? 0xaa : v == 8 ? 0x00 : -1;
    if (v == 9)                                          /* v5.02 W4c: window 351..1430 (+216), MEM1 4480, HD 1500, 0x76 0 */
    { t4_dcols = 224; t4_dhd = 56; t4_lunits = 27; t4_runits = 27; t4_r76 = 0; }
    if (v >= 3) { t4_tap = 1; t4_dump = 1; }   /* v4.98: tapped +64 -> T4_4320W.BIN; v4.99: +56 -> T4_4312W.BIN */
    t4_d68 = 0; t4_d69 = 0;
    t4_running = 1;
    task_create("tall4k", 0x1d, 0x1000, t4_task, 0);
    NotifyBox(4000, v == 1 ? "Longer line: close the ML menu to start" : v == 3 ? "Wider 4K +64 (raw tap): close the ML menu" : v == 4 ? "Wider 4K +56 (raw tap): close the ML menu" : v == 5 ? "Longer line (raw tap): close the ML menu" : v == 6 ? "Wider +56, 12-px start (raw tap): close the ML menu" : v == 7 ? "Sensor 0x76 left half (raw tap): close the ML menu" : v == 8 ? "Wider +56, 0x76 full (raw tap): close the ML menu" : v == 9 ? "Wider 4K 4480 (raw tap): close the ML menu" : "Wider 4K +64: close the ML menu to start");
}
static void t4_select(void *priv, int delta)
{
    if (t4_running) { NotifyBox(2000, "Taller 4K test already running"); return; }
    if (t4_pmode) { NotifyBox(3000, "Set Taller 4K mode OFF first"); return; }
    t4_persist_run = 0; t4_dump = 1;
    t4_tap = priv ? *(int *)priv : 1;
    t4_drows = t4_steps[(t4_sel >= 0 && t4_sel <= 4) ? t4_sel : 0];
    t4_dcols = 0; t4_dhd = 0; t4_lunits = -1; t4_runits = -1; t4_r76 = -1;
    t4_d68 = 0; t4_d69 = t4_drows / 2;
    t4_running = 1;
    task_create("tall4k", 0x1d, 0x1000, t4_task, 0);
    NotifyBox(4000, "Taller 4K: close the ML menu to start");
}

static MENU_UPDATE_FUNC(t4_update)
{
    if (t4_running) MENU_SET_VALUE("RUNNING");
    else if (t4_result[0]) MENU_SET_VALUE("last: %s", t4_result);
    else MENU_SET_VALUE("OFF");
}

/* v4.77: Debug > Auto magnify test: no patches; ML requests magnify x5 and back via PROP_LV_DISPSIZE (first runtime
 * use on the R) and logs Canon's mode / MEM1 every 50 ms around each request. */
static volatile int t4_zt_running;
#if defined(R_TESTS)   /* v4.88 cleanup: Debug test tool, not built in the camera build */
static void t4_zt_watch(int ms, int want)
{
    uint32_t t0 = get_ms_clock(), tl = 0; int last = -1, lastd = -1;
    while (get_ms_clock() - t0 < (uint32_t)ms)
    {
        int m = MEM(T4_STATE + 0xc), d = lv_dispsize;
        if (m != last || d != lastd || get_ms_clock() - tl > 500)
        {
            tl = get_ms_clock();
            t4_log("  +%d ms: mode %d, lv_dispsize %d (%x/%x), MEM1 %dx%d, +18 %d\n", (int)(tl - t0), m, d, (int)t4_dz[0], (int)t4_dz[1],
                   (int)MEM(T4_PATH + 0x10), (int)MEM(T4_PATH + 0x14), (int)MEM(T4_PATH + 0x18));
            last = m; lastd = d;
        }
        if (m == want && d == (want == 13 ? 5 : 1) && get_ms_clock() - t0 > 1500) break;
        msleep(20);
    }
}
static void t4_zt_task(void *unused)
{
    for (int k = 0; k < 100 && gui_menu_shown(); k++) msleep(100);
    t4_log("=== auto magnify test (v4.78) at %d ms: lv %d, mode %d, lv_dispsize %d, prop %x/%x len %d (%d updates)\n",
           (int)get_ms_clock(), lv, (int)MEM(T4_STATE + 0xc), lv_dispsize, (int)t4_dz[0], (int)t4_dz[1], (int)t4_dz_len,
           (int)t4_dz_n);
    if (!lv || gui_menu_shown() || MEM(T4_STATE + 0xc) != 12 || lv_dispsize != 1)
    {
        t4_log("not started (needs 4K movie LV, not magnified, menu closed)\n");
        NotifyBox(5000, "Auto magnify test: needs 4K movie LV, menu closed");
        t4_zt_running = 0; return;
    }
    t4_zoom(5); t4_zt_watch(5000, 13);
    int in = MEM(T4_STATE + 0xc) == 13;
    msleep(1000);
    t4_zoom(1); t4_zt_watch(5000, 12);
    int out = MEM(T4_STATE + 0xc) == 12 && lv_dispsize == 1;
    t4_log("auto magnify test: in %s, out %s\n", in ? "OK" : "NO", out ? "OK" : "NO");
    NotifyBox(6000, "Auto magnify test: in %s, out %s", in ? "OK" : "NO", out ? "OK" : "NO");
    t4_zt_running = 0;
}
static MENU_SELECT_FUNC(t4_zt_select)
{
    if (t4_zt_running || t4_running) return;
    t4_zt_running = 1;
    task_create("t4zoom", 0x1d, 0x1000, t4_zt_task, 0);
    NotifyBox(4000, "Auto magnify test: close the ML menu to start");
}
#endif
extern int rawrec_running(void);
static MENU_SELECT_FUNC(t4_end_select)
{
    if (!t4_holding) { NotifyBox(3000, "Taller 4K is not on"); return; }
    if (rawrec_running()) { NotifyBox(3000, "Stop recording first"); return; }
    if (t4_persist_run) t4_pmode = 0;      /* v4.79: in the persistent mode End = mode OFF */
    t4_end_req = 1;
    NotifyBox(4000, "Taller 4K: close the ML menu, normal 4K follows");
}

/* v4.79: key hook (rectest_r.c handle_rawrec_keys calls this first). While the taller frame is held: MENU, PLAY
 * and Q/SET would open Canon screens where movie size / frame rate can change (a 4K rebuild at 29.97p with the
 * taller values can't fit the frame time), so they end the taller frame first and are re-sent after it. Canon's
 * own REC is blocked unless Movie > RAW video (R) is on. While recording, MENU/PLAY/Q are blocked. */
extern int rawrec_on(void);
int tall4k_keys(int k)
{
    if (gui_menu_shown()) return 1;
    if (t4_running && t4_persist_run && !t4_holding && (k == BGMT_MENU || k == BGMT_PLAY || k == BGMT_PRESS_SET || k == 0x20))
    { NotifyBox(2000, "4K height: switching, wait"); return 0; }   /* never open Canon screens mid-switch */
    if (k == 0x20 && !t4_running && t4_soon)
    { NotifyBox(2000, "4K height: switching, wait"); return 0; }   /* v4.86: REC hit the switch in v4.85 */
    if (!t4_holding) return 1;
    if (k == 0x20 && !rawrec_on()) { NotifyBox(3000, "REC: turn on Movie > 4K tall/wide (R)"); return 0; }
    if (k != BGMT_MENU && k != BGMT_PLAY && k != BGMT_PRESS_SET) return 1;
    if (rawrec_running() || RECORDING) { NotifyBox(2000, "Stop recording first"); return 0; }
    if (!t4_key_pend)
    {
        t4_key_pend = k; t4_end_req = 1;   /* logged by the t4 task (no card writes from the GUI task) */
        NotifyBox(3000, "4K height: back to normal 4K...");
    }
    return 0;
}

/* v4.79 watcher: switches on when Taller 4K mode is set and 4K 23.98/24p movie LV has been idle for 2 s.
 * v4.81: a tick called every 250 ms from rectest's rr_status task instead of a task of its own: v4.79/v4.80's
 * permanent "t4watch" task gave Err 70 at every boot (KerTask.c:207 in module_task = task creation failed: the
 * DryOS task limit; heap was fine at 488 KB). The switching task exists only while a switch / hold runs. */
extern int ml_started;
static void t4_persist_task(void *unused)
{
    t4_task(0);                             /* until the taller frame ends */
    t4_persist_run = 0;
}
void tall4k_tick(void)
{
    static int booted, last_mode, lastwhy = -1;
    static uint32_t t_start, idle_since, t_end;
    if (!ml_started) return;
    if (!t_start) { t_start = get_ms_clock(); return; }
    if (!booted)
    {
        if (get_ms_clock() - t_start < 2000) return;
        booted = 1;
        uint32_t sz = 0;
        if (FIO_GetFileSize(T4_PND, &sz) == 0)
        {
            t4_log("=== boot: crash marker found (camera stopped during a switch): Taller 4K mode was %d, now OFF\n", t4_pmode);
            FIO_RemoveFile(T4_PND);
            t4_pmode = 0;
            NotifyBox(10000, "4K height OFF: froze at last switch");
        }
        last_mode = t4_pmode;
    }
    if (t4_pmode != last_mode) { last_mode = t4_pmode; t4_suspend = 0; t4_c1retry = 0; idle_since = 0; }
    t4_soon = 0;
    if (t4_running) { t_end = get_ms_clock(); idle_since = 0; return; }
    if (!t4_pmode || t4_suspend || t4_zt_running || fro_busy()) { idle_since = 0; return; }   /* v5.119: fast readout (normal 4K) still ending */
    if (get_ms_clock() - t_end < 1000) { idle_since = 0; t4_soon = !t4_holding; return; }
    int slot = (int)MEM(T4_SDRV + 0x70);
    int why = !lv ? 1 : MEM(T4_STATE + 0xc) != 12 ? 2 : (slot != 4 && (slot != 9 || t4_pmode == 3 || t4_pmode == 4)) ? 3 : CURRENT_GUI_MODE ? 100 + CURRENT_GUI_MODE
              : gui_menu_shown() ? 4 : rawrec_running() ? 5 : lv_dispsize != 1 ? 6 : !rawrec_on() ? 8 : 0;   /* v5.23: 8 = RAW video OFF; v5.121: 7 (Global Draw on) gone, riz */
    if (why)
    {
        /* log once per value why it isn't switching (is idle LV GUI mode 0 on the R?) */
        if (why != lastwhy && why != 5) t4_log("mode watcher: waiting (%d)\n", why);   /* 5 = recording: no card writes */
        lastwhy = why;
        idle_since = 0; return;
    }
    lastwhy = 0;
    t4_soon = 1;
    if (!idle_since) { idle_since = get_ms_clock(); return; }
    if (get_ms_clock() - idle_since < 2000) return;
    idle_since = 0;
    t4_persist_run = 1; t4_dump = 0; t4_tap = 1; t4_hold = 1; t4_auto = 1; t4_place = 1; t4_dcols = 0; t4_dhd = 0; t4_lunits = -1; t4_runits = -1; t4_r76 = -1;
    t4_pmode_run = t4_pmode;
    t4_preview_run = t4_preview;
    t4_wlv_run = t4_wlv;
    t4_view_run = t4_view;
    if (t4_pmode != t4_og_dbad) t4_og_dbad = 0;   /* v5.77: leaving the mode retries the 3:2 default next time (v5.78: per mode) */
    t4_ogv_run = t4_ogv_eff();              /* v5.72; v5.77 Open gate default Fill */
    t4_ogs_run = t4_ogs_eff();              /* v5.74; v5.77 Open gate default S2 */
    t4_evft_run = t4_evft; t4_evf_p1 = 0; t4_evcen = 0;   /* v5.93; v5.95 */
    t4_og_dflt_run = ((t4_pmode == 5 && !t4_ogv && !t4_ogs) || t4_pmode == 2) && t4_ogv_run == 3;   /* v5.78: Tall too */
    t4_drows = t4_pmode == 4 ? 264 : t4_pmode == 3 ? 0 : (t4_pmode == 2 || t4_pmode == 5) ? 480 : 200;   /* v5.05: 4 = wide 16:9; v5.70: 5 = Tall */
    if (t4_pmode == 3 || t4_pmode == 4)
    {   /* v5.03: 4K frame height "Wide 4480x2214" = the camera-verified v5.02 set (desk W4c): sensor window 351..1430
         * (+216 px), MEM1 / receiver 4480, line HD 1500, VD 1390 (23.98p), blank 167, sensor 0x76 0 (whole row) */
        t4_dcols = 224; t4_dhd = 56; t4_lunits = 0; t4_runits = 54; t4_r76 = 0;
        /* v5.17: window 378..1457 (Canon's 4K start kept, all 216 extra px on the right) = v5.16 Wide AF test V2,
         * camera-verified 2026-11-27 (AF locks; centred 351..1430 broke dual-pixel AF, desk D5) */
    }
    t4_aft_run = t4_aft;
    t4_fast_req = t4_fast_want(); t4_fast = 0;   /* v5.119: planned in t4_task */
    if (t4_pmode != 3) t4_wl_dbad = 0;      /* v5.82: leaving Wide retries the letterbox default */
    t4_wlt_sel = t4_wlt_eff();              /* v5.79; v5.82: F1 tests run as stage 1 / 7 with t4_f1_run */
    t4_f1_run = t4_wlt_sel == 10 || t4_wlt_sel == 11;
    t4_f2_run = t4_wlt_sel == 12 || t4_wlt_sel == 13;   /* v5.83 */
    t4_p1_run = t4_wlt_sel == 14;                       /* v5.85: P1 = F1 + S3 + HIVSHD 67 nodes */
    if (t4_p1_run) t4_f1_run = 1;
    t4_wlt_run = (t4_wlt_sel == 10 || t4_wlt_sel == 12) ? 1 : (t4_wlt_sel == 11 || t4_wlt_sel == 13 || t4_wlt_sel == 14) ? 7 : t4_wlt_sel;
    t4_wl_dflt_run = !t4_wlt && (t4_wlt_sel == 11 || t4_wlt_sel == 8);   /* v5.84: 4320 (F1 + S3), or 4096 after a failure */
    if (t4_wlt_run == 4) t4_r76 = 0;        /* PV1: 16:9 + sensor 0x76 = 0 (the v5.16 V1 word, existing apply / restore) */
    t4_d68 = 0; t4_d69 = t4_drows / 2;
    t4_running = 1;
    task_create("tall4k", 0x1d, 0x1000, t4_persist_task, 0);
}

/* v5.09: frame guide. Canon's live view always shows a fixed 3840x2160 window of the frame at 1:1 (valid-area cut
 * 3848x2166; its height word is ignored, lv-survey v4.91, and Canon's path has no scaling field, wider-desk D1), so in
 * the taller / wide heights the recording reaches past the screen edges. A small map in a corner of the image: yellow =
 * recorded picture (MLV active area), white = what the screen shows, with the picture size and the pixels recorded
 * beyond the screen per side. Draw-only on ML's layer; no Canon state is touched. Ticked every 250 ms from rectest's
 * rr_mark task (no task of its own: DryOS task limit). Redrawn when its corner pixel is gone (menu, NotifyBox, clear)
 * and every 4 s while idle; while recording only the pixel check runs. */
#include "bmp.h"
#include "vram.h"
CONFIG_INT("t4.guide", t4_guide, 1);    /* 0 OFF, 1 bottom left, 2 bottom right, 3 top left, 4 top right */
#define T4G_W 144
static int t4g_margin(int v, int dim, int len)
{
    int m = (v * len + dim / 2) / dim;
    if (v > 8 && m < 4) m = 4;          /* something is outside: keep a visible gap inside the 2-px border */
    return m < 2 ? 2 : m;
}
/* v5.73: black side bars of the Open gate Fit view. Same rules as the guide: draw-only on ML's layer, redrawn when a
 * probe pixel is gone, no logging here (rr_mark task). Returns the bar width while the bars are up, else 0. */
static int t4_ogbars_tick(int menu)
{
    static int drawn, bx0, bx1, by, bw, bh;
    if (menu) { drawn = 0; return 0; }
    int want = t4_og == 4 && t4_ogbar > 0 && t4_holding && lv && lv_dispsize == 1 && DISPLAY_IS_ON && bmp_vram();
    int w = 0, x0 = 0, x1 = 0, y = 0, h = 0;
    if (want)
    {
        get_yuv422_vram();              /* refreshes os (panel / EVF image area) */
        w = (49 + t4_ogbar) * (os.x_max - os.x0) / 720; x0 = os.x0; x1 = os.x_max - w; y = os.y0; h = os.y_max - os.y0;
        if (w < 2 || h < 4 || x0 < 0 || y < 0 || x1 + w > 720 || y + h > 480 || x1 < x0 + w) want = 0;
    }
    if (drawn && (!want || x0 != bx0 || x1 != bx1 || y != by || w != bw || h != bh))
    {
        bmp_fill(COLOR_EMPTY, bx0, by, bw, bh); bmp_fill(COLOR_EMPTY, bx1, by, bw, bh);
        drawn = 0;
    }
    if (!want) return 0;
    if (drawn && bmp_getpixel(x0 + 1, y + 1) == COLOR_BLACK && bmp_getpixel(x0 + 1, y + h / 2) == COLOR_BLACK
        && bmp_getpixel(x1 + 1, y + h / 2) == COLOR_BLACK && bmp_getpixel(x1 + w - 2, y + h - 2) == COLOR_BLACK) return w;
    bmp_fill(COLOR_BLACK, x0, y, w, h); bmp_fill(COLOR_BLACK, x1, y, w, h);
    bx0 = x0; bx1 = x1; by = y; bw = w; bh = h; drawn = 1;
    t4_ogbar_g[0] = w; t4_ogbar_g[1] = x0; t4_ogbar_g[2] = x1; t4_ogbar_g[3] = y; t4_ogbar_g[4] = h; t4_ogbar_n++;
    return w;
}

void tall4k_guide_tick(void)
{
    static int drawn, gx, gy, gw, gh, tick;
    static uint32_t sig;
    tick++;
    const int obw = t4_ogbars_tick(gui_menu_shown());   /* v5.73: Fit side bars first; the guide moves inside them */
    if (gui_menu_shown()) { drawn = 0; return; }   /* the ML menu owns the screen and clears it when it closes */
    int want = t4_guide && t4_holding && lv && lv_dispsize == 1 && DISPLAY_IS_ON && bmp_vram();
    if (!want)
    {
        if (drawn) bmp_fill(COLOR_EMPTY, gx, gy, gw, gh);
        drawn = 0;
        return;
    }
    /* recorded picture = MLV active area (rectest_r.c); screen = Canon's 3840x2160, centred like the mode places it */
    int pw = T4_DCOLS ? 4320 : 4104, ph = 2168 + (int)T4_DROWS;   /* v5.18: 4104 = 4112 minus the 8 pad columns */
    if (t4_persist_run && t4_pmode_run == 1) ph = 2312;
    if (t4_persist_run && t4_pmode_run == 4) ph = 2430;
    int sw = 3840, sh = 2160;
    int sx = (pw - sw) / 2, sy = t4_place ? (ph - sh) / 2 : 0;
    if (T4_DCOLS)
    {   /* v5.16: screen = MEM1 cols x + 4 .. (valid-area x), picture = MEM1 cols 144.. (Wide AF test V2: x 272 -> 132) */
        int vx = t4_wlv_run == 2 ? 272 + 4 * (int)T4_LU : t4_wlv_run == 3 ? (int)((272 + 4 * T4_LU + 15) & ~15u) : 272;
        sx = vx + 4 - 144;
    }
    if (t4_wf) { sx = t4_wf_x + 4 - 144; sy += (sh - 2304) / 2; sw = 4096; sh = 2304; }   /* v5.14 whole-frame view: develop = cut x + 4 (v5.17: from the cut, not the centre view) */
    if (t4_persist_run && t4_pmode_run == 5) { sx -= 112; sy -= 44; pw = 3840; ph = 2560; }   /* v5.70 open gate: picture = Tall active area from (112, 44), rectest_r.c */
    /* v5.72 Open gate view tests: T0 = recorded cols 0..3839, rows 200..2359; Fill / Fit = rows 20..2539 (P0: centre view) */
    if (t4_og >= 2) { sx = 0; sy = t4_og == 2 ? 200 : 20; sh = t4_og == 2 ? 2160 : 2520; }
    if (t4_og >= 3 && t4_pmode_run == 2) { sx = t4_og_x + 4 - 144; sy = (ph - 2520) / 2; }   /* v5.78 Tall: 132 / 64 */
    if (t4_wl >= 2 && t4_wl <= 5) sx = T4_WL_X + 4 - 144;                       /* v5.79 P / P16 / PV1, v5.80 S1: 240 */
    if (t4_wl == 6 || t4_wl == 7) { sx = 0; sw = 4320; sy = 4; sh = 2160; }       /* v5.80 S2 / S3: whole width, rows 50..2209 */
    if (T4_WLN(t4_wl)) { sx = t4_wl_sx(t4_wl) + 4 - 144; sw = 4096; sy = 4; sh = 2160; }   /* v5.81 N: 112 / 0 */
    const int big = t4_wf || t4_og >= 3 || t4_wl >= 6;    /* the white frame sits on the yellow one (v5.81: N too) */
    int l = MAX(sx, 0), r = MAX(pw - sw - sx, 0), t = MAX(sy, 0), b = MAX(ph - sh - sy, 0);
    get_yuv422_vram();                  /* refreshes os (panel / EVF image area) */
    int w = T4G_W, h = (T4G_W * ph / pw + 1) & ~1;
    int x = (t4_guide == 2 || t4_guide == 4) ? os.x_max - w - 8 - obw : os.x0 + 8 + obw;
    /* v5.19+ (v5.20): keep clear of Canon's movie LV icons (phone photo 2026-11-27, 720x480 layer): bottom bar boxes from
     * row ~416 (the guide at y_max - 8 overlapped "1/50"), magnify icon at the right rows ~373..411, Q / clock at the top
     * rows ~10..60. Bottom left ends 40 rows above the picture bottom, bottom right 76, top corners start 32 below. */
    int y = t4_guide >= 3 ? os.y0 + 32 : os.y_max - h - (t4_guide == 2 ? 76 : 40);
    if (x < 0 || y < 0 || x + w > 720 || y + h > 480) return;
    uint32_t s = (uint32_t)pw + (uint32_t)ph * 5000u + (uint32_t)(l * 7 + t * 13 + x * 31 + y * 101 + sw * 3) * 25000000u;
    if (drawn && s == sig && bmp_getpixel(x, y) == COLOR_YELLOW && (rawrec_running() || tick % 16)) return;
    if (drawn && s != sig) bmp_fill(COLOR_EMPTY, gx, gy, gw, gh);
    bmp_fill(COLOR_BLACK, x, y, w, h);
    bmp_draw_rect(COLOR_YELLOW, x, y, w, h);
    bmp_draw_rect(COLOR_YELLOW, x + 1, y + 1, w - 2, h - 2);
    int ix = x + t4g_margin(l, pw, w), ix1 = x + w - t4g_margin(r, pw, w);
    int iy = y + t4g_margin(t, ph, h), iy1 = y + h - t4g_margin(b, ph, h);
    bmp_draw_rect(COLOR_WHITE, ix, iy, ix1 - ix, iy1 - iy);
    char ln[3][28];
    snprintf(ln[0], sizeof(ln[0]), "%dx%d", pw, ph);
    /* v5.13: sides within 1 px share a line (camera v5.12: "T+243 B+244" was too wide and the line was dropped) */
    if (ABS(l - r) <= 1) snprintf(ln[1], sizeof(ln[1]), "L/R +%d", MIN(l, r)); else snprintf(ln[1], sizeof(ln[1]), "L%d R%d", l, r);
    if (ABS(t - b) <= 1) snprintf(ln[2], sizeof(ln[2]), "T/B +%d", MIN(t, b)); else snprintf(ln[2], sizeof(ln[2]), "T%d B%d", t, b);
    const int f = FONT(FONT_MONO_20, COLOR_WHITE, COLOR_BLACK), fh = fontspec_height(f);
    /* whole-frame view: the white frame sits on the yellow one (16:9), so the text is fitted to the yellow box and
     * the white frame drawn again over it */
    int tx0 = big ? x + 4 : ix, tx1 = big ? x + w - 4 : ix1, ty0 = big ? y + 4 : iy, ty1 = big ? y + h - 4 : iy1;
    for (int k = 0; k < 3; k++)
    {
        int tw = bmp_string_width(f, ln[k]);
        if (tw > tx1 - tx0 - 4 || 3 * fh > ty1 - ty0 - 4) continue;     /* never draw over the yellow frame */
        bmp_printf(f, (tx0 + tx1 - tw) / 2, (ty0 + ty1 - 3 * fh) / 2 + k * fh, "%s", ln[k]);
    }
    if (big) bmp_draw_rect(COLOR_WHITE, ix, iy, ix1 - ix, iy1 - iy);
    gx = x; gy = y; gw = w; gh = h; sig = s; drawn = 1;
}

MENU_UPDATE_FUNC(tall4k_height_update)
{
    /* v4.85: Movie > RAW video (R) > 4K frame height (was Debug > Taller 4K mode, v4.79-v4.84); v5.67: Movie > 4K tall/wide (R) */
    if (!t4_pmode) return;
    if (t4_holding && t4_persist_run) MENU_SET_RINFO("ON");
    else if (t4_suspend) MENU_SET_RINFO("paused");
    else MENU_SET_RINFO("waiting");
    if (!rawrec_on()) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Only with 4K tall/wide (R) ON: Canon video stays normal 4K.");
    else if (t4_suspend && t4_nomag[0]) MENU_SET_WARNING(MENU_WARN_ADVICE, "Paused: %s. AF method 1-point AF? Then OFF and back.", t4_nomag);
    else if (t4_suspend) MENU_SET_WARNING(MENU_WARN_ADVICE, "Paused (%s): set OFF and back to retry.", t4_result[0] ? t4_result : "failed switch");
    else if (is_continuous_af()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Movie Servo AF is on: Canon may refuse the zoom the switch needs. Set Disable.");
    else if (t4_pmode == 5) MENU_SET_WARNING(MENU_WARN_INFO, "Open gate: Tall readout, records the centre 3840x2560 (3:2). 23.98p only.");
    else if (t4_pmode == 2) MENU_SET_WARNING(MENU_WARN_INFO, "Tall: LCD shows 3840x2520 of 4104x2648 in 3:2 (Frame guide: the rest).");
    else if (t4_pmode == 3) MENU_SET_WARNING(MENU_WARN_INFO, "Wide: 23.98p only. LCD: letterbox of the whole 4320 px (Frame guide).");
    else if (t4_pmode >= 3) MENU_SET_WARNING(MENU_WARN_INFO, "Wide: 23.98p only. The extra width is recorded right of the screen (Frame guide).");
    else MENU_SET_WARNING(MENU_WARN_INFO, "Switches by itself ~2 s after idle 4K 23.98p movie LV (zooms in/out once).");
}

MENU_UPDATE_FUNC(tall4k_view_update)
{
    /* v5.14: Movie > RAW video (R) > Screen view */
    if (t4_ogv && t4_pmode == 5) { MENU_SET_WARNING(MENU_WARN_INFO, "Open gate view test is set: it replaces this setting."); return; }
    if (t4_pmode == 5)
    {   /* v5.77 */
        if (t4_holding && t4_persist_run && t4_lcd32_on()) MENU_SET_RINFO("3:2");
        MENU_SET_WARNING(MENU_WARN_INFO, t4_og_dbad == 5 ? "Open gate: 3:2 screen failed this time, centre view (see TALL4K.TXT)." : "Open gate: always the whole 3:2 frame on the LCD (not this setting).");
        return;
    }
    if (t4_pmode == 2)
    {   /* v5.78 */
        if (t4_holding && t4_persist_run && t4_lcd32_on()) MENU_SET_RINFO("3:2");
        MENU_SET_WARNING(MENU_WARN_INFO, t4_og_dbad == 2 ? "Tall: 3:2 screen failed this time, centre view (see TALL4K.TXT)." : "Tall: always 3:2 on the LCD, 94 pct x 95 pct of it (not this setting).");
        return;
    }
    if (t4_pmode == 3 && !t4_wlt)
    {   /* v5.82 */
        if (t4_holding && t4_persist_run && t4_lcdwl_on()) MENU_SET_RINFO("Letterbox");
        MENU_SET_WARNING(MENU_WARN_INFO, t4_wl_dbad == 1 ? "Wide: 4320 letterbox failed this time, 4096 px (see TALL4K.TXT)." : t4_wl_dbad ? "Wide: letterbox failed this time, centre view (see TALL4K.TXT)." : "Wide: LCD letterbox of the whole 4320 px (not this setting).");
        return;
    }
    if (!t4_view) return;
    if (!t4_pmode) MENU_SET_WARNING(MENU_WARN_INFO, "Used when 4K tall/wide (R) is 16:9 or Wide 16:9 (23.98p).");
    else if (t4_holding && t4_persist_run && t4_wf) MENU_SET_RINFO("ON");
    else if (t4_holding && t4_persist_run && t4_wf_why[0]) MENU_SET_WARNING(MENU_WARN_ADVICE, "Centre view now: %s.", t4_wf_why);
    else if (t4_pmode == 3) MENU_SET_WARNING(MENU_WARN_ADVICE, "Wide 4320x2168 keeps the centre view (too few rows). Use Wide 16:9.");
}

MENU_UPDATE_FUNC(tall4k_ogs_update)
{
    /* v5.74 research: Movie > 4K tall/wide (R) > 3:2 screen test */
    if (!t4_ogs) return;
    if (t4_pmode != 5 || t4_ogv_eff() != 3) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Only with Open gate (view test OFF or Fill).");
    else if (t4_holding && t4_persist_run && t4_os == t4_ogs) MENU_SET_RINFO("ON");
    else if (t4_holding && t4_persist_run && t4_ogs_run == t4_ogs && t4_os_why[0]) MENU_SET_WARNING(MENU_WARN_ADVICE, "Refused: %s. Fill runs without it.", t4_os_why);
    else MENU_SET_WARNING(MENU_WARN_INFO, "Switches ~2 s after the menu closes. OFF again at power-on.");
}

MENU_UPDATE_FUNC(tall4k_wlt_update)
{
    /* v5.79 research: Movie > 4K tall/wide (R) > Wide view test */
    if (!t4_wlt) return;
    if (!t4_wlt_eff()) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, (t4_wlt == 3 || t4_wlt == 4) ? "Needs 4K tall/wide (R) = 16:9 4104x2312." : "Needs 4K tall/wide (R) = Wide 4320x2168.");
    else if (t4_holding && t4_persist_run && t4_wl && t4_wlt_sel == t4_wlt) MENU_SET_RINFO("ON");
    else if (t4_holding && t4_persist_run && t4_wlt_sel == t4_wlt && t4_wl_why[0]) MENU_SET_WARNING(MENU_WARN_ADVICE, "Refused: %s.", t4_wl_why);
    else MENU_SET_WARNING(MENU_WARN_INFO, "Switches ~2 s after the menu closes. OFF again at power-on.");
}

MENU_UPDATE_FUNC(tall4k_ogv_update)
{
    /* v5.72 research: Movie > 4K tall/wide (R) > Open gate view test */
    if (!t4_ogv) return;
    if (t4_pmode != 5) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Only with 4K tall/wide (R) set to Open gate.");
    else if (t4_holding && t4_persist_run && t4_og == t4_ogv) MENU_SET_RINFO("ON");
    else if (t4_holding && t4_persist_run && t4_ogv_run == t4_ogv && t4_wf_why[0]) MENU_SET_WARNING(MENU_WARN_ADVICE, "Refused, centre view now: %s.", t4_wf_why);
    else MENU_SET_WARNING(MENU_WARN_INFO, "Switches ~2 s after the menu closes. OFF again at power-on.");
}

#ifdef R_TESTS   /* v5.18 release cleanup: Debug > Taller 4K tests only in research builds */
static int t4_one = 1, t4_zero = 0, t4_two = 2, t4_three = 3, t4_four = 4, t4_five = 5, t4_six = 6, t4_seven = 7, t4_eight = 8, t4_nine = 9;
static struct menu_entry t4_menu[] = {
    {
        .name     = "Taller 4K tests",
        .select   = menu_open_submenu,
        .help     = "Step-by-step taller 4K test tools (v4.61-v4.78). Everyday use: Movie >",
        .help2    = "4K tall/wide (R). Don't run these while 4K tall/wide (R) is ON.",
        .children = (struct menu_entry[]) {
            {
                .name    = "Taller 4K rows",
                .priv    = &t4_sel,
                .max     = 4,
                .choices = CHOICES("+40 (2254)", "+200 (2414)", "+400 (2614)", "+480 (2694)", "+560 (2774)"),
                .help    = "Extra rows for the Taller 4K tests (v4.71). Above +40 needs Canon 4K 23.98p.",
                .help2   = "Resets to +40 at every power-on.",
            },
            {
                .name    = "Taller 4K after test",
                .priv    = &t4_hold,
                .max     = 1,
                .choices = CHOICES("Revert", "Hold for recording"),
                .help    = "Hold: keep the taller frame after the checks, record with Movie > RAW video (LL 10-bit),",
                .help2   = "then stop recording and magnify x5 + exit to restore. Resets to Revert at power-on.",
            },
#ifdef R_TESTS
            {
                .name    = "Auto magnify test",
                .select  = t4_zt_select,
                .help    = "v4.77: ML magnifies x5 and back by itself (no sensor changes). Movie 4K LV.",
                .help2   = "Result on screen and in ML/LOGS/TALL4K.TXT.",
            },
#endif
#ifdef R_TESTS
            {
                .name    = "Taller 4K magnify",
                .priv    = &t4_auto,
                .max     = 1,
                .choices = CHOICES("Manual", "Auto"),
                .help    = "Auto: the test magnifies in/out by itself (v4.77). Resets to Manual at power-on.",
            },
#endif
            {
                .name    = "End taller 4K",
                .select  = t4_end_select,
                .help    = "While held: back to normal 4K (auto magnify). Don't use while recording.",
            },
            {
                .name    = "Taller 4K placement",
                .priv    = &t4_place,
                .max     = 1,
                .choices = CHOICES("Bottom", "Centred"),
                .help    = "Bottom: extra rows below Canon's 4K window. Centred: half above, half below (v4.74).",
                .help2   = "Centred = the 4K frame height mode's placement (default since v4.88).",
            },
#ifdef R_TESTS
            {
                .name    = "Taller 4K preview",
                .priv    = &t4_preview,
                .max     = 2,
                .choices = CHOICES("Centre", "Squeeze", "Fit"),
                .help    = "DISABLED since v5.10 (always Centre): Squeeze wrote past Canon's raw buffer (desk D2),",
                .help2   = "Fit froze the camera (v4.90).",
            },
#endif
            {
                .name   = "Taller 4K (test)",
                .priv   = &t4_one,
                .select = t4_select,
                .update = t4_update,
                .help   = "Movie 4K 23.98p: sensor-window test, rows from Taller 4K rows. Follow the prompts",
                .help2  = "(magnify in/out). Reverts at the end; ML menu cancels. ML/LOGS/TALL4K.TXT, T4_<h>.BIN.",
            },
            {
                .name   = "Taller 4K, no raw tap",
                .priv   = &t4_zero,
                .select = t4_select,
                .update = t4_update,
                .help   = "A/B for the v4.65 hang: same +40-row test without ML's raw tap (MEM1 unused).",
                .help2  = "Needs Overlay > Global Draw OFF (RAW zebras keep the tap on). Movie 4K 23.98p.",
            },
            {
                .name   = "Width census",
                .select = t4_cselect,
                .update = t4_update,
                .help   = "v4.94 read-only: logs RAM words holding the 4K width that change when magnify comes on",
                .help2  = "(auto magnify in/out). Movie 4K LV, menu closed. ML/LOGS/TALL4K.TXT.",
            },
            {
                .name   = "Longer line, no raw tap",
                .priv   = &t4_one,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v4.97 A/B: line 28.88 -> 29.2 us, 1428 lines (23.98p kept), normal width, + D0510 block.",
                .help2  = "Auto magnify, ~5 s, then back. Global Draw OFF, Movie 4K 23.98p. ML/LOGS/TALL4K.TXT.",
            },
            {
                .name   = "Wider 4K, no raw tap",
                .priv   = &t4_two,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v4.97: +64 columns (4320), longer line, + D0510 block (v4.93/v4.96 missed it).",
                .help2  = "Auto magnify, ~5 s wider, then back. Global Draw OFF, Movie 4K 23.98p. ML/LOGS/TALL4K.TXT.",
            },
            {
                .name   = "Wider 4K +64, raw tap",
                .priv   = &t4_three,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v4.98: +64 columns with the longer line, ML's raw tap at 10-bit; saves rows to",
                .help2  = "ML/LOGS/T4_4320W.BIN (are the new columns real image?). Movie 4K 23.98p, Global Draw OFF.",
            },
            {
                .name   = "Wider 4K +56, raw tap",
                .priv   = &t4_four,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v4.99: +56 columns (4312): 10-bit line 5390 B = 385 whole 14-bit blocks (4320 isn't:",
                .help2  = "v4.98 pixels came out shuffled). Saves ML/LOGS/T4_4312W.BIN. Movie 4K 23.98p, Global Draw OFF.",
            },
            {
                .name   = "Longer line, raw tap",
                .priv   = &t4_five,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v5.00 control: longer line only (normal width) with the raw tap. Shuffled pixels here",
                .help2  = "= the timing causes it. Saves ML/LOGS/T4_2214L.BIN. Movie 4K 23.98p, Global Draw OFF.",
            },
            {
                .name   = "Wider +56, 12-px start, raw tap",
                .priv   = &t4_six,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v5.00: +56 with 24 px added left / 32 right, so the line starts on a 12-px boundary",
                .help2  = "like Canon's 4K. Saves ML/LOGS/T4_4312A.BIN. Movie 4K 23.98p, Global Draw OFF.",
            },
            {
                .name   = "Sensor 0x76 left half, raw tap",
                .priv   = &t4_seven,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v5.01 proof: normal width + longer line, sensor 0x76 0xff -> 0xaa (magnify-left code).",
                .help2  = "Expect image only in the left part. Saves ML/LOGS/T4_2214R.BIN. 4K 23.98p, Global Draw OFF.",
            },
            {
                .name   = "Wider +56, 0x76 full, raw tap",
                .priv   = &t4_eight,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v5.01: aligned +56 (as v5.00) with sensor 0x76 = 0x00 (full-width code, as FHD).",
                .help2  = "Expect ~4160 image cols. Saves ML/LOGS/T4_4312R.BIN. 4K 23.98p, Global Draw OFF.",
            },
            {
                .name   = "Wider 4K 4480, raw tap",
                .priv   = &t4_nine,
                .select = t4_wselect,
                .update = t4_update,
                .help   = "v5.02: window +216 (sensor 351..1430), MEM1 4480, line 30.0 us / 1390 lines (23.98p),",
                .help2  = "0x76 full. Saves ML/LOGS/T4_4480R.BIN. 4K 23.98p, Global Draw OFF, height Normal.",
            },
            MENU_EOL,
        },
    },
};

#endif /* R_TESTS */

static void t4_init(void *unused)
{
#ifdef R_TESTS
    menu_add("Debug", t4_menu, COUNT(t4_menu));
#endif
}

INIT_FUNC("tall4k_r", t4_init);

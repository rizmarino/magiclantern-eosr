/* d8_colour_probe.c - READ-ONLY DIGIC 8 colour-pipeline probe (Lucky 9^3 / 17^3 colour table, David colour parameters).
 *
 * Purpose: check whether another DIGIC 8 body (written for the EOS R) keeps the same RAM structures that were mapped on the
 * EOS M6 Mark II 1.1.1, using signatures only (no camera-specific addresses needed). It writes NOTHING to camera memory and
 * never reads hardware registers: it only reads main RAM inside a fixed window and writes one text file to the card.
 *
 * Use: Debug menu -> "DIGIC 8 colour probe (read-only)" -> Run. Close the menu with LiveView running (movie mode, picture style
 * Neutral if possible); the scan starts 2 s later and takes a few seconds. Result: ML/LOGS/D8PROBE.TXT.
 *
 * Build: add d8_colour_probe.o to your platform's ML_SRC_EXTRA_OBJS (or equivalent). Self-registering via INIT_FUNC.
 *
 * Safety rules this file keeps (they came from crashes on the M6 II, see the notes):
 *  - no stores to any scanned address; no property writes; no EDMAC; no MMIO;
 *  - reads only RAM between D8P_SCAN_START and D8P_SCAN_END (compile-time checked to stay below 0x20000000), plus the
 *    low-RAM globals window for pointer back-references; never 0xC0000000+ / 0xD0000000+ (on the M6 II, reading the
 *    0xD04xxxxx colour-engine registers while LiveView was stopped hung the bus: the engine is powered down);
 *  - runs only with LiveView up and the menu closed, in its own low-priority task, yielding every 256 KiB.
 *
 * Written with an LLM (Claude) for the M6 II research project; offered for a read-only comparison, not for upstream.
 * Licence: GPL v2 or later, as Magic Lantern.
 */
#include "dryos.h"
#include "menu.h"
#include "propvalues.h"
#include "fio-ml.h"
#include "version.h"

#ifndef D8P_SCAN_START
#define D8P_SCAN_START 0x00100000      /* main RAM window scanned for signatures (M6 II: LV heap ~0x00A00000, property cache */
#endif                                 /* 0x01400000-0x01700000). Widen only if you know the range is mapped RAM. */
#ifndef D8P_SCAN_END
#define D8P_SCAN_END   0x02000000
#endif
#define D8P_LOW_START  0x00001000      /* globals window for back-references to the LV parameter block */
#define D8P_LOW_END    0x00100000
#if D8P_SCAN_END > 0x20000000 || D8P_SCAN_START < 0x00001000 || D8P_SCAN_END <= D8P_SCAN_START
#error "d8_colour_probe: scan window must stay in main RAM below 0x20000000"
#endif
#define RD(a) (*(volatile uint32_t *)(a))

/* --- signatures from the M6 II 1.1.1 ROM1 adjustment data (curve A = David's chroma curve, 25 knots) --- */
static const uint32_t sig_ca[4][25] = {
    { 318, 694, 977, 1181, 1327, 1448, 1549, 1633, 1700, 1757, 1807, 1846, 1878, 1901, 1925, 1942, 1959, 1990, 2014, 2034,
      2050, 2063, 2074, 2083, 2089 },                                                         /* Neutral, group 0 v1 (normal) */
    { 576, 1110, 1398, 1599, 1732, 1829, 1891, 1930, 1966, 1994, 2020, 2039, 2056, 2069, 2079, 2088, 2096, 2110, 2121, 2129,
      2137, 2143, 2148, 2150, 2151 },                                                         /* Neutral, group 1 (HTP D+) */
    { 150, 394, 594, 762, 903, 1027, 1130, 1216, 1293, 1362, 1423, 1479, 1530, 1577, 1619, 1656, 1692, 1752, 1802, 1841,
      1873, 1897, 1918, 1935, 1951 },                                                         /* Neutral, group 0 v0 */
    { 294, 730, 1025, 1249, 1412, 1545, 1655, 1751, 1834, 1908, 1974, 2035, 2089, 2139, 2183, 2222, 2260, 2319, 2364, 2398,
      2425, 2447, 2465, 2478, 2485 } };                                                       /* Standard, group 0 v1 */
static const char *sig_ca_name[4] = { "curve A Neutral (g0 v1)", "curve A Neutral HTP (g1)", "curve A Neutral (g0 v0)", "curve A Standard (g0 v1)" };
#define SIG_MATCH_WORDS 8              /* first 8 knots must match exactly; the rest is reported, not required */

static volatile int d8p_state = 0;     /* 0 idle, 1 armed (waiting for LV + menu closed), 2 running, 3 done, 4 file error */
static volatile int d8p_hits = 0;
static FILE *d8p_f = 0;
static char d8p_line[256];
#define OUT(...) do { int _n = snprintf(d8p_line, sizeof(d8p_line), __VA_ARGS__); if (d8p_f && _n > 0) FIO_WriteFile(d8p_f, d8p_line, MIN(_n, (int)sizeof(d8p_line) - 1)); } while (0)
static int sx12(uint32_t v) { v &= 0xFFF; return (v & 0x800) ? (int)v - 0x1000 : (int)v; }

/* curve A copies (property cache / live David image) */
static void scan_curve_a(void)
{
    OUT("== curve A signatures, RAM %x-%x (first %d knots exact) ==\n", D8P_SCAN_START, D8P_SCAN_END, SIG_MATCH_WORDS);
    for (uint32_t a = D8P_SCAN_START; a < D8P_SCAN_END - 4 * 25; a += 4)
    {
        if (((a & 0x3FFFF) == 0)) msleep(1);
        if (a >= (uint32_t)&sig_ca[0][0] && a < (uint32_t)&sig_ca[0][0] + sizeof(sig_ca)) continue;   /* our own signature table */
        uint32_t w = RD(a);
        for (int s = 0; s < 4; s++)
        {
            if (w != sig_ca[s][0]) continue;
            int k = 1; while (k < SIG_MATCH_WORDS && RD(a + 4 * k) == sig_ca[s][k]) k++;
            if (k < SIG_MATCH_WORDS) continue;
            int full = 1; for (int j = 0; j < 25; j++) if (RD(a + 4 * j) != sig_ca[s][j]) full = 0;
            d8p_hits++;
            OUT("%x  %s  (%s match)\n", (int)a, sig_ca_name[s], full ? "full 25-knot" : "first-8");
            /* if this copy sits in a live-David-image-like block (M6 II: knots at image +0x33C), describe that block */
            uint32_t img = a - 0x33C;
            if (img >= D8P_SCAN_START && RD(img + 0x320) == 0x80 && RD(img + 0x4C0) == 0x80 && RD(img + 0x4CC) == 0x00200001)
            {
                OUT("    looks like a live David image at %x (M6 II markers +0x320=0x80 +0x4C0=0x80 +0x4CC=0x200001)\n", (int)img);
                OUT("    curve A header +0x32C %x, densities +0x334/+0x338 %d/%d\n", (int)RD(img + 0x32C), (int)RD(img + 0x334), (int)RD(img + 0x338));
                OUT("    curve A tail +0x3A0: %x %x %x %x %x %x %x %x\n", (int)RD(img + 0x3A0), (int)RD(img + 0x3A4), (int)RD(img + 0x3A8),
                    (int)RD(img + 0x3AC), (int)RD(img + 0x3B0), (int)RD(img + 0x3B4), (int)RD(img + 0x3B8), (int)RD(img + 0x3BC));
                OUT("    field 0 (WB-dependent colour, +0x278, 12-bit signed): %d %d %d %d %d %d %d %d\n",
                    sx12(RD(img + 0x278)), sx12(RD(img + 0x27C)), sx12(RD(img + 0x280)), sx12(RD(img + 0x284)),
                    sx12(RD(img + 0x288)), sx12(RD(img + 0x28C)), sx12(RD(img + 0x290)), sx12(RD(img + 0x294)));
                OUT("    matrix A +0x2FC: %x %x %x / %x %x %x / %x %x %x\n", (int)RD(img + 0x2FC), (int)RD(img + 0x300), (int)RD(img + 0x304),
                    (int)RD(img + 0x308), (int)RD(img + 0x30C), (int)RD(img + 0x310), (int)RD(img + 0x314), (int)RD(img + 0x318), (int)RD(img + 0x31C));
            }
            else
            {
                /* M6 II property-cache copies: the 8-word tail sits +0x784 (row 3) or +0x6FC (row 4) after the knots */
                for (int r = 0; r < 2; r++)
                {
                    uint32_t t = a + (r ? 0x6FC : 0x784);
                    if (t + 32 > D8P_SCAN_END) continue;
                    OUT("    word block at knots+%x: %x %x %x %x\n", r ? 0x6FC : 0x784, (int)RD(t), (int)RD(t + 4), (int)RD(t + 8), (int)RD(t + 12));
                }
            }
        }
    }
}

/* Lucky colour-table descriptors: M6 II LV parameter block P has the per-frame table at P+0xDF8 = {ptr, 1024, 10} and the
 * start-time descriptor at P+0xE58 = {ptr, 1024 or 4913, 0x0A or 0x11, 0 or 1}; P itself is held in a global (M6 II: 0x1A970+0x18). */
static void scan_lucky(void)
{
    OUT("== Lucky descriptor signatures {ptr, 1024, 10} and the start descriptor 0x60 later ==\n");
    int shown = 0;
    for (uint32_t a = D8P_SCAN_START; a < D8P_SCAN_END - 0x70; a += 4)
    {
        if (((a & 0x3FFFF) == 0)) msleep(1);
        if (RD(a + 4) != 1024 || RD(a + 8) != 10) continue;
        uint32_t p = RD(a) & ~0x40000000;
        if (p < D8P_SCAN_START || p >= D8P_SCAN_END || (p & 3)) continue;
        uint32_t s0 = RD(a + 0x60), s1 = RD(a + 0x64), s2 = RD(a + 0x68), s3 = RD(a + 0x6C);
        int strong = (s1 == 1024 || s1 == 4913) && (s2 == 0x0A || s2 == 0x11) && s3 <= 1;
        if (!strong && shown >= 40) continue;
        shown++; d8p_hits++;
        OUT("%x  {%x, 1024, 10}%s; +0x60: %x %d %x %d\n", (int)a, (int)RD(a), strong ? "  STRONG (start descriptor matches)" : "",
            (int)s0, (int)s1, (int)s2, (int)s3);
        if (!strong) continue;
        uint32_t P = a - 0xDF8;
        OUT("    candidate LV parameter block P = %x (M6 II offsets); table words at ptr: %x %x %x %x\n", (int)P,
            (int)RD(p), (int)RD(p + 4), (int)RD(p + 8), (int)RD(p + 12));
        for (uint32_t g = D8P_LOW_START; g < D8P_LOW_END; g += 4)
        {
            uint32_t v = RD(g);
            if (v == P || v == (P | 0x40000000)) OUT("    global %x holds P (M6 II: 0x1A988 = 0x1A970+0x18)\n", (int)g);
        }
    }
}

static void d8p_task(void *unused)
{
    while (d8p_state == 1)
    {
        int since = get_ms_clock();
        while (d8p_state == 1 && !(lv && !gui_menu_shown())) { msleep(200); since = get_ms_clock(); }
        if (d8p_state != 1) return;
        msleep(2000);
        if (lv && !gui_menu_shown() && get_ms_clock() - since >= 2000) break;
    }
    d8p_state = 2; d8p_hits = 0;
    d8p_f = FIO_CreateFile("ML/LOGS/D8PROBE.TXT");
    if (!d8p_f) { d8p_state = 4; return; }
    OUT("DIGIC 8 colour probe (read-only), %s, ML build %s\n", camera_model, build_version);
    int t0 = get_ms_clock();
    scan_curve_a();
    scan_lucky();
    OUT("== done in %d ms, %d hits ==\n", get_ms_clock() - t0, d8p_hits);
    FIO_CloseFile(d8p_f); d8p_f = 0;
    d8p_state = 3;
}

static MENU_SELECT_FUNC(d8p_select)
{
    if (d8p_state == 1 || d8p_state == 2) return;
    d8p_state = 1;
    task_create("d8probe", 0x1e, 0x1000, d8p_task, 0);
}
static MENU_UPDATE_FUNC(d8p_update)
{
    static const char *st[5] = { "idle", "armed: close the menu with LiveView up", "running", "done", "could not create the file" };
    MENU_SET_VALUE("%s", st[d8p_state % 5]);
    if (d8p_state == 3) MENU_SET_WARNING(MENU_WARN_INFO, "%d hits; see ML/LOGS/D8PROBE.TXT", d8p_hits);
    else MENU_SET_WARNING(MENU_WARN_INFO, "Reads RAM only (no writes, no registers). LiveView on, movie mode, Neutral.");
}
static struct menu_entry d8p_menu[] = {
    { .name = "DIGIC 8 colour probe (read-only)", .select = d8p_select, .update = d8p_update,
      .help = "Signature scan for David curve A and Lucky colour-table descriptors (M6 II layout).",
      .help2 = "Writes only ML/LOGS/D8PROBE.TXT." },
};
static void d8p_init(void *unused) { menu_add("Debug", d8p_menu, COUNT(d8p_menu)); }
INIT_FUNC("d8probe", d8p_init);

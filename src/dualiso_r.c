/* EOS R: dual ISO, first camera test (v4.51). Shoot > Dual ISO (test).
 *
 * Static RE (ghidra notes "Dual ISO, stage 1/2"): Canon's still readouts (M_/E_/SRS_SetReadOut -> FUN_e06a0dca)
 * and LiveView (FUN_e06a0696) copy one ISO column of m_AnalogIsoGainFix (ROM 0xE0B40A58 + mode * 0x33c, 23 CMOS
 * registers x 9 ISO steps, stride 0x24) into the sensor command buffer. Register 0x2D (row 1) is the analog ISO:
 * four identical 4-bit fields (bits 4-19) stepping 0..7 per stop, ISO 100..12800 (ISO 25600 = 12800 + digital).
 * Same shape as the 200D / 6D2, whose dual ISO keeps some fields at the base ISO and sets the rest to the second
 * one, so alternate row groups read out at different ISOs.
 *
 * This test sets the chosen fields to the second ISO in every ISO column of all 9 modes, through the shared ROM
 * remap (romremap_r.c). Which field drives which rows is the open question: "All 4" is the control (the whole image
 * should come out at the second ISO). Still capture rebuilds the commands per shot; LiveView only when the ISO or
 * mode changes. OFF restores Canon's values. Not saved: always OFF at power-on. Log: ML/DUALISO.TXT.
 *
 * v5.97 (reopened 2026-12-09, photos first; notes "Dual ISO revisited, desk pass"): Canon's own table 0xE0B42B40
 * (m_SensorMode 10, a binned mode) drives the fields apart: field 2 at the nominal step, fields 1/3/4 lower, flag
 * nibble 3, and reg 0x33's nibble for that channel cleared (0x33: 2 below step 3, 0 from step 3). The November
 * rounds never set the flag nibble or reg 0x33 in stills. New candidate list: field + its 0x33 nibble, with and
 * without the flag. Only the still tables are patched now (table modes 0 = stills, 1 = Dual Pixel RAW), so live
 * view keeps Canon's values.
 *
 * v5.98 (camera 2026-12-09, v5.97: field 3 x7.25 whole frame, + 0x33 nibble 3 cleared x1.28 more, nibble 2 nothing;
 * then a freeze with Dual Pixel RAW on and candidate 3 applied, before any shutter press, cause unknown):
 * "Run sequence" shoots the whole list by itself (reference, one photo per candidate, reference), safest first,
 * one ingredient per candidate, with a card line before every press and a marker file, so a freeze names its
 * candidate and the next run continues after it. Only table mode 0 (normal stills) is patched. Candidate no longer
 * wraps, and a manual change applies only once the ML menu is closed.
 *
 * v5.99 (camera 2026-12-09, v5.98: run complete; fields / nibbles 1, 2, 4 dead in a normal still with or without the
 * flag, flag 3 = whole frame x0.344): the run now also covers Dual Pixel RAW stills. Its first reference photo tells
 * which still table Canon uses (0 normal, 1 Dual Pixel RAW) and only that table is patched. The marker is written
 * before each apply, and every candidate is held 5 s with a card line per second before its photo, because the
 * v5.97 freeze (Dual Pixel RAW on) came with no shutter press. */

#include "dryos.h"
#include "menu.h"
#include "config.h"
#include "fio-ml.h"
#include "lens.h"
#include "romremap_r.h"

#define DI_TBL      0xE0B40A58          /* m_AnalogIsoGainFix, mode 0 */
#define DI_MSTRIDE  0x33c
#define DI_NROWS    2                   /* patchable rows: 1 = CMOS reg 0x2D, 7 = reg 0x33 (v5.97; was 3 = reg 0x2F) */
#define DI_VER      "v5.99"
#define DI_NMODES   9
#define DI_NISO     9
#define DI_STATE    0xef24              /* ImageSequence state: +0 ISO index (byte), +4 short, +0xc m_SensorMode, +0x48 */
#define DI_LOG      "ML/DUALISO.TXT"

/* v4.53 (camera 2026-11-11, v4.52): Canon's still command buffer carried every patched reg 0x2D word; field 3 (bits
 * 12-15) alone = whole-frame analog gain (+2.87 stops for step 4), fields 1, 2, 4 no visible effect. Now a list of
 * candidates, one experiment each: an enable bit above the second field (as on the 5D2: bit 20/21 of the 22-bit
 * data, always 0 in Canon's table), and one of the four look-alike registers 0x2F-0x32. */
static const uint8_t di_rows[DI_NROWS] = { 1, 7 };
static const uint8_t di_regs[DI_NROWS] = { 0x2D, 0x33 };
/* v4.54 (camera 2026-11-11, v4.53: candidates 1-6 no effect on level, rows, cols, Bayer or noise): GAIN9-12
 * (regs 0x34-0x37) for stills come from 4-word records in uncached RAM behind the pointer table 0x68668 (one per
 * gain index: 1b1b at ISO 100 ... 1414 at the top). Candidates 7-13 set some of them, or one byte, to Canon's own
 * 1414 in all 9 records (no remap needed). row 0xff = gain candidate: gregs = register mask (bit 0 = GAIN9),
 * gbytes = which bytes. */
/* v5.98 list, in run order: proven first, then one new ingredient per candidate, the flag nibble (never sent by
 * Canon in a 1:1 mode) last. isof = 0x2D fields set to the second ISO (field n = bits 4n..4n+3), bits = 0x2D bits
 * OR-ed in (flag nibble = bits 0-3), n33 = reg 0x33 bits cleared when the second ISO is 800 or more (channel n =
 * bits 4n-4..4n-1; Canon's rule, camera-confirmed for channel 3). gregs/gbytes stay for the GAIN9-12 restore path
 * (row 0xff = gain candidate, none in this list). */
struct di_cand { uint8_t row; uint32_t isof; uint32_t bits; uint16_t n33; uint8_t gregs; uint16_t gbytes; };
static const struct di_cand di_cands[] = {
    { 0, 0x0F000, 0,   0,      0, 0 },  /* 0: field 3: whole frame x7.25 (camera, v5.97) */
    { 0, 0x0F000, 0,   0x0F00, 0, 0 },  /* 1: field 3 + nibble 3: x9.26 (camera, v5.97) */
    { 0, 0x00F00, 0,   0x00F0, 0, 0 },  /* 2: field 2 + nibble 2 */
    { 0, 0x000F0, 0,   0x000F, 0, 0 },  /* 3: field 1 + nibble 1 */
    { 0, 0xF0000, 0,   0xF000, 0, 0 },  /* 4: field 4 + nibble 4 */
    { 0, 0xF0FF0, 0,   0xF0FF, 0, 0 },  /* 5: fields 1, 2, 4 + nibbles: the set that was applied at the v5.97 freeze */
    { 0, 0,       0x3, 0,      0, 0 },  /* 6: flag 3 alone (live 0.8 s before the v5.97 freeze, never shot) */
    { 0, 0x00F00, 0x3, 0x00F0, 0, 0 },  /* 7: flag 3 + field 2 + nibble 2 = the shape of Canon's own records */
    { 0, 0x000F0, 0x3, 0x000F, 0, 0 },  /* 8: flag 3 + field 1 + nibble 1 */
    { 0, 0xF0000, 0x3, 0xF000, 0, 0 },  /* 9: flag 3 + field 4 + nibble 4 */
    { 0, 0x0F000, 0x3, 0x0F00, 0, 0 },  /* 10: flag 3 + field 3 + nibble 3 */
};
#define DI_NCAND ((int)COUNT(di_cands))
#define DI_GPTR   0x68668
#define DI_NGREC  9
static uint32_t *di_grec[DI_NGREC];
static uint32_t di_gorig[DI_NGREC][4];
static int di_have_gorig, di_gerr;
static int di_ram_ok(uint32_t a);
/* patch (on) or restore the GAIN9-12 records; returns records touched or -1 */
static int di_gain_write(int on, const struct di_cand *k)
{
    if (!di_have_gorig)
    {
        for (int i = 0; i < DI_NGREC; i++)
        {
            uint32_t p = *(volatile uint32_t *)(DI_GPTR + i * 4);
            if (!di_ram_ok(p)) { di_gerr = i + 1; return -1; }
            di_grec[i] = (uint32_t *)p;
            for (int j = 0; j < 4; j++)
            {
                di_gorig[i][j] = di_grec[i][j];
                if ((di_gorig[i][j] >> 22) != (uint32_t)(0x34 + j)) { di_gerr = 0x100 + i * 4 + j; return -1; }
            }
        }
        di_have_gorig = 1;
    }
    int n = 0;
    for (int i = 0; i < DI_NGREC; i++)
        for (int j = 0; j < 4; j++)
        {
            uint32_t v = di_gorig[i][j];
            if (on && k->row == 0xff && (k->gregs & (1 << j))) v = (v & ~(uint32_t)k->gbytes) | (0x1414 & k->gbytes);
            if (*(volatile uint32_t *)&di_grec[i][j] != v) { *(volatile uint32_t *)&di_grec[i][j] = v; n++; }
        }
    return n;
}
static int di_on, di_err, di_applied_iso = -1, di_applied_pat = -1, di_bad, di_skipped;
static CONFIG_INT("dualiso.test.iso", di_iso, 4);       /* 0..7 = ISO 100..12800 */
static CONFIG_INT("dualiso.test.cand3", di_pat, 0);     /* new key per list: a saved index must not carry over */
static volatile int di_run_on;                          /* v5.98: Run sequence in progress */
static int di_modes = 1;                                /* table modes patched when ON: bit 0 = stills, bit 1 = Dual Pixel
                                                         * RAW stills; the run sets it from its reference photo */
static void di_apply(int on);
static uint32_t di_orig[DI_NROWS][DI_NMODES][DI_NISO];
static int di_have_orig;

static uint32_t di_rom_r(int r, int m, int c) { return DI_TBL + m * DI_MSTRIDE + di_rows[r] * 0x24 + c * 4; }
static uint32_t di_rom(int m, int c) { return di_rom_r(0, m, c); }

/* v4.52 (camera 2026-11-11: patched table read back fine, but 0 effect on CR3s/LV): also watch what Canon puts into
 * the command buffers the CMOS DMA sends (FUN_e06a19a4 walks them up to 0xffffffff): the still buffer
 * (*0x1769c + 0x28dc, filled by M_/E_/SRS_SetReadOut via FUN_e06a0dca; word 1 = reg 0x2D) and the LV buffers
 * (*0x176a8 + 0x1bac + n * 0xac, FUN_e06cb1f4; reg 0x2D word found by scanning), and re-check the patched table
 * every 200 ms (the first apply's dump showed whole 32-byte lines back at Canon's values). */
#define DI_STILLP   0x1769c
#define DI_LVP      0x176a8
#define DI_NLV      10
static int di_ram_ok(uint32_t a) { return a >= 0x1000 && a < 0x80000000 && !(a & 3); }
static uint32_t di_still_buf(void)
{
    uint32_t p = *(volatile uint32_t *)DI_STILLP;
    return di_ram_ok(p) ? p + 0x28dc : 0;
}
static uint32_t di_lv_word(int n)
{
    uint32_t p = *(volatile uint32_t *)DI_LVP;
    if (!di_ram_ok(p)) return 0;
    volatile uint32_t *b = (volatile uint32_t *)(p + 0x1bac + n * 0xac);
    for (int i = 0; i < 0xac / 4; i++)
    {
        if (b[i] == 0xffffffff) break;
        if ((b[i] >> 22) == 0x2D) return b[i];
    }
    return 0;
}
#define DI_NW 64
static struct { uint32_t ms; uint8_t which; uint32_t v; } di_w[DI_NW];
static volatile int di_nw, di_nw_lost;
static uint32_t di_wlast[6 + DI_NLV];
static volatile int di_mism, di_mism_checks;
static volatile uint32_t di_mism_first, di_mism_val, di_mism_ms;
static uint32_t di_want[DI_NROWS][DI_NMODES][DI_NISO];
static int di_cpu;

static void di_note_word(int which, uint32_t v)
{
    if (v == di_wlast[which]) return;
    di_wlast[which] = v;
    int i = di_nw;
    if (i < DI_NW) { di_w[i].ms = get_ms_clock(); di_w[i].which = which; di_w[i].v = v; di_nw = i + 1; }
    else di_nw_lost++;
}

/* sensor-state transitions while the test is on (which m_SensorMode does a still capture use?) */
#define DI_NS 96
static struct { uint32_t ms; uint8_t iso; uint8_t mode; uint8_t fine; uint8_t mapped; int16_t v4; } di_s[DI_NS];
static volatile int di_ns, di_ns_lost;
static volatile int di_task_run;

#define DI_BUF 4096
static char *di_buf;                    /* malloc'd on first use: bss comes out of Canon's heap */
static int di_len;
static void di_printf(const char *fmt, ...)
{
    if (!di_buf && !(di_buf = malloc(DI_BUF))) return;
    va_list ap;
    va_start(ap, fmt);
    if (di_len < DI_BUF - 160) di_len += vsnprintf(di_buf + di_len, DI_BUF - di_len, fmt, ap);
    va_end(ap);
}
static void di_flush(void)
{
    if (!di_len) return;
    FILE *f = FIO_CreateFileOrAppend(DI_LOG);
    if (f) { FIO_WriteFile(f, di_buf, di_len); FIO_CloseFile(f); }
    di_len = 0;
}

static int di_check_orig(int r, int m)
{
    if (r)                              /* reg 0x2F: just the register number */
    {
        for (int c = 0; c < DI_NISO; c++) if ((di_orig[r][m][c] >> 22) != di_regs[r]) return 0;
        return 1;
    }
    /* every column must be reg 0x2D with four equal fields */
    for (int c = 0; c < DI_NISO; c++)
    {
        uint32_t v = di_orig[0][m][c];
        uint32_t f = (v >> 4) & 0xF;
        if ((v >> 22) != 0x2D || ((v >> 8) & 0xF) != f || ((v >> 12) & 0xF) != f || ((v >> 16) & 0xF) != f || f > 7)
            return 0;
    }
    return 1;
}

static void di_dump_rows(const char *what)
{
    di_printf("%s (read through the ROM addresses):\n", what);
    for (int r = 0; r < DI_NROWS; r++)
        for (int m = 0; m < DI_NMODES; m++)
        {
            if (m != 0 && m != 1) continue;     /* still (table 0) and Dual Pixel RAW still (table 1) */
            di_printf("  reg %x mode %d %x:", di_regs[r], m, (int)di_rom_r(r, m, 0));
            for (int c = 0; c < DI_NISO; c++) di_printf(" %x", (int)(*(volatile uint32_t *)di_rom_r(r, m, c) & 0x3fffff));
            di_printf("\n");
        }
}

/* write the table: on = patched with (iso, pat), off = Canon's values. returns 0 or an error code */
static int di_write(int on)
{
    int err = romremap_init();
    if (err) return 0x20000 | (-err);
    if (!di_have_orig)
    {
        for (int r = 0; r < DI_NROWS; r++)
            for (int m = 0; m < DI_NMODES; m++)
                for (int c = 0; c < DI_NISO; c++) di_orig[r][m][c] = *(volatile uint32_t *)di_rom_r(r, m, c);
        di_have_orig = 1;
    }
    const struct di_cand *k = &di_cands[di_pat];
    uint32_t alt = (uint32_t)di_iso * 0x11110, mask = k->isof | k->bits;
    di_bad = di_skipped = 0;
    di_cpu = get_cpu_id();
    for (int r = 0; r < DI_NROWS; r++)
        for (int m = 0; m < DI_NMODES; m++)
        {
            if (!di_check_orig(r, m)) { di_skipped++; continue; }
            for (int c = 0; c < DI_NISO; c++)
            {
                uint32_t o = di_orig[r][m][c], v = o;
                if (on && k->row == 0 && ((di_modes >> m) & 1))
                {
                    if (r == 0) v = (o & ~mask) | (alt & k->isof) | k->bits;
                    else if (di_iso >= 3) v = o & ~(uint32_t)k->n33;    /* reg 0x33: 0 from step 3 (ISO 800) up */
                }
                di_want[r][m][c] = v;
                uint32_t *ram = (uint32_t *)romremap_ram(di_rom_r(r, m, c));
                if (!ram) return 0x30000;
                if (*ram != v) { *ram = v; romremap_flush(ram, 4); }
                if (*(volatile uint32_t *)di_rom_r(r, m, c) != v) di_bad++;
            }
        }
    if (di_gain_write(on, k) < 0) return 0x50000 | di_gerr;
    return di_bad ? 0x40000 | di_bad : 0;
}

static void di_sample_task(void *unused)
{
    int last = -1, tick = 0, closed = 0;
    while (di_task_run)
    {
        /* v5.98: a Candidate / Second ISO change applies only after the ML menu has been closed for 0.5 s (v5.97
         * applied on every step: scrolling put three candidates on in 0.6 s, and wrapping put the last one on) */
        if (di_on && !di_run_on && !di_err && (di_pat != di_applied_pat || di_iso != di_applied_iso))
        {
            if (gui_menu_shown()) closed = 0;
            else if (++closed >= 100) { closed = 0; di_apply(1); }
        }
        else closed = 0;
        volatile uint8_t *s = (volatile uint8_t *)DI_STATE;
        int iso = s[0], mode = *(volatile uint32_t *)(DI_STATE + 0xc), fine = *(volatile uint32_t *)(DI_STATE + 0x48);
        int key = iso | (mode << 8) | (fine << 16);
        if (key != last)
        {
            last = key;
            int i = di_ns;
            if (i < DI_NS)
            {
                di_s[i].ms = get_ms_clock(); di_s[i].iso = iso; di_s[i].mode = mode; di_s[i].fine = fine;
                di_s[i].mapped = mode < 14 ? *(volatile uint32_t *)(0xE0B40700 + mode * 4) : 0xff;
                di_s[i].v4 = *(volatile int16_t *)(DI_STATE + 4);
                di_ns = i + 1;
            }
            else di_ns_lost++;
        }
        uint32_t sb = di_still_buf();
        if (sb)
        {
            di_note_word(0, *(volatile uint32_t *)(sb + 4));
            di_note_word(1 + DI_NLV, *(volatile uint32_t *)(sb + 28));      /* word 7 = reg 0x33 (word n = table row n) */
            for (int j = 0; j < 4; j++) di_note_word(2 + DI_NLV + j, *(volatile uint32_t *)(sb + 32 + j * 4));
        }
        for (int n = 0; n < DI_NLV; n++) di_note_word(1 + n, di_lv_word(n));
        if (++tick % 40 == 0 && di_have_orig)
        {
            di_mism_checks++;
            for (int r = 0; r < DI_NROWS; r++)
            for (int m = 0; m < DI_NMODES; m++)
                for (int c = 0; c < DI_NISO; c++)
                {
                    uint32_t v = *(volatile uint32_t *)di_rom_r(r, m, c);
                    if (v != di_want[r][m][c])
                    {
                        if (!di_mism) { di_mism_first = di_rom_r(r, m, c); di_mism_val = v; di_mism_ms = get_ms_clock(); }
                        di_mism++;
                    }
                }
        }
        msleep(5);
    }
}

static void di_log_words(void)
{
    uint32_t sb = di_still_buf();
    di_printf("command buffers: still %x, LV base %x; table re-checks %d, mismatches %d (first %x = %x at %d ms); "
              "patch ran on cpu %d\n", (int)sb, (int)*(volatile uint32_t *)DI_LVP, di_mism_checks, di_mism,
              (int)di_mism_first, (int)di_mism_val, (int)di_mism_ms, di_cpu);
    if (sb)
    {
        di_printf("  still buffer now:");
        for (int i = 0; i < 40; i++)
        {
            uint32_t v = *(volatile uint32_t *)(sb + i * 4);
            di_printf(" %x", (int)v);
            if (v == 0xffffffff) break;
        }
        di_printf("\n");
    }
    /* GAIN9-12 for stills come from records behind the pointer table at 0x68668 (FUN_e06a0dca), not this table */
    for (int i = 0; i < 9; i++)
    {
        uint32_t p = *(volatile uint32_t *)(0x68668 + i * 4);
        di_printf("  gain ptr %d: %x", i, (int)p);
        if (di_ram_ok(p) || (p >= 0xE0000000 && p < 0xE2000000 && !(p & 3)))
            for (int j = 0; j < 4; j++) di_printf(" %x", (int)*(volatile uint32_t *)(p + j * 4));
        di_printf("\n");
    }
    di_printf("reg word changes (%d, %d not logged): ms buffer(0 = still 0x2D, n = LV n-1 0x2D, %d = still 0x33, "
              "%d-%d = still GAIN9-12) word\n", di_nw, di_nw_lost, 1 + DI_NLV, 2 + DI_NLV, 5 + DI_NLV);
    for (int i = 0; i < di_nw; i++) di_printf("  %d %d %x\n", (int)di_w[i].ms, di_w[i].which, (int)di_w[i].v);
    di_nw = di_nw_lost = 0;
    di_mism = di_mism_checks = 0;
}

static void di_log_samples(void)
{
    di_log_words();
    di_printf("sensor state changes (%d, %d not logged): ms iso_idx m_SensorMode -> table mode, fine, v4\n", di_ns, di_ns_lost);
    for (int i = 0; i < di_ns; i++)
        di_printf("  %d %x %d -> %d %d %d\n", (int)di_s[i].ms, di_s[i].iso, di_s[i].mode, di_s[i].mapped, di_s[i].fine, di_s[i].v4);
    di_ns = di_ns_lost = 0;
}

static void di_apply(int on)
{
    int t0 = get_ms_clock();
    if (di_pat < 0 || di_pat >= DI_NCAND) di_pat = 0;
    /* v5.97: what the watcher saw since the last apply goes out first (the shots of the previous candidate), so
     * the RAM logs never fill over a long candidate list and each section ends with its own shots */
    if (di_task_run)
    {
        di_printf("\n--- %d ms: seen since the last apply:\n", t0);
        di_log_samples();
        di_flush();
    }
    di_err = di_write(on);
    di_printf("\n=== %d ms: dual ISO test " DI_VER " %s: second ISO %d (step %d), candidate %d (isof %x bits %x n33 %x), "
              "table modes %x\n", t0, on ? "ON" : "OFF", 100 << di_iso, di_iso,
              di_pat, (int)di_cands[di_pat].isof, (int)di_cands[di_pat].bits, di_cands[di_pat].n33, di_modes);
    di_printf("result %x (%s), %d rows skipped, %d bad read-backs, %d ms\n", di_err, romremap_stage(), di_skipped,
              di_bad, (int)(get_ms_clock() - t0));
    if (!di_err) di_dump_rows(on ? "patched rows" : "restored rows");
    di_flush();
    if (di_err) { di_on = 0; NotifyBox(5000, "Dual ISO FAILED (%x): see DUALISO.TXT", di_err); return; }
    di_on = on;
    di_applied_iso = on ? di_iso : -1;
    di_applied_pat = on ? di_pat : -1;
    if (on && !di_task_run) { di_task_run = 1; di_ns = di_ns_lost = 0; task_create("di_sample", 0x1e, 0x2000, di_sample_task, 0); }
    /* v4.52: the watcher keeps running after OFF, so reference shots are logged too */
    NotifyBox(4000, on ? "Dual ISO ON: cand %d, ISO %d" : "Dual ISO test OFF: Canon values back", di_pat, 100 << di_iso);
}

static int di_busy(void)
{
    if (di_run_on) NotifyBox(2000, "Dual ISO run in progress");
    return di_run_on;
}
static MENU_SELECT_FUNC(di_toggle) { if (!di_busy()) di_apply(!di_on); }
/* no wrap, and no apply here: the watcher applies once the menu is closed (di_sample_task) */
static MENU_SELECT_FUNC(di_iso_select)
{
    if (di_busy()) return;
    int v = di_iso + delta;
    di_iso = v < 0 ? 0 : v > 7 ? 7 : v;
}
static MENU_SELECT_FUNC(di_pat_select)
{
    if (di_busy()) return;
    int v = di_pat + delta;
    di_pat = v < 0 ? 0 : v >= DI_NCAND ? DI_NCAND - 1 : v;
}
static MENU_SELECT_FUNC(di_save_select)
{
    if (di_busy()) return;
    if (!di_task_run) { di_task_run = 1; task_create("di_sample", 0x1e, 0x2000, di_sample_task, 0); }
    di_printf("\n=== %d ms: log saved (test %s)\n", (int)get_ms_clock(), di_on ? "ON" : "OFF");
    di_log_samples();
    di_flush();
    NotifyBox(3000, "Dual ISO: log written to ML/DUALISO.TXT");
}

/* ---- v5.98 Run sequence: reference, one photo per candidate, reference; ML presses the shutter ----
 * Card rule (lens.c, silenttest_r.c): nothing is written while Canon may still be saving a photo. Every card line
 * here is written with the camera idle: before a press, or 3 s after the capture ended. */
extern void SetEventIrRemoteReleaseBtn(int on);     /* stubs.S; the release lens_take_picture() uses on the R */
#define DI_PND      "ML/SETTINGS/DIRUN.PND"         /* last candidate a run pressed for; removed when a run completes */
#define DI_LVMODE   8                               /* m_SensorMode of photo live view */
#define DI_ISO100   0x28                            /* ImageSequence ISO index byte at Canon ISO 100 (camera, v5.97 log) */
static int di_mode_now(void) { return (int)*(volatile uint32_t *)(DI_STATE + 0xc); }

/* marker: candidate, phase (1 = applying / held, 2 = pressing), still table of the run (0 normal, 1 Dual Pixel RAW).
 * Written with the camera idle. It survives only a freeze or power loss: a run that ends or stops removes it. */
static void di_pnd_write(int cand, int phase, int tm)
{
    uint8_t b[3] = { (uint8_t)cand, (uint8_t)phase, (uint8_t)tm };
    FILE *f = FIO_CreateFile(DI_PND);
    if (f) { FIO_WriteFile(f, b, 3); FIO_CloseFile(f); }
}
/* candidate a previous run froze at, or -1 */
static int di_pnd_read(int *phase, int *tm)
{
    uint32_t sz = 0;
    uint8_t b[3] = { 0xff, 0, 0xff };
    if (FIO_GetFileSize(DI_PND, &sz) != 0 || sz != 3) return -1;
    FILE *f = FIO_OpenFile(DI_PND, O_RDONLY | O_SYNC);
    if (!f) return -1;
    int n = FIO_ReadFile(f, b, 3);
    FIO_CloseFile(f);
    if (n != 3 || b[0] >= DI_NCAND) return -1;
    *phase = b[1]; *tm = b[2];
    return b[0];
}

/* press and release; returns the capture m_SensorMode seen, or -1 if live view never left its mode within 6 s */
static int di_shoot(void)
{
    int seen = -1, released = 0;
    uint32_t t0 = get_ms_clock();
    SetEventIrRemoteReleaseBtn(1);
    while ((int)(get_ms_clock() - t0) < 6000)
    {
        int m = di_mode_now();
        if (m != DI_LVMODE && seen < 0) seen = m;
        if (!released && (int)(get_ms_clock() - t0) >= 300) { SetEventIrRemoteReleaseBtn(0); released = 1; }
        if (seen >= 0 && released && m == DI_LVMODE) break;
        msleep(10);
    }
    SetEventIrRemoteReleaseBtn(0);
    return seen;
}
/* live view back and the job idle for 3 s; 0 if not within 60 s */
static int di_wait_idle(void)
{
    uint32_t t0 = get_ms_clock(), q = t0;
    while ((int)(get_ms_clock() - t0) < 60000)
    {
        uint32_t now = get_ms_clock();
        if (lens_info.job_state || di_mode_now() != DI_LVMODE) q = now;
        if ((int)(now - q) >= 3000) return 1;
        msleep(50);
    }
    return 0;
}

#define DI_HOLD 5                                   /* seconds each candidate is held before its photo */
static const char di_busy_str[] = "camera stayed busy";
static int di_run_tm;                               /* still table of this run: 0 normal, 1 Dual Pixel RAW */

/* one photo (cand -1 = reference): card line, press, wait for idle, log the words Canon sent.
 * returns 0, or why the run must stop (di_busy_str: no card I/O was done after the press) */
static const char *di_run_photo(int cand, int *tm_out, char *wb, int wbn)
{
    di_printf("run %d ms: %s %d pressing\n", (int)get_ms_clock(), cand < 0 ? "reference" : "cand", cand);
    di_flush();
    if (cand >= 0) di_pnd_write(cand, 2, di_run_tm);
    int seen = di_shoot();
    int idle = di_wait_idle();              /* also after "no photo": a late capture must end before any card write */
    uint32_t sb = di_still_buf(), w0 = 0, w1 = 0, w7 = 0, w8 = 0, w19 = 0;
    if (sb)
    {
        w0 = *(volatile uint32_t *)sb;        w1 = *(volatile uint32_t *)(sb + 4);
        w7 = *(volatile uint32_t *)(sb + 28); w8 = *(volatile uint32_t *)(sb + 32);
        w19 = *(volatile uint32_t *)(sb + 76);
    }
    int tm = (seen >= 0 && seen < 14) ? (int)*(volatile uint32_t *)(0xE0B40700 + seen * 4) : -1;
    int em = tm == 1 ? 1 : 0;
    uint32_t x1 = cand < 0 ? 0x0B400000 : di_want[0][em][0], x7 = cand < 0 ? 0x0CC02222 : di_want[1][em][0];
    const char *v = seen < 0 ? "NO PHOTO" : (w1 == x1 && w7 == x7) ? "words as planned" : "WORDS DIFFER";
    di_printf("run %d ms: %s %d: capture mode %d (table %d), idle %d, still words 28 %x 2D %x 33 %x GAIN9 %x 6C %x: %s\n",
              (int)get_ms_clock(), cand < 0 ? "reference" : "cand", cand, seen, tm, idle,
              (int)w0, (int)w1, (int)w7, (int)w8, (int)w19, v);
    *tm_out = tm;
    if (!idle) return di_busy_str;
    di_flush();
    if (seen < 0) { snprintf(wb, wbn, "no photo taken (%d)", cand); return wb; }
    if (tm != 0 && tm != 1) { snprintf(wb, wbn, "capture mode %d", seen); return wb; }
    if (cand < 0 && w1 != x1) return "not ISO 100 at the shot";
    return 0;
}

static void di_run_task(void *unused)
{
    const char *why = 0;
    char wb[48];
    int shots = 0, first = 0, tm = -1, t = -1, ph = 0, mtm = -1;
    for (int i = 0; i < 50 && gui_menu_shown(); i++) msleep(100);
    msleep(1500);
    int prev = di_pnd_read(&ph, &mtm);
    int iso = *(volatile uint8_t *)DI_STATE, mode = di_mode_now();
    di_printf("\n=== %d ms: dual ISO RUN " DI_VER ": second ISO %d, marker cand %d phase %d table %d, Canon ISO byte %x, "
              "m_SensorMode %d\n", (int)get_ms_clock(), 100 << di_iso, prev, ph, mtm, iso, mode);
    if (gui_menu_shown()) why = "close the ML menu";
    else if (mode != DI_LVMODE) why = "photo mode live view needed";
    else if (iso != DI_ISO100) why = "set Canon ISO 100";
    else if (lens_info.job_state) why = "camera busy";
    int started = !why;                     /* a refused run changes nothing: a manual ON stays on */
    if (started && di_on) di_apply(0);
    di_flush();

    if (!why)
    {
        NotifyBox(1400, "Dual ISO run: reference photo");
        msleep(1500);
        why = di_run_photo(-1, &tm, wb, sizeof(wb));
        if (why == di_busy_str) goto busy;
    }
    if (!why)
    {
        shots++;
        di_run_tm = tm;
        di_modes = 1 << tm;                 /* patch only the table this run's captures read */
        if (prev >= 0 && mtm == tm) first = prev + 1;
        di_printf("run: %s stills (table %d, patch mask %x), candidates %d-%d\n", tm ? "Dual Pixel RAW" : "normal",
                  tm, di_modes, first, DI_NCAND - 1);
        di_flush();
        if (first >= DI_NCAND) NotifyBox(3000, "Dual ISO run: list was finished");
        else if (first) NotifyBox(3000, "Dual ISO run: continues at cand %d", first);
        else if (tm) NotifyBox(3000, "Dual ISO run: Dual Pixel RAW");
        else NotifyBox(3000, "Dual ISO run: normal RAW");
        msleep(3000);
    }
    for (int cand = first; !why && cand < DI_NCAND; cand++)
    {
        di_pnd_write(cand, 1, tm);          /* before the apply: v5.97 froze with no shutter press */
        di_pat = cand;
        di_apply(1);                        /* writes its own log section (card idle here) */
        if (di_err) { snprintf(wb, sizeof(wb), "patch error %x", di_err); why = wb; break; }
        NotifyBox(DI_HOLD * 1000, "Dual ISO run: cand %d of %d", cand, DI_NCAND - 1);
        for (int k = 1; k <= DI_HOLD && !why; k++)
        {
            msleep(1000);
            di_printf("run %d ms: cand %d held %d s: m_SensorMode %d, ISO byte %x, job %d\n", (int)get_ms_clock(), cand,
                      k, di_mode_now(), *(volatile uint8_t *)DI_STATE, (int)lens_info.job_state);
            di_flush();
            if (gui_menu_shown()) why = "menu opened";
        }
        if (why) break;
        why = di_run_photo(cand, &t, wb, sizeof(wb));
        if (why == di_busy_str) goto busy;
        if (!why) { shots++; if (t != tm) why = "capture mode changed"; }
    }
    if (!why)
    {
        di_apply(0);
        NotifyBox(1400, "Dual ISO run: reference photo");
        msleep(1500);
        why = di_run_photo(-1, &t, wb, sizeof(wb));
        if (why == di_busy_str) goto busy;
        if (!why) shots++;
    }
    if (started && di_on) di_apply(0);
    FIO_RemoveFile(DI_PND);                 /* only a freeze leaves the marker */
    di_printf("run %d ms: end, %d photos, %s\n", (int)get_ms_clock(), shots, why ? why : "complete");
    di_flush();
    if (why) NotifyBox(10000, "Run STOPPED: %s", why);
    else NotifyBox(10000, "Dual ISO run done: %d photos", shots);
    di_run_on = 0;
    return;
busy:
    /* Canon may still be writing: no card I/O at all. Canon's values back in RAM, the log stays in RAM */
    di_write(0);
    di_on = 0; di_applied_iso = di_applied_pat = -1;
    NotifyBox(10000, "Run STOPPED: camera stayed busy");
    di_run_on = 0;
}
static MENU_SELECT_FUNC(di_run_select)
{
    if (di_busy()) return;
    di_run_on = 1;
    gui_stop_menu();
    task_create("di_run", 0x1d, 0x2000, di_run_task, 0);
}

static MENU_UPDATE_FUNC(di_update)
{
    if (di_err)
    {
        MENU_SET_VALUE("ERROR %x", di_err);
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Failed (%s). Power cycle.", romremap_stage());
    }
    else if (di_on)
    {
        MENU_SET_VALUE("ON, ISO %d", 100 << di_applied_iso);
        if (di_pat != di_applied_pat || di_iso != di_applied_iso)
            MENU_SET_WARNING(MENU_WARN_ADVICE, "Candidate %d applies when you close this menu (now: %d).", di_pat, di_applied_pat);
        else
            MENU_SET_WARNING(MENU_WARN_INFO, "Stills only: shoot RAW (CR3). Live view keeps Canon's values.");
    }
    else MENU_SET_VALUE("OFF");
}

static struct menu_entry di_menu[] = {
    {
        .name   = "Dual ISO (test)",
        .select = menu_open_submenu,
        .update = di_update,
        .help   = "Dual ISO research (photos): sets part of the sensor's ISO register",
        .help2  = "to a second ISO. Shoot RAW, then bring the CR3s. Always OFF at power-on.",
        .children = (struct menu_entry[]) {
            {
                .name   = "Run sequence",
                .select = di_run_select,
                .help   = "ML takes 13 photos itself: reference, candidates 0-10, reference.",
                .help2  = "Photo mode, ISO 100, RAW; Dual Pixel RAW on or off. Menu = stop.",
            },
            {
                .name   = "Dual ISO test",
                .select = di_toggle,
                .update = di_update,
                .help   = "SET: ON/OFF. ON patches CMOS register 0x2D in Canon's ISO table (RAM copy).",
                .help2  = "OFF puts Canon's values back. Log: ML/DUALISO.TXT.",
            },
            {
                .name    = "Second ISO",
                .priv    = &di_iso,
                .max     = 7,
                .choices = CHOICES("100", "200", "400", "800", "1600", "3200", "6400", "12800"),
                .select  = di_iso_select,
                .help    = "ISO for the patched fields. Canon's ISO setting stays the base ISO.",
            },
            {
                .name    = "Candidate",
                .priv    = &di_pat,
                .max     = 10,
                .choices = CHOICES("0 f3 control", "1 f3+n3", "2 f2+n2", "3 f1+n1", "4 f4+n4", "5 f1+f2+f4",
                                   "6 flag only", "7 flag+f2", "8 flag+f1", "9 flag+f4", "10 flag+f3"),
                .select  = di_pat_select,
                .help    = "Manual test: applies after you close the menu. 0-1 = known whole-frame",
                .help2   = "gain; 2-5 = fields 1, 2, 4 with reg 0x33; 6-10 = flag nibble tries.",
            },
            {
                .name    = "Save log",
                .select  = di_save_select,
                .help    = "Writes the sensor-mode changes seen since ON to ML/DUALISO.TXT.",
            },
            MENU_EOL
        },
    },
};

static void di_init(void *unused)
{
    menu_add("Shoot", di_menu, COUNT(di_menu));
}

INIT_FUNC("dualiso_r", di_init);

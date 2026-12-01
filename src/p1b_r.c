/* R: Debug > Photo row pattern (P1b test) (EOS R 1.8.0, v5.41). Personal research tool, R_TESTS builds only, not for upstream.
 *
 * Why (desk H1c, ~/ml/ghidra/notes/hfr-desk.md 6d): P1 put FHD's row pattern words (sensor 0x64/0x65) into Canon's HFR
 * list and the HFR readout did not change, although the ROM trace says Canon sends exactly that RAM list at the HFR
 * switch. P1b asks the simpler question first, at the normal clock, with a combination Canon nearly ships: photo LV
 * (m_SensorMode 8, full list k1) gets FHD's 3/3 words. Photo LV and FHD differ only in these two words, the vertical
 * window and the height regs, so photo LV + 3/3 = FHD's readout over a 922-row frame.
 * Prediction [hyp]: after Canon rebuilds photo LV (leave magnify), the live view is stretched ~5/3 = 1.67x vertically
 * and shows only the upper ~60% of the scene (922 rows x 3 sensor rows instead of x 5), top-anchored.
 * - Stretch: 0x64/0x65 set the row pattern and the mode-change path applies them -> in HFR something else blocks P1.
 * - No change: 0x64/0x65 alone are not the row pattern (or only latch at an LV restart / Greset) -> rethink route 2.
 *
 * Words (k1 0xE1C618C8 w21/w22, ROM 0xE1C6191C / 0xE1C61920; RAM copy = 0x414FF800 + ROM - 0xE1C60000, uncached alias):
 *   0x4150111C  reg 0x64  0x19201244 -> 0x19201242
 *   0x41501120  reg 0x65  0x19503500 -> 0x19502301
 * HFR standby (movie, HFR Enable) also runs mode 8 = k1, so this changes that screen too.
 *
 * Use: photo mode, LV on, MF, not magnified. SET arms (refuses unless mode 8, not HFR REC, both words = old values) and
 * writes the two RAM words. Press MAGNIFY, then MAGNIFY again to leave: Canon rebuilds photo LV with the words. Look at
 * the screen (phone photo). SET again restores the words; then one more magnify round trip restores the picture.
 * Auto-restore of the RAM words after 180 s; power-off restores everything. Log: ML/LOGS/HFRP1B.TXT. Nothing in ROM.
 */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "gui.h"
#include "mem.h"
#include "timer.h"
#include "propvalues.h"
#include "property.h"
#include "romremap_r.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define B_VER   "v5.41"
#define B_W0    0x4150111Cu
#define B_W1    0x41501120u
#define B_OLD0  0x19201244u
#define B_OLD1  0x19503500u
#define B_NEW0  0x19201242u
#define B_NEW1  0x19502301u
#define B_STATE 0xef24              /* +0xc m_SensorMode */
#define B_SDRV  0xcfd4              /* +0x70 fps slot, +0x78 HD */
#define B_WAIT_MS 180000
#define B_NLOG  200

static volatile int b_on, b_alive;
static char b_result[48];
struct b_ev { uint32_t ms; uint8_t mode, slot; uint16_t hd; uint32_t w0, w1; };
static struct b_ev b_ev[B_NLOG];
static int b_nev;

static uint32_t b_mode(void) { return MEM(B_STATE + 0xc); }
static uint32_t b_slot(void) { return MEM(B_SDRV + 0x70); }
static int b_hfr_rec(void) { return b_mode() == 9 && (b_slot() == 10 || b_slot() == 11); }

/* write one list word through the cached alias and clean it (as hfrp1_r.c / tall4k_r.c) */
static void b_put(uint32_t unc, uint32_t v)
{
    uint32_t *c = (uint32_t *)(unc & ~0x40000000u);
    *c = v;
    romremap_flush(c, 4);
    if (MEM(unc) != v) MEM(unc) = v;
}

static void b_ev_add(void)
{
    if (b_nev >= B_NLOG) return;
    struct b_ev *e = &b_ev[b_nev];
    e->ms = get_ms_clock(); e->mode = b_mode(); e->slot = b_slot(); e->hd = MEM(B_SDRV + 0x78); e->w0 = MEM(B_W0); e->w1 = MEM(B_W1);
    b_nev++;
}

static void b_write_log(const char *verdict, uint32_t t0)
{
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/HFRP1B.TXT");
    char *b = f ? malloc(8192) : 0;
    if (b)
    {
        int n = snprintf(b, 300, "# Photo row pattern P1b " B_VER ": k1 0x64 %08x -> %08x, 0x65 %08x -> %08x\n# verdict: %s\n# +ms mode slot HD w0 w1\n",
                         B_OLD0, B_NEW0, B_OLD1, B_NEW1, verdict);
        for (int i = 0; i < b_nev && n < 8192 - 100; i++)
            n += snprintf(b + n, 100, "%d\t%d\t%d\t%d\t%08x\t%08x\n", (int)(b_ev[i].ms - t0), b_ev[i].mode, b_ev[i].slot, b_ev[i].hd,
                          (unsigned)b_ev[i].w0, (unsigned)b_ev[i].w1);
        FIO_WriteFile(f, b, n);
        free(b);
    }
    if (f) FIO_CloseFile(f);
}

static void b_task(void *unused)
{
    uint32_t t0 = get_ms_clock(), last_key = 0xffffffff;
    int left_mag = 0, was13 = 0;
    b_nev = 0;
    b_ev_add();
    while (b_on && (int)(get_ms_clock() - t0) < B_WAIT_MS)
    {
        uint32_t m = b_mode();
        uint32_t key = m | b_slot() << 8 | (MEM(B_W0) == B_NEW0) << 16;
        if (key != last_key) { last_key = key; b_ev_add(); }
        if (m == 13) was13 = 1;
        else if (was13 && m == 8 && !left_mag)
        {
            left_mag = 1;
            snprintf(b_result, sizeof(b_result), "rebuilt with 3/3: look at screen");
            NotifyBox(5000, "P1b: photo LV rebuilt with 3/3 words. Stretched?");
        }
        msleep(50);
    }
    b_ev_add();
    for (int i = 0; i < 100 && b_hfr_rec(); i++) msleep(100);
    b_put(B_W0, B_OLD0); b_put(B_W1, B_OLD1);
    b_ev_add();
    const char *v = left_mag ? "photo LV rebuilt (13 -> 8) with the 3/3 words; words restored (picture restores at the next magnify round trip)"
                             : "no magnify round trip seen; words restored";
    snprintf(b_result, sizeof(b_result), "%s", left_mag ? "restored: magnify in/out once" : "no rebuild seen, restored");
    b_write_log(v, t0);
    b_on = 0;
    b_alive = 0;
    NotifyBox(6000, "P1b: %s", b_result);
}

static void b_select(void *priv, int delta)
{
    if (b_alive) { b_on = 0; NotifyBox(3000, "P1b: restoring words..."); return; }
    if (b_hfr_rec()) { NotifyBox(4000, "P1b: not while Canon records"); return; }
    if (b_mode() != 8)
    {
        snprintf(b_result, sizeof(b_result), "refused: mode %d (need photo LV, 8)", (int)b_mode());
        NotifyBox(5000, "P1b %s", b_result);
        return;
    }
    if (MEM(B_W0) != B_OLD0 || MEM(B_W1) != B_OLD1)
    {
        snprintf(b_result, sizeof(b_result), "refused: words %08x %08x", (unsigned)MEM(B_W0), (unsigned)MEM(B_W1));
        NotifyBox(6000, "P1b %s", b_result);
        return;
    }
    b_put(B_W0, B_NEW0); b_put(B_W1, B_NEW1);
    if (MEM(B_W0) != B_NEW0 || MEM(B_W1) != B_NEW1)
    {
        b_put(B_W0, B_OLD0); b_put(B_W1, B_OLD1);
        snprintf(b_result, sizeof(b_result), "write did not stick");
        NotifyBox(4000, "P1b: %s", b_result);
        return;
    }
    b_on = 1; b_alive = 1;
    snprintf(b_result, sizeof(b_result), "ARMED: magnify in, then out");
    task_create("p1b", 0x1e, 0x1000, b_task, 0);
    NotifyBox(6000, "P1b armed: close menu, MAGNIFY in, MAGNIFY out");
}

static MENU_UPDATE_FUNC(b_update)
{
    MENU_SET_VALUE("%s", b_result[0] ? b_result : (b_alive ? "ARMED" : "idle"));
    if (b_alive) MENU_SET_WARNING(MENU_WARN_ADVICE, "Photo LV row pattern words patched. SET restores them.");
}

static struct menu_entry b_menu[] = {
    {
        .name   = "Photo row pattern (P1b)",
        .select = b_select,
        .update = b_update,
        .help   = "Research: photo LV with FHD's 3/3 row pattern (2 sensor list words). Expect a ~5/3 stretched view.",
        .help2  = "Photo mode, LV, MF. SET, then MAGNIFY in + out. SET again restores. Log: ML/LOGS/HFRP1B.TXT",
    },
};

static void b_init(void *unused)
{
    menu_add("Debug", b_menu, COUNT(b_menu));
}

INIT_FUNC("p1b_r", b_init);

/* R: Debug > HFR row pattern (P1 test) (EOS R 1.8.0, v5.35). Personal research tool, R_TESTS builds only, not for upstream.
 *
 * Question (desk H1a, ~/ml/ghidra/notes/hfr-desk.md section 6c, P1): Canon's HFR readout runs the 3-of-5 row pattern
 * (sensor words 0x64/0x65 of the HFR full list) on the 18 us line (HD 900). Route 2 ("true 1080p above 60 fps") needs
 * the FHD 3/3 pattern on that clock. P1 swaps just those two list words to FHD's values and nothing else (no size,
 * buffer or timing change): the frame should stay 2304x786 at 119.88 / 100 fps, but the picture should be stretched
 * 5/3 = 1.667x vertically (a circle becomes an upright ellipse), because 786 consecutive-triplet rows now cover about
 * 2292 sensor rows instead of 3820. If the sensor refuses it, the picture breaks or Canon stops the HFR recording.
 *
 * Words (ROM 0xE1C61AF4 / AF8, RAM copy = 0x414FF800 + ROM - 0xE1C60000, uncached alias; checked against the ROM dump by
 * hfr/replay_route2a.py):  0x415012F4  reg 0x64  0x19201244 -> 0x19201242
 *                          0x415012F8  reg 0x65  0x19503500 -> 0x19502301
 *
 * Run: Debug > "HFR row pattern (P1 test)" ON while Canon is in HFR standby (movie, Movie rec size HFR Enable; NOT while
 * recording). The tool refuses unless both words hold the expected old values and Canon is not in HFR REC mode (mode 9,
 * slot 10 / 11). It writes the two words, then watches the mode (RAM log only: no card access while Canon records). You
 * press Canon's REC (with ML RAW video + HFR with Canon REC ON the raw frames are recorded too), ~5 s, stop. After Canon
 * leaves mode 9 (or after 120 s without a REC) the words are restored and ML/LOGS/HFRP1.TXT is written. A power cycle
 * restores them too (RAM copy). Nothing here touches ROM.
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

#define P1_VER   "v5.35"
#define P1_W0    0x415012F4u
#define P1_W1    0x415012F8u
#define P1_OLD0  0x19201244u
#define P1_OLD1  0x19503500u
#define P1_NEW0  0x19201242u
#define P1_NEW1  0x19502301u
#define P1_STATE 0xef24             /* +0xc m_SensorMode */
#define P1_SDRV  0xcfd4             /* +0x70 fps slot, +0x78 HD */
#define P1_WAIT_MS 120000
#define P1_NLOG  200

static volatile int p1_on, p1_alive;
static char p1_result[48];
struct p1_ev { uint32_t ms; uint8_t mode, slot; uint16_t hd; uint32_t w0, w1; };
static struct p1_ev p1_ev[P1_NLOG];
static int p1_nev;

static uint32_t p1_mode(void) { return MEM(P1_STATE + 0xc); }
static uint32_t p1_slot(void) { return MEM(P1_SDRV + 0x70); }
static int p1_rec_now(void) { return p1_mode() == 9 && (p1_slot() == 10 || p1_slot() == 11); }

/* write one list word through the cached alias and clean it, so cached and uncached readers both see it (as tall4k_r.c) */
static void p1_put(uint32_t unc, uint32_t v)
{
    uint32_t *c = (uint32_t *)(unc & ~0x40000000u);
    *c = v;
    romremap_flush(c, 4);
    if (MEM(unc) != v) MEM(unc) = v;
}

static void p1_ev_add(void)
{
    if (p1_nev >= P1_NLOG) return;
    struct p1_ev *e = &p1_ev[p1_nev];
    e->ms = get_ms_clock(); e->mode = p1_mode(); e->slot = p1_slot(); e->hd = MEM(P1_SDRV + 0x78); e->w0 = MEM(P1_W0); e->w1 = MEM(P1_W1);
    p1_nev++;
}

static void p1_write_log(const char *verdict, uint32_t t0)
{
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/HFRP1.TXT");
    char *b = f ? malloc(8192) : 0;
    if (b)
    {
        int n = snprintf(b, 300, "# HFR row pattern P1 " P1_VER ": 0x64 %08x -> %08x, 0x65 %08x -> %08x\n# verdict: %s\n# +ms mode slot HD w0 w1\n",
                         P1_OLD0, P1_NEW0, P1_OLD1, P1_NEW1, verdict);
        for (int i = 0; i < p1_nev && n < 8192 - 100; i++)
            n += snprintf(b + n, 100, "%d\t%d\t%d\t%d\t%08x\t%08x\n", (int)(p1_ev[i].ms - t0), p1_ev[i].mode, p1_ev[i].slot, p1_ev[i].hd,
                          (unsigned)p1_ev[i].w0, (unsigned)p1_ev[i].w1);
        FIO_WriteFile(f, b, n);
        free(b);
    }
    if (f) FIO_CloseFile(f);
}

static void p1_task(void *unused)
{
    uint32_t t0 = get_ms_clock(), last_key = 0xffffffff;
    int seen9 = 0;
    p1_nev = 0;
    p1_ev_add();
    while (p1_on && (int)(get_ms_clock() - t0) < P1_WAIT_MS)
    {
        uint32_t key = p1_mode() | p1_slot() << 8 | (MEM(P1_W0) == P1_NEW0) << 16;
        if (key != last_key) { last_key = key; p1_ev_add(); }
        if (p1_rec_now()) seen9 = 1;
        else if (seen9) { msleep(300); break; }          /* Canon's REC is over */
        msleep(50);
    }
    p1_ev_add();
    /* restore (never while Canon is in HFR REC mode: wait for it) */
    for (int i = 0; i < 100 && p1_rec_now(); i++) msleep(100);
    p1_put(P1_W0, P1_OLD0); p1_put(P1_W1, P1_OLD1);
    p1_ev_add();
    const char *v = seen9 ? "REC seen in mode 9 with the FHD row pattern; words restored" : "no Canon HFR REC seen; words restored";
    snprintf(p1_result, sizeof(p1_result), "%s", seen9 ? "done: check the clip" : "no HFR REC seen");
    p1_write_log(v, t0);
    p1_on = 0;
    p1_alive = 0;
    NotifyBox(6000, "HFR P1: %s", p1_result);
}

static void p1_select(void *priv, int delta)
{
    if (p1_alive) { p1_on = 0; NotifyBox(3000, "HFR P1: stopping (words restored)"); return; }
    if (p1_rec_now()) { NotifyBox(4000, "HFR P1: not while Canon records"); return; }
    if (MEM(P1_W0) != P1_OLD0 || MEM(P1_W1) != P1_OLD1)
    {
        snprintf(p1_result, sizeof(p1_result), "refused: words %08x %08x", (unsigned)MEM(P1_W0), (unsigned)MEM(P1_W1));
        NotifyBox(6000, "HFR P1 %s", p1_result);
        return;
    }
    p1_put(P1_W0, P1_NEW0); p1_put(P1_W1, P1_NEW1);
    if (MEM(P1_W0) != P1_NEW0 || MEM(P1_W1) != P1_NEW1)
    {
        p1_put(P1_W0, P1_OLD0); p1_put(P1_W1, P1_OLD1);
        snprintf(p1_result, sizeof(p1_result), "write did not stick");
        NotifyBox(4000, "HFR P1: %s", p1_result);
        return;
    }
    p1_on = 1; p1_alive = 1;
    snprintf(p1_result, sizeof(p1_result), "ARMED: press Canon REC (HFR)");
    task_create("hfrp1", 0x1e, 0x1000, p1_task, 0);
    NotifyBox(6000, "HFR P1 armed: close the menu, press Canon REC ~5 s");
}

static MENU_UPDATE_FUNC(p1_update)
{
    MENU_SET_VALUE("%s", p1_result[0] ? p1_result : (p1_alive ? "ARMED" : "idle"));
    if (p1_alive) MENU_SET_WARNING(MENU_WARN_ADVICE, "Row pattern words patched: record HFR now. SET stops and restores.");
}

static struct menu_entry p1_menu[] = {
    {
        .name   = "HFR row pattern (P1 test)",
        .select = p1_select,
        .update = p1_update,
        .help   = "Research: HFR rows read with FHD's 3/3 pattern (2 sensor list words). Expect a 5/3 stretched picture.",
        .help2  = "Canon HFR standby, then press REC once (~5 s). Words restore after. Log: ML/LOGS/HFRP1.TXT",
    },
};

static void p1_init(void *unused)
{
    menu_add("Debug", p1_menu, COUNT(p1_menu));
}

INIT_FUNC("hfrp1_r", p1_init);

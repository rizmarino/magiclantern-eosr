/* EOS R: contrast autofocus while 4K raw uncropped records (v5.146).
 *
 * Canon's HFR readout has no dual-pixel AF data, so Canon can't focus there. Canon does still move the lens on
 * PROP_LV_LENS_DRIVE_REMOTE (v5.145, clip M28-1428), so ML searches the contrast peak itself: half-press or AF-ON while
 * recording = one search in the centre of the picture (caf_core.h), then hold. The keys are kept from Canon meanwhile.
 * Contrast is read from MEM1, the frame being recorded, right after its frame-end IRQ (rr_caf_sample, rectest_r.c). */
#include "dryos.h"
#include "menu.h"
#include "config.h"
#include "lens.h"
#include "fio-ml.h"
#include "propvalues.h"
#include "property.h"
#include "caf_r.h"
#include "caf_core.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif
#define CAF_LOG     "ML/LOGS/CAF.TXT"
#define CAF_LOGLEN  4000
#define CAF_MAX_MS  12000
#define CAF_LAG_MS  190     /* step command -> first frame that shows it: 4-4.5 frames (M28-1428 vs LENSTEST.TXT) */

extern int lens_focus(int num_steps, int stepsize, int wait, int extra_delay);
extern int is_manual_focus(void), is_continuous_af(void);
extern int ml_shutdown_requested;

static volatile int caf_req, caf_alive, caf_busy_now, caf_held, caf_dark;
static char *caf_buf;                       /* allocated at the first press, kept */
static int caf_len, caf_t0, caf_t_step;

static void caf_add(const char *fmt, ...)
{
    if (!caf_buf || caf_len > CAF_LOGLEN - 160) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(caf_buf + caf_len, 159, fmt, ap);
    va_end(ap);
    caf_len += COERCE(n, 0, 158);
}

static int caf_go(void) { return rr_caf_live() && !ml_shutdown_requested && !gui_menu_shown(); }

/* one new frame's contrast; -1 = the clip ended, -2 = too dark */
static int caf_frame(uint32_t *last)
{
    for (int i = 0; i < 100; i++)           /* a frame is 42 ms */
    {
        if (!caf_go()) return -1;
        int v = rr_caf_sample(last);
        if (v == -2) caf_dark = 1;
        if (v != RR_CAF_WAIT) return v;
        msleep(3);
    }
    return -1;
}

static int caf_measure(void)                /* wait until the lens is still: two frames within 2 % (at most 7) */
{
    uint32_t last = 0;
    while ((int)get_ms_clock() - caf_t_step < CAF_LAG_MS) { if (!caf_go()) return -1; msleep(10); }     /* before that it looks still */
    int a = caf_frame(&last);
    if (a < 0) return a;
    for (int i = 0; i < 6; i++)
    {
        int b = caf_frame(&last), d = b > a ? b - a : a - b;
        if (b < 0) return b;
        a = b;
        if (d * 50 <= b) break;
    }
    caf_add(" %d", a);
    return a > 0 ? a : 1;
}

static int caf_step_lens(int dir, int size)
{
    if (!caf_go()) return 0;
    caf_add(" %s%d", dir > 0 ? "+" : "-", size);
    /* v5.147: the smallest step moves this lens ~1/16 of the middle one: 3 at a time (27-34 steps, 9-11.5 s in v5.146) */
    int r = lens_focus(size == 1 ? dir * 3 : dir, size, 0, 0);
    caf_t_step = (int)get_ms_clock() - 80;      /* lens_focus sleeps 80 ms after each */
    return r;
}

static int caf_timeup(void) { return (int)get_ms_clock() - caf_t0 > CAF_MAX_MS; }

static void caf_once(void)
{
    static const char *res[] = { "in focus", "clip ended", "no peak found", "lens step refused", "took too long" };
    struct caf_io c = { .step = caf_step_lens, .measure = caf_measure, .timeup = caf_timeup };
    caf_t0 = get_ms_clock();
    caf_t_step = caf_t0 - CAF_LAG_MS;
    uint32_t o = MEM(0x7B18);
    caf_add("\nAF at %d ms: %s, MF %d servo %d job %d, Canon AF state %d, dist %d\n ", caf_t0, lens_info.name, is_manual_focus(),
            is_continuous_af(), (int)lens_info.job_state, o > 0x1000 && o < 0x40000000 ? (int)MEM(o + 0x1C) : -1, (int)lens_info.focus_dist);
    if (is_manual_focus()) { caf_add("lens on MF\n"); NotifyBox(2000, "AF: the lens is set to MF"); return; }
    caf_dark = 0;
    int r = caf_run(&c);
    if (!caf_go()) r = CAF_STOPPED;
    caf_add("\n  %s: %d steps in %d ms, contrast start %d best %d end %d, dist %d\n", res[r], c.steps, (int)get_ms_clock() - caf_t0,
            c.start, c.best, c.last, (int)lens_info.focus_dist);
    if (caf_dark && caf_go()) { caf_add("  too dark\n"); NotifyBox(2000, "AF: too dark"); }
    else if (r != CAF_OK && r != CAF_STOPPED) NotifyBox(2000, "AF: no focus found");
}

static void caf_task(void *unused)
{
    if (!caf_buf) caf_buf = malloc(CAF_LOGLEN);
    caf_len = 0;
    while (caf_go())
    {
        if (caf_req) { caf_busy_now = 1; if (caf_go()) caf_once(); caf_busy_now = 0; caf_req = 0; }
        msleep(20);
    }
    caf_req = 0;
    while (rawrec_running() && !ml_shutdown_requested) msleep(100);
    if (caf_buf && caf_len && !ml_shutdown_requested)
    {
        FILE *f = FIO_CreateFileOrAppend(CAF_LOG);
        if (f) { FIO_WriteFile(f, caf_buf, caf_len); FIO_CloseFile(f); }
    }
    caf_alive = 0;
}

/* AF-ON = 0x81 / 0x82; half-press = 0x85.. 0x81 0x7D / 0x82 0x7E. 1 = taken (Canon doesn't see it) */
int caf_key(int p)
{
    if (p != 0x81 && p != 0x82 && p != 0x7D && p != 0x7E && p != 0x85) return 0;
    if (p != 0x82 && p != 0x7E && (!rr_caf_live() || gui_menu_shown())) return 0;
    if (p == 0x82 || p == 0x7E)             /* a release belongs to whoever got the press */
    {
        int h = caf_held;
        if (p == 0x82) caf_held &= ~1; else caf_held &= ~2;
        return h & (p == 0x82 ? 1 : 2) ? 1 : 0;
    }
    caf_held |= p == 0x81 ? 1 : p == 0x7D ? 2 : 0;
    if (p == 0x81 && !caf_busy_now)
    {
        caf_req = 1;
        if (!caf_alive) { caf_alive = 1; task_create("caf", 0x1e, 0x1000, caf_task, 0); }
    }
    return 1;
}

/* before ML leaves the HFR readout: no lens step may still be under way (Canon puts the mode change off while its AF works) */
void caf_wait_idle(void)
{
    if (!caf_busy_now) return;
    for (int i = 0; i < 100 && caf_busy_now; i++) msleep(10);
    msleep(200);
}

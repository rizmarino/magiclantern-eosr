/* EOS R: contrast autofocus while 4K raw uncropped records (v5.146).
 *
 * Canon's HFR readout has no dual-pixel AF data, so Canon can't focus there. Canon does still move the lens on
 * PROP_LV_LENS_DRIVE_REMOTE (v5.145, clip M28-1428), so ML searches the contrast peak itself: half-press or AF-ON while
 * recording = one search (caf_core.h) at Canon's AF point as it stood before the clip (v5.148; box on screen), then hold. The keys are kept from Canon meanwhile.
 * Contrast is read from MEM1, the frame being recorded, right after its frame-end IRQ (rr_caf_sample, rectest_r.c). */
#include "dryos.h"
#include "menu.h"
#include "config.h"
#include "lens.h"
#include "fio-ml.h"
#include "propvalues.h"
#include "bmp.h"
#include "vram.h"
#include "property.h"
#include "caf_r.h"
#include "caf_core.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif
#define CAF_LOG     "ML/LOGS/CAF.TXT"
#define CAF_LOGLEN  8000
#define CAF_MAX_MS  12000
#define CAF_PEEK_MS 100     /* from here on the frames may show the lens on its way */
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

/* ---- v5.148 where to focus: Canon's AF point (PROP_LV_AFFRAME, 1240 bytes on the R, so ML's own handlers for it stay off).
 * One read-only property slave copies the first words: sensor size 6720x4480, then x, y, w, h of the frame. The clip is the
 * middle 3780 rows of the sensor. Fixed at the clip start: Canon's AF point doesn't follow the picture while recording. */
extern void *_prop_cleanup(void *token, unsigned property);
static volatile uint32_t caf_pt[6];
static volatile int caf_pt_n;
static void *caf_pt_token;
static int caf_fx = 500, caf_fy = 500;      /* box centre in the picture, permille */
static volatile int caf_res;                /* box: 0 idle, 1 searching, 2 in focus, 3 not found */
static void caf_pt_tok(void *token) { caf_pt_token = token; }
static void *caf_pt_handler(unsigned property, void *priv, void *addr, unsigned len)
{
    if (len >= 24) { memcpy((void *)caf_pt, addr, 24); caf_pt_n++; }
    return _prop_cleanup(caf_pt_token, property);
}
static void caf_pt_place(void)
{
    int w = caf_pt[0], h = caf_pt[1], x = caf_pt[2] + caf_pt[4] / 2, y = caf_pt[3] + caf_pt[5] / 2;
    caf_fx = caf_fy = 500;
    if (!caf_pt_n || w != 6720 || h != 4480 || x <= 0 || x >= w || y <= 0 || y >= h) return;
    caf_fx = COERCE(x * 1000 / w, 60, 940);
    caf_fy = COERCE((y - 350) * 1000 / 3780, 60, 940);
}

/* the box on screen while an uncropped clip records (live view = the whole clip picture); every 250 ms from rr_status */
static int caf_bx, caf_by, caf_bw, caf_bh, caf_bcol;
static void caf_box(int col)
{
    bmp_draw_rect(col, caf_bx, caf_by, caf_bw, caf_bh);
    bmp_draw_rect(col, caf_bx + 1, caf_by + 1, caf_bw - 2, caf_bh - 2);
}
void caf_tick(int uncrop, int standby, int menu, int tick)
{
    static int reg, was;
    if (uncrop && standby && !reg)
    {
        static unsigned id[1] = { PROP_LV_AFFRAME };
        reg = 1;
        prop_register_slave(id, 1, caf_pt_handler, 0, caf_pt_tok);
    }
    int live = rr_caf_live() && !ml_shutdown_requested;
    if (live && !was) { caf_pt_place(); rr_caf_place(caf_fx, caf_fy); caf_res = 0; }
    was = live;
    if (menu) { caf_bcol = 0; return; }     /* the menu wipes it */
    if (!live)
    {
        if (caf_bcol) caf_box(COLOR_EMPTY);
        caf_bcol = 0;
        return;
    }
    int col = caf_res == 1 ? COLOR_YELLOW : caf_res == 2 ? COLOR_GREEN1 : caf_res == 3 ? COLOR_RED : COLOR_WHITE;
    if (col == caf_bcol && tick % 8) return;
    struct vram_info *v = get_yuv422_vram();        /* also refreshes the overlay geometry */
    if (!v || !vram_lv.width || !vram_lv.height) return;
    int x0 = LV2BM_X(vram_lv.width * (caf_fx - 50) / 1000), x1 = LV2BM_X(vram_lv.width * (caf_fx + 50) / 1000);
    int y0 = LV2BM_Y(vram_lv.height * (caf_fy - 50) / 1000), y1 = LV2BM_Y(vram_lv.height * (caf_fy + 50) / 1000);
    if (x1 - x0 < 8 || y1 - y0 < 8) return;
    if (caf_bcol && (x0 != caf_bx || y0 != caf_by)) caf_box(COLOR_EMPTY);
    caf_bx = x0; caf_by = y0; caf_bw = x1 - x0; caf_bh = y1 - y0;
    caf_box(col);
    caf_bcol = col;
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

static struct caf_io caf_c;
static int caf_measure(void)                /* wait until the lens is still: two frames within 2 % (at most 7) */
{
    uint32_t last = 0;
    int a;
    while ((int)get_ms_clock() - caf_t_step < CAF_PEEK_MS) { if (!caf_go()) return -1; msleep(10); }
    for (;;)                                /* before CAF_LAG_MS the picture can look still although the lens isn't */
    {
        a = caf_frame(&last);
        if (a < 0) return a;
        if (a > caf_c.peek) caf_c.peek = a;
        if ((int)get_ms_clock() - caf_t_step >= CAF_LAG_MS) break;
    }
    for (int i = 0; i < 6; i++)
    {
        int b = caf_frame(&last), d = b > a ? b - a : a - b;
        if (b < 0) return b;
        a = b;
        if (a > caf_c.peek) caf_c.peek = a;
        if (d * 50 <= b) break;
    }
    if (caf_c.peek > a + a / 4) caf_add(" (%d)%d", caf_c.peek, a);
    else caf_add(" %d", a);
    return a > 0 ? a : 1;
}

static int caf_step_lens(int dir, int size, int n)
{
    if (!caf_go()) return 0;
    caf_add(n > 1 ? " %s%dx%d" : " %s%d", dir > 0 ? "+" : "-", size, n);
    int gap = size == 3 && n > 1 ? 160 : 80;    /* several big ones: as far apart as v5.145 sent them */
    int r = 1;
    for (int i = 0; i < n && r; i++) r = caf_go() && lens_focus(dir, size, 0, gap);     /* one by one: a stopped clip ends it at once */
    caf_t_step = (int)get_ms_clock() - gap;     /* lens_focus sleeps that long after each */
    return r;
}

static int caf_timeup(void) { return (int)get_ms_clock() - caf_t0 > CAF_MAX_MS; }

static void caf_once(void)
{
    static const char *res[] = { "in focus", "clip ended", "no peak found", "lens step refused", "took too long" };
    /* + = nearer. Close to the near end: the long way first. No distance known = nearer first */
    int dist0 = lens_info.focus_dist;
    caf_c = (struct caf_io){ .step = caf_step_lens, .measure = caf_measure, .timeup = caf_timeup, .dir = dist0 > 0 && dist0 < 100 ? -1 : 1 };
    caf_t0 = get_ms_clock();
    caf_t_step = caf_t0 - CAF_LAG_MS;
    uint32_t o = MEM(0x7B18);
    caf_add("\nAF at %d ms: %s, MF %d servo %d job %d, Canon AF state %d, dist %d\n ", caf_t0, lens_info.name, is_manual_focus(),
            is_continuous_af(), (int)lens_info.job_state, o > 0x1000 && o < 0x40000000 ? (int)MEM(o + 0x1C) : -1, dist0);
    caf_add(" AF point %s: %d %d %d %d %d %d (%d changes) -> box centre %d %d permille\n ", caf_pt_n ? "read" : "NOT read", (int)caf_pt[0], (int)caf_pt[1],
            (int)caf_pt[2], (int)caf_pt[3], (int)caf_pt[4], (int)caf_pt[5], caf_pt_n, caf_fx, caf_fy);
    if (is_manual_focus()) { caf_add("lens on MF\n"); NotifyBox(2000, "AF: the lens is set to MF"); return; }
    caf_dark = 0;
    caf_res = 1;
    int r = caf_run(&caf_c);
    if (!caf_go()) r = CAF_STOPPED;
    caf_res = r == CAF_OK ? 2 : 3;
    caf_add("\n  %s: %d steps in %d ms, contrast start %d best %d end %d, dist %d\n", res[r], caf_c.steps, (int)get_ms_clock() - caf_t0,
            caf_c.start, caf_c.best, caf_c.last, (int)lens_info.focus_dist);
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

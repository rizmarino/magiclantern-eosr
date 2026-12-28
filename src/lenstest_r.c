/* EOS R: does Canon still move the lens while a raw clip records? (v5.145, test build only: `make R_LENS=y`)
 *
 * Step 1 of ML contrast AF for 4K raw uncropped: Canon's HFR readout has no dual-pixel AF data, so ML would have to drive
 * the lens itself. lens_focus() works in photo LV, movie LV and normal raw clips (v4.56); in HFR recording it was never tried.
 * Debug > Lens test in REC (OFF at every power-on): 3 s into each raw clip 4 big steps nearer, 1.5 s pause, 4 big steps back.
 * Everything is kept in RAM during the clip and written to ML/LOGS/LENSTEST.TXT after it. Read-only apart from the lens. */
#include "dryos.h"
#include "menu.h"
#include "config.h"
#include "lens.h"
#include "fio-ml.h"
#include "propvalues.h"
#include "property.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif
#define LT_LOG   "ML/LOGS/LENSTEST.TXT"
#define LT_SMODE ((int)MEM(0xef24 + 0xc))       /* ImageSequence m_SensorMode: 7 FHD, 9 HFR recording, 12 4K */
#define LT_STEPS 4

extern int lens_focus(int num_steps, int stepsize, int wait, int extra_delay);
extern int rawrec_running(void);
extern int is_manual_focus(void), is_continuous_af(void);
extern int ml_shutdown_requested;

static volatile int lt_on, lt_task_alive;
static char lt_last[64], lt_buf[2600];
static int lt_len;

static void lt_add(const char *fmt, ...)
{
    if (lt_len > (int)sizeof(lt_buf) - 200) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(lt_buf + lt_len, 199, fmt, ap);
    va_end(ap);
    lt_len += COERCE(n, 0, 198);
}

static void lt_where(const char *what, int t0)
{
    lt_add("  %5d ms %s: dist %d pos %d, sensor mode %d\n", (int)get_ms_clock() - t0, what, (int)lens_info.focus_dist, (int)lens_info.focus_pos, LT_SMODE);
}

static int lt_going(void) { return lt_on && rawrec_running() && !ml_shutdown_requested && !gui_menu_shown(); }

/* sleep in 100 ms pieces, 0 = the clip ended */
static int lt_wait(int ms)
{
    for (; ms > 0; ms -= 100) { if (!lt_going()) return 0; msleep(100); }
    return lt_going();
}

static int lt_move(int dir, int t0)             /* returns the accepted steps */
{
    int ok = 0;
    for (int i = 0; i < LT_STEPS && lt_going(); i++)
    {
        int r = lens_focus(dir, 3, 0, 150);
        ok += r != 0;
        lt_where(r ? dir > 0 ? "step nearer" : "step farther" : "step REFUSED", t0);
    }
    return ok;
}

static void lt_clip(void)
{
    int t0 = get_ms_clock();
    lt_len = 0;
    if (!lt_wait(3000)) { snprintf(lt_last, sizeof(lt_last), "clip too short"); return; }
    int servo = is_continuous_af(), mf = is_manual_focus(), m = LT_SMODE;
    lt_add("clip at %d ms: %s, sensor mode %d, MF %d, Movie Servo AF %d, af_mode %x, job_state %d\n", t0, lens_info.name, m, mf, servo,
           (int)af_mode, (int)lens_info.job_state);
    lt_where("start", t0);
    int d0 = lens_info.focus_dist, p0 = lens_info.focus_pos;
    int a = lt_move(1, t0);
    lt_wait(1500);
    lt_where("after the pause", t0);
    int d1 = lens_info.focus_dist, p1 = lens_info.focus_pos;
    int b = lt_move(-1, t0);
    int full = lt_wait(1000);
    lt_where("end of the test", t0);
    int d2 = lens_info.focus_dist, p2 = lens_info.focus_pos;
    while (rawrec_running() && !ml_shutdown_requested) msleep(100);
    /* a step Canon only queued would run now, back in standby */
    lt_where("clip ended", t0);
    for (int i = 0; i < 3 && !ml_shutdown_requested && !rawrec_running(); i++) { msleep(1000); lt_where("standby", t0); }
    if (ml_shutdown_requested) return;
    snprintf(lt_last, sizeof(lt_last), "mode %d: %s, %d > %d > %d cm", m, mf ? "lens is on MF" : servo ? "Movie Servo AF is on" : a + b == 2 * LT_STEPS ? "steps sent" : "steps refused",
             d0, d1, d2);
    lt_add("  result: %d + %d steps accepted%s, dist %d > %d > %d, pos %d > %d > %d\n", a, b, full ? "" : " (clip ended early)", d0, d1, d2, p0, p1, p2);
    FILE *f = FIO_CreateFileOrAppend(LT_LOG);
    if (f) { FIO_WriteFile(f, lt_buf, lt_len); FIO_CloseFile(f); }
    NotifyBox(5000, "Lens test, %s", lt_last);
}

static void lt_task(void *unused)
{
    while (lt_on && !ml_shutdown_requested)
    {
        msleep(100);
        if (!rawrec_running()) continue;
        lt_clip();
        while (rawrec_running() && !ml_shutdown_requested) msleep(100);
    }
    lt_task_alive = 0;
}

static MENU_SELECT_FUNC(lt_select)
{
    lt_on = !lt_on;
    if (lt_on && !lt_task_alive) { lt_task_alive = 1; task_create("lens_test", 0x1c, 0x1000, lt_task, 0); }
}

static MENU_UPDATE_FUNC(lt_update)
{
    MENU_SET_VALUE(lt_on ? "ON" : "OFF");
    MENU_SET_ICON(MNI_BOOL(lt_on), 0);
    if (is_manual_focus()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Set the lens to AF.");
    else if (is_continuous_af()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Turn Movie Servo AF off in Canon's menu.");
    else if (lt_last[0]) MENU_SET_WARNING(MENU_WARN_INFO, "Last: %s", lt_last);
}

static struct menu_entry lt_menu[] = {
    {
        .name   = "Lens test in REC",
        .select = lt_select,
        .update = lt_update,
        .help   = "3 s into each raw clip: focus moves nearer, waits, moves back.",
        .help2  = "Record at least 10 s. Lens on AF, Movie Servo AF off.",
    },
};

static void lt_init(void *unused) { menu_add("Debug", lt_menu, COUNT(lt_menu)); }

INIT_FUNC("lenstest_r", lt_init);

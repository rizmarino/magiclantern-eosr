/* riz/eosr-dmlog: capture Canon's own debug log for the live-view classes.
 *
 * Debug -> LV log capture. Uses only Canon's DbgMgr store levels and dumpf;
 * nothing in ROM is patched. Mutes all classes except the live-view ones,
 * waits for a live-view change (LV on/off, photo/movie, recording, panel/EVF,
 * zoom), keeps logging 1.5 s after it, then freezes Canon's log buffer by
 * muting everything and saves it with dumpf (LOGnnn.LOG on the card root).
 *
 * v1 findings (2026-10-27): Canon's log buffer holds ~350 KB, ~3.7 s of these
 * classes at 60 fps, so captures must be triggered; dmstop stops storage for
 * good (dmstart doesn't resume it), and storage is already on at boot, so
 * neither is used here.
 * Class IDs come from DryosDebugMsg call sites in the 1.8.0 ROM
 * (~/ml/ghidra/notes/lv-survey.md). Personal diagnostic build, not for upstream.
 *
 * v5.41 additions (desk H1c, ~/ml/ghidra/notes/hfr-desk.md 6d):
 * - Trigger: LV change (as before) or the 1st / 2nd change of m_SensorMode (0xef24 + 0xc), e.g. HFR REC 8 -> 9, or
 *   leaving magnify (8 -> 13 is the 1st change, 13 -> 8 the 2nd).
 * - CMOS words: turns on Canon's own CMOS register log in Sio0DrvCMOS (FUN_e06a19a4 / FUN_e06a1ad2, class 0x8C):
 *   "[REG] CMOS:[0x%08x]" for every word sent to the sensor. Gate: byte RAM 0x68730 != 0 makes each send store the
 *   sending task's name pointer at 0xefc4; the words are printed only if name[0] == that byte. So: write 1, wait for one
 *   send, read the name, write its first char. The gate is cleared again right after the freeze.
 *   Risk: the gate calls Canon's "current task" lookup, which asserts if a send ever runs in interrupt context (desk:
 *   the senders run from state machines driven by tasks, not proven). The gate is opened in a 2 s self-test first, with
 *   LV running steady, so an assert would show up before the actual test. Nothing is written to ROM or flash.
 * - Freeze 0.5 s after a sensor-mode trigger (per-frame CMOS sends fill Canon's ~350 KB buffer in ~2-3 s), and no
 *   dumpf while Canon is in HFR REC (mode 9): the frozen buffer waits until Canon leaves it.
 */
#include "dryos.h"
#include "menu.h"
#include "beep.h"
#include "propvalues.h"
#include "config.h"
#include "consts.h"
#include "timer.h"

extern void dm_set_store_level(uint32_t class, uint32_t level); /* stubs.S, 0xE0563720 */

static const uint8_t lv_classes[] = {
    0xC9,   /* EPPVRM: raw2yuv, LvDev*Controller (movie dev paths) */
    0x9C,   /* LVCOM:  LvBufferController, LvComTim, LvMovieLog */
    0x9D,   /* LVCPTH: MvRawProPath, Path.c */
    0x9E,   /* LVSDV:  SensorDrive */
    0xCA,   /* EPPDEL: DevPathExec, DeliverStage */
    0x93,   /* LVEPP:  VramSubStage, CompositeHdrStage */
    0x8C,   /* CAPD:   ImageSequence / ImageController */
    0xB7,   /* LVEVFD: EvfCommand, Vram */
};

#define LVLOG_AFTER_MS 1500
#define LVLOG_AFTER_SMODE_MS 500

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif
#define LVLOG_SMODE()   MEM(0xef24 + 0xc)               /* m_SensorMode */
#define CMOS_GATE       ((volatile uint8_t *)0x68730)    /* Sio0DrvCMOS debug gate (char) */
#define CMOS_TASKP      ((volatile uint32_t *)0xefc4)    /* Sio0DrvCMOS drv + 0x1c: sender task name pointer */

static int lvlog_trig = 0;      /* 0 LV change, 1 = 1st sensor mode change, 2 = 2nd (not saved: resets at power-on) */
static int lvlog_cmos = 0;      /* 0 OFF, 1 ON (not saved) */
static char lvlog_cmos_task[4][16];
static int lvlog_cmos_ntask;
static char lvlog_cmos_state[32];

static int lvlog_ptr_ok(uint32_t p)
{
    return (p >= 0x1000 && p < 0x40000000) || (p >= 0xE0000000 && p < 0xE2000000);
}

/* remember each distinct sender task name seen at 0xefc4 (any non-zero gate makes every send store it) */
static void lvlog_cmos_sample(void)
{
    uint32_t p = *CMOS_TASKP;
    if (!p || !lvlog_ptr_ok(p)) return;
    char nm[16];
    const char *src = (const char *)p;
    int i;
    for (i = 0; i < 15 && src[i] >= 0x20 && src[i] < 0x7f; i++) nm[i] = src[i];
    nm[i] = 0;
    if (!i) return;
    for (int k = 0; k < lvlog_cmos_ntask; k++)
        if (!strcmp(lvlog_cmos_task[k], nm)) return;
    if (lvlog_cmos_ntask < 4) { snprintf(lvlog_cmos_task[lvlog_cmos_ntask], 16, "%s", nm); lvlog_cmos_ntask++; }
}

/* open Canon's CMOS log gate; returns 1 when the sender task was found and the gate set to its first letter */
static int lvlog_cmos_open(void)
{
    lvlog_cmos_ntask = 0;
    *CMOS_TASKP = 0;
    *CMOS_GATE = 1;                 /* matches no task name: only makes the senders store their task pointer */
    for (int i = 0; i < 100; i++)   /* 2 s self-test: per-frame sends should appear within a frame */
    {
        msleep(20);
        lvlog_cmos_sample();
        if (lvlog_cmos_ntask)
        {
            *CMOS_GATE = (uint8_t)lvlog_cmos_task[0][0];
            snprintf(lvlog_cmos_state, sizeof(lvlog_cmos_state), "on, task %s", lvlog_cmos_task[0]);
            return 1;
        }
    }
    *CMOS_GATE = 0;
    snprintf(lvlog_cmos_state, sizeof(lvlog_cmos_state), "no CMOS send seen in 2 s");
    return 0;
}

static CONFIG_INT("r.lvlog.wait", lvlog_wait_idx, 1);
static const int lvlog_wait_s[] = { 10, 30, 60 };
static volatile int lvlog_busy = 0;
static int lvlog_runs = 0;
static int lvlog_last_trig = 0;

static int lvlog_sig(void)
{
    return (lv ? 1 : 0) | (is_movie_mode() ? 2 : 0) | (RECORDING ? 4 : 0)
         | (R_LV_ON_EVF() ? 8 : 0) | (lv_dispsize << 8);
}

static void lvlog_task(void *unused)
{
    int wait_ms = lvlog_wait_s[lvlog_wait_idx] * 1000;

    dm_set_store_level(0xFF, 15);               /* mute everything (level 15 only) */
    for (int i = 0; i < COUNT(lv_classes); i++)
        dm_set_store_level(lv_classes[i], 0);   /* keep every level of the LV classes */

    lvlog_cmos_state[0] = 0;
    int cmos = lvlog_cmos ? lvlog_cmos_open() : 0;

    int sig0 = lvlog_sig();
    uint32_t sm0 = LVLOG_SMODE(), sm = sm0;
    int nchg = 0;
    DryosDebugMsg(0, 15, "=== riz lvlog v5.41 run %d armed: sig=%x lv=%d movie=%d rec=%d evf=%d dispsize=%d smode=%d trig=%d cmos=%d task=%s gate=%02x",
                  lvlog_runs, sig0, lv, is_movie_mode(), RECORDING, R_LV_ON_EVF(), lv_dispsize, (int)sm0, lvlog_trig,
                  cmos, lvlog_cmos_ntask ? lvlog_cmos_task[0] : "-", *CMOS_GATE);

    int t0 = get_ms_clock(), trig = 0, sig1 = sig0;
    int after = lvlog_trig ? LVLOG_AFTER_SMODE_MS : LVLOG_AFTER_MS;
    while (1)
    {
        msleep(20);
        if (cmos) lvlog_cmos_sample();
        int now = get_ms_clock();
        uint32_t s2 = LVLOG_SMODE();
        if (s2 != sm)
        {
            nchg++;
            DryosDebugMsg(0, 15, "=== riz lvlog run %d sensor mode %d -> %d (change %d) at %d ms",
                          lvlog_runs, (int)sm, (int)s2, nchg, now - t0);
            sm = s2;
            if (!trig && lvlog_trig && nchg >= lvlog_trig)
                trig = now;
        }
        if (!trig && !lvlog_trig && (sig1 = lvlog_sig()) != sig0)
        {
            trig = now;
            DryosDebugMsg(0, 15, "=== riz lvlog v2 run %d TRIGGER: sig %x -> %x after %d ms",
                          lvlog_runs, sig0, sig1, now - t0);
        }
        if (trig && now - trig >= after)
            break;
        if (!trig && now - t0 >= wait_ms)
            break;
    }

    DryosDebugMsg(0, 15, "=== riz lvlog v5.41 run %d freeze: %s sig=%x smode=%d changes=%d",
                  lvlog_runs, trig ? "triggered" : "timeout", lvlog_sig(), (int)LVLOG_SMODE(), nchg);
    if (cmos)
    {
        for (int k = 0; k < lvlog_cmos_ntask; k++)
            DryosDebugMsg(0, 15, "=== riz lvlog CMOS sender task %d: %s", k, lvlog_cmos_task[k]);
    }
    dm_set_store_level(0xFF, 15);               /* freeze Canon's log buffer */
    *CMOS_GATE = 0;                             /* close Canon's CMOS log gate */
    /* no card write while Canon records HFR (mode 9): the buffer is frozen, so wait */
    for (int i = 0; i < 1200 && LVLOG_SMODE() == 9; i++)
        msleep(100);
    msleep(200);
    call("dumpf");

    lvlog_last_trig = trig ? 1 : 0;
    lvlog_runs++;
    /* no CONFIG_BEEP on the R: show the result on screen instead */
    NotifyBox(6000, "%s%s%s", trig ? "LV log: DONE (change caught)" : "LV log: DONE (timed out, no change)",
              lvlog_cmos ? ", CMOS " : "", lvlog_cmos ? lvlog_cmos_state : "");
    info_led_blink(trig ? 1 : 3, 100, 100);
    lvlog_busy = 0;
}

static MENU_SELECT_FUNC(lvlog_select)
{
    if (lvlog_busy)
        return;
    lvlog_busy = 1;
    task_create("lvlog_task", 0x1e, 0x1000, lvlog_task, 0);
}

static MENU_UPDATE_FUNC(lvlog_update)
{
    if (lvlog_busy)
        MENU_SET_VALUE("waiting%s%s", lvlog_cmos_state[0] ? ", CMOS " : "...", lvlog_cmos_state);
    else if (lvlog_runs)
        MENU_SET_VALUE("%d saved, last %s%s%s", lvlog_runs, lvlog_last_trig ? "triggered" : "timed out",
                       lvlog_cmos_state[0] ? ", CMOS " : "", lvlog_cmos_state);
    else
        MENU_SET_VALUE("wait %ds", lvlog_wait_s[lvlog_wait_idx]);
}

static struct menu_entry lvlog_menu[] = {
    {
        .name   = "LV log capture",
        .select = lvlog_select,
        .update = lvlog_update,
        .help   = "Saves Canon's LV log around the next LV change (mode, rec, EVF).",
        .help2  = "SET, close menu, make ONE change, wait for DONE message.",
        .children = (struct menu_entry[]) {
            {
                .name    = "Max wait",
                .priv    = &lvlog_wait_idx,
                .max     = 2,
                .choices = CHOICES("10 s", "30 s", "60 s"),
                .help    = "How long to wait for a change before saving anyway.",
            },
            {
                .name    = "Trigger",
                .priv    = &lvlog_trig,
                .max     = 2,
                .choices = CHOICES("LV change", "1st sensor mode chg", "2nd sensor mode chg"),
                .help    = "v5.41: sensor mode = m_SensorMode (HFR REC 8->9 = 1st; magnify in = 1st, out = 2nd).",
                .help2   = "Not saved: back to LV change at power-on.",
            },
            {
                .name    = "CMOS words",
                .priv    = &lvlog_cmos,
                .max     = 1,
                .choices = CHOICES("OFF", "ON"),
                .help    = "v5.41 research: Canon's own log of every sensor register word ([REG] CMOS lines).",
                .help2   = "Not saved: OFF at power-on. 2 s self-test when you press SET on LV log capture.",
            },
            MENU_EOL
        },
    },
};

static void lvlog_init(void *unused)
{
    menu_add("Debug", lvlog_menu, COUNT(lvlog_menu));
}

INIT_FUNC("lvlog", lvlog_init);

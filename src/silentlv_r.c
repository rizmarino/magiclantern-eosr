/* EOS R 1.8.0: silent H burst without the live view restart between frames (Shoot > Silent burst > No live view).
 *
 * Canon stops and restarts live view between two frames of a silent High-speed burst (release scenario seq 61, One-Shot
 * AF / MF). Without that the ~141-147 ms floor drops to ~109 ms; at the 9.0 setting it runs a steady 8.8 fps (camera
 * 2026-12-29, test build v5.150-nolv3: 66 frames clean, screen frozen on a picture until the burst ends).
 * Seq 62 (Servo AF) is never touched. Desk study + camera results: ghidra/notes/silent-noLV-desk.md.
 *
 * v5.152: live view can also come back in every 2nd or 3rd gap. Step 0 of AFTER decides for that gap (slv_after_0), the
 * CONTI after it goes by the same decision, so a gap either has all of Canon's live view steps or none.
 *
 * v5.152-test3: LvGoHighSpeed (CONTI) makes the next photo wait for a new exposure reading (PoAeCtrl, WaitRel 0x10). A reading
 * that misses its live view frame is made up for in the next gap; without live view there none came, and Canon ended the burst
 * with the shutter still held (camera 2026-12-31: 4 of 4 stops had the flag, 14 of 14 gaps without it went on). So a gap
 * without live view drops the wait with Canon's own function; the photo uses the last reading, as with "Always".
 *
 * Canon runs a frame as step lists (ENTER, then AFTER / CONTI per frame, EXIT) and reads a list's {address, count} when
 * the scene starts. Our AFTER, CONTI and EXIT live in RAM; their pointers in the remapped page 0xE1187000 are set when the
 * option is turned on and put back when it is turned off, both ONLY while nothing is being released (slv_sync).
 * Never swap them during a burst: up to test9 our AFTER / EXIT did, and at a full buffer Canon started its own EXIT with
 * OUR count (camera 2026-12-30; the entry straddles two cache lines). Its EXIT has no LvReady / LvSet, so LvGo waited for
 * ever. An AFTER without live view has not run LvReady / LvSet, so EXIT does it. An EXIT after an AFTER with live view, or
 * without any AFTER (nothing taken), must act like Canon's: slv_exit_lv then completes the extra steps without running them. */
#include "dryos.h"
#include "mem.h"
#include "romremap_r.h"
#include "silentlv_r.h"
#ifdef R_BURSTLOG
#include "burstlog_r.h"
#else
#define bl_state(at)
#endif

#define SLV_SCN      0xE1187A78         /* seq 61: 5 scenes {steps, count, name}: ENTER AFTER CONTI EXIT CANCEL */
#define SLV_ENTRY(s) (SLV_SCN + (s) * 12)
#ifndef SLV_HOST
#define SLV_LOCK()       uint32_t slv_irq = cli()
#define SLV_UNLOCK()     sei(slv_irq)
#define SLV_CALL(f, ctx) ((void (*)(uint32_t *))(f))(ctx)
/* no step list running: Canon's engine has 4 units of 0x630 bytes, +4 = the list a unit runs, 0 when it is done */
static int slv_idle(void)
{
    uint32_t base = *(volatile uint32_t *)0xEC10;
    if (base < 0x1000 || base >= 0x80000000 || (base & 3)) return 0;
    for (int k = 0; k < 4; k++) if (*(volatile uint32_t *)(base + k * 0x630 + 4)) return 0;
    return 1;
}
#endif

#ifndef SLV_AE_WAIT
#define F_AE_PERMIT 0xE01EDB51          /* PoAeCtrl: 0 = do not wait for a reading (Canon: LvCtrl, "RleaseOnSuspend_Force_Permit") */
static int slv_ae_wait(void)            /* PoAeCtrl +4: 1 = the next photo waits for a reading */
{
    uint32_t p = *(volatile uint32_t *)0xB220;
    return p >= 0x1000 && p < 0x40000000 && !(p & 3) && *(volatile uint32_t *)(p + 4) == 1;
}
#define SLV_AE_WAIT() slv_ae_wait()
#define SLV_AE_GO()   ((void (*)(int))F_AE_PERMIT)(0)
#endif

enum { SC_ENTER = 0, SC_AFTER, SC_CONTI, SC_EXIT };
#define F_AFTER_0   0xE0910C0D          /* ShootCheckSimpleLvPermission, step 0 of AFTER: the engine starts it first */
#define F_AFTER_END 0xE0910121          /* PoEventShootEnd, last step of AFTER */
#define F_STEP_DONE 0xE051720F          /* completes a step: f(ctx), ctx[0] = step number */
#define F_EXIT_END  0xE091005F          /* LvForceReleaseEnd, last step of EXIT */

struct slv_step { uint32_t func, z0, pred[2], succ[2], name, z1; };     /* Canon's 0x20-byte step */
struct slv_def  { uint32_t func, plo, phi; };                           /* Canon's function, steps it waits for */

/* the live view steps of Canon's AFTER and CONTI. Our copies of the two lists keep all of Canon's steps, order and counts;
 * these go through slv_lv_after / slv_lv_conti, which complete them without running them in a gap without live view */
static const uint32_t slv_lv_a[] = {
    0xE090FA25,     /* LvAeGetSimpleLvAv */
    0xE090F23F,     /* LvReady */
    0xE090F259,     /* LvSet */
    0xE090FF05,     /* LvAfWaitFocusLensDriveStartTiming */
    0xE022713F,     /* LensLvEmdTimeReq */
    0xE0226F77,     /* LensNotifySimpleLv */
    0xE0226FAF,     /* LensSimpleLvEmdOpen */
    0xE0226FDF,     /* LensSimpleLvEmdClose */
    0xE090F7B9,     /* LvAfPredictDriveStartForLv */
};
static const uint32_t slv_lv_c[] = {
    0xE090FF05,     /* LvAfWaitFocusLensDriveStartTiming */
    0xE090F2B1,     /* LvGoHighSpeed */
    0xE090F213,     /* LvStop */
    0xE090F359,     /* LvFrameExposureEndReq */
    0xE090F5DB,     /* LvAfPredictDriveStartForRelease */
};
#define SLV_EXIT_LV 7                   /* the first 7 steps are not in Canon's EXIT: they go through slv_exit_lv */
static const struct slv_def slv_d_exit[] = {
    { 0xE090FA25, 0x0000, 0 },      /*  0 LvAeGetSimpleLvAv */
    { 0xE022713F, 0x0000, 0 },      /*  1 LensLvEmdTimeReq */
    { 0xE0226F77, 0x0003, 0 },      /*  2 LensNotifySimpleLv */
    { 0xE0226FAF, 0x0004, 0 },      /*  3 LensSimpleLvEmdOpen */
    { 0xE0226FDF, 0x0008, 0 },      /*  4 LensSimpleLvEmdClose */
    { 0xE090F23F, 0x0001, 0 },      /*  5 LvReady */
    { 0xE090F259, 0x0020, 0 },      /*  6 LvSet */
    { 0xE090F27F, 0x0050, 0 },      /*  7 LvGo */
    { 0xE090FF83, 0x0000, 0 },      /*  8 LvHighSpeedImageReview_ExitRel */
    { 0xE0226691, 0x0000, 0 },      /*  9 AeUnlockNextExposureParam */
    { 0xE090F541, 0x0000, 0 },      /* 10 LvAfReleaseEnd */
    { 0xE02270A3, 0x0010, 0 },      /* 11 LensReleaseEnd */
    { 0xE0910553, 0x0000, 0 },      /* 12 PostureRefreshResume */
    { 0xE091005F, 0x1F80, 0 },      /* 13 LvForceReleaseEnd: the last one */
};

/* allocated on first use and kept: no Canon heap spent while the option has never been on */
#define N_AFTER 17
#define N_CONTI 38
struct slv_lists { struct slv_step after[N_AFTER], conti[N_CONTI], exit[COUNT(slv_d_exit)]; };
static struct slv_lists *slv;
static uint32_t slv_canon[4][3];        /* the ROM entries of ENTER, AFTER, CONTI, EXIT */
static uint8_t *slv_page;
static int slv_ready;
static volatile int slv_want, slv_in;   /* option on; our lists are in */
static volatile int slv_skip;           /* this gap (AFTER + CONTI) is without live view */
static volatile int slv_burst;          /* the last AFTER left live view out: EXIT must prepare it */
static volatile int slv_every;          /* live view in every Nth gap; 0 = never */
static int slv_gap;                     /* gaps since the burst or its last pause began */
static int slv_n[3];                    /* gaps with / without live view, readings not waited for, since power-on (freeze log) */

static void slv_entry(int scene, uint32_t steps, uint32_t n)
{
    volatile uint32_t *e = (volatile uint32_t *)(slv_page + (SLV_ENTRY(scene) & 0xFFF));
    e[0] = steps; e[1] = n;             /* e[2], the name, stays Canon's */
    romremap_flush((void *)e, 8);
}
static void slv_back(int scene) { slv_entry(scene, slv_canon[scene][0], slv_canon[scene][1]); }

static void slv_after_0(uint32_t *ctx)
{
    int e = slv_every;
    slv_skip = !e || ++slv_gap % e;     /* the first gap is without: as fast as it gets for short bursts */
    slv_n[slv_skip]++;
    bl_state(slv_skip ? 11 : 1);
    if (slv_skip && SLV_AE_WAIT()) { slv_n[2]++; SLV_AE_GO(); }     /* the scene starts in Canon's photo task: the right one */
    SLV_CALL(F_AFTER_0, ctx);
}
static uint32_t slv_canon_func(int scene, uint32_t step) { return ((const struct slv_step *)slv_canon[scene][0])[step].func; }
static void slv_lv_after(uint32_t *ctx) { SLV_CALL(slv_skip ? F_STEP_DONE : slv_canon_func(SC_AFTER, ctx[0]), ctx); }
static void slv_lv_conti(uint32_t *ctx) { SLV_CALL(slv_skip ? F_STEP_DONE : slv_canon_func(SC_CONTI, ctx[0]), ctx); }
static void slv_after_end(uint32_t *ctx)
{
    slv_burst = slv_skip;
    bl_state(2);
    SLV_CALL(F_AFTER_END, ctx);         /* completes the step, may start the next scene */
}
static void slv_exit_end(uint32_t *ctx)
{
    slv_burst = slv_skip = slv_gap = 0;
    bl_state(3);
    SLV_CALL(F_EXIT_END, ctx);
}
/* the EXIT steps that Canon has in AFTER: only when the last AFTER left them out */
static void slv_exit_lv(uint32_t *ctx)
{
    SLV_CALL(slv_burst ? slv_d_exit[ctx[0]].func : F_STEP_DONE, ctx);
}

/* Canon's step for a function, from seq 61's own lists (proves the ROM is the one the lists were made for) */
static const struct slv_step *slv_find(uint32_t func)
{
    for (int s = SC_ENTER; s <= SC_EXIT; s++)
        for (uint32_t i = 0; i < slv_canon[s][1]; i++)
        {
            const struct slv_step *st = (const struct slv_step *)slv_canon[s][0] + i;
            if (st->func == func) return st;
        }
    return NULL;
}

/* Canon's own list with the live view steps (and for AFTER the first and last step) pointed at our functions */
static int slv_copy(struct slv_step *s, int scene, int n, const uint32_t *lv, int nlv, uint32_t to)
{
    int found = 0;
    memcpy(s, (const void *)slv_canon[scene][0], n * sizeof(*s));
    for (int i = 0; i < n; i++)
    {
        uint32_t f = s[i].func;
        for (int k = 0; k < nlv; k++) if (f == lv[k]) { s[i].func = to; found++; }
        if (scene == SC_AFTER && f == F_AFTER_END) { s[i].func = (uint32_t)slv_after_end; found++; }
        if (scene == SC_AFTER && f == F_AFTER_0 && !i) { s[i].func = (uint32_t)slv_after_0; found++; }
    }
    romremap_flush(s, n * sizeof(*s));
    return found != nlv + (scene == SC_AFTER ? 2 : 0);
}

static int slv_make_exit(struct slv_step *s)
{
    const struct slv_def *d = slv_d_exit;
    int n = COUNT(slv_d_exit);
    memset(s, 0, n * sizeof(*s));
    for (int i = 0; i < n; i++)
    {
        const struct slv_step *c = slv_find(d[i].func);
        if (!c) return 1;
        s[i].func = d[i].func == F_EXIT_END ? (uint32_t)slv_exit_end : i < SLV_EXIT_LV ? (uint32_t)slv_exit_lv : d[i].func;
        s[i].name = c->name;
        s[i].pred[0] = d[i].plo; s[i].pred[1] = d[i].phi;
        for (int j = 0; j < n; j++) if ((d[j].plo >> i) & 1) s[i].succ[0] |= 1u << j;
    }
    romremap_flush(s, n * sizeof(*s));
    return 0;
}

/* 0, or the step that failed; nothing is active yet afterwards */
static int slv_setup(void)
{
    static const uint32_t want[4][2] = { { 0xE1202738, 23 }, { 0xE1202A18, N_AFTER }, { 0xE1202C38, N_CONTI }, { 0xE12030F8, 7 } };
    if (slv_ready) return 0;
    if (romremap_init()) return -21;
    slv_page = romremap_ram(SLV_SCN & ~0xFFF);
    if (!slv_page) return -22;
    for (int s = SC_ENTER; s <= SC_EXIT; s++)
    {
        for (int w = 0; w < 3; w++) slv_canon[s][w] = ((volatile uint32_t *)SLV_ENTRY(s))[w];
        if (slv_canon[s][0] != want[s][0] || slv_canon[s][1] != want[s][1]) return -23;
    }
    if (!slv) slv = malloc(sizeof(*slv));
    if (!slv || (uint32_t)slv >= 0x40000000) return -26;      /* plain cacheable RAM only */
    if (slv_copy(slv->after, SC_AFTER, N_AFTER, slv_lv_a, COUNT(slv_lv_a), (uint32_t)slv_lv_after)
        || slv_copy(slv->conti, SC_CONTI, N_CONTI, slv_lv_c, COUNT(slv_lv_c), (uint32_t)slv_lv_conti)
        || slv_make_exit(slv->exit)) return -24;
    slv_ready = 1;
    return 0;
}

/* bring the pointers in line with the option; quiet = no photo job in progress. 0 = ok or not yet */
int slv_sync(int quiet)
{
    static const uint8_t sc[3] = { SC_AFTER, SC_CONTI, SC_EXIT };
    int bad = 0;
    if (!slv_ready || slv_want == slv_in || !quiet) return 0;
    SLV_LOCK();
    if (slv_idle())
    {
        const uint32_t ours[3][2] = { { (uint32_t)slv->after, N_AFTER }, { (uint32_t)slv->conti, N_CONTI },
                                      { (uint32_t)slv->exit, COUNT(slv_d_exit) } };
        int in = slv_want;
        for (int i = 0; i < 3; i++) if (in) slv_entry(sc[i], ours[i][0], ours[i][1]); else slv_back(sc[i]);
        for (int i = 0; in && i < 3; i++)       /* as Canon will read them */
        {
            volatile uint32_t *e = (volatile uint32_t *)SLV_ENTRY(sc[i]);
            if (e[0] != ours[i][0] || e[1] != ours[i][1]) bad = 1;
        }
        if (bad) { for (int i = 0; i < 3; i++) slv_back(sc[i]); slv_want = in = 0; }
        slv_in = in; slv_burst = slv_skip = slv_gap = 0;
    }
    SLV_UNLOCK();
    return bad ? -25 : 0;
}

/* v5.153: Canon has dropped our page tables, so its own step lists are in. Ours come back only between bursts: a burst that
 * mixed the two would skip live view steps Canon has started, or prepare live view twice */
int slv_again(void)
{
    int done = 0;
    SLV_LOCK();
    if (!slv_in || slv_idle())
    {
        done = romremap_again();
        if (done) slv_burst = slv_skip = slv_gap = 0;
    }
    SLV_UNLOCK();
    return done;
}

/* mode: 0 = Canon's live view, or SLV_NEVER / SLV_3RD / SLV_2ND. 0 = ok. On / off during a burst waits for the end of it
 * (slv_sync is called again from st_fb_task); between two modes it counts from the next gap */
int slv_set(int mode, int quiet)
{
    static const uint8_t every[] = { 0, 0, 3, 2 };
    if (!mode && !slv_ready) return 0;
    int err = slv_setup();
    if (err) return err;
    if (mode) slv_every = every[mode];
    slv_want = !!mode;
    return slv_sync(quiet);
}

/* gaps with / without live view since power-on while our lists were in; returns 1 if they are in, + 10 x every Nth */
int slv_stats(int *with, int *without, int *late)
{
    *with = slv_n[0]; *without = slv_n[1]; *late = slv_n[2];
    return slv_in ? 1 + 10 * slv_every : 0;
}

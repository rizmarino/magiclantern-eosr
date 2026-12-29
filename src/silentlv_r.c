/* EOS R 1.8.0: silent H burst without the live view restart between frames (Shoot > Silent burst > No live view).
 *
 * Canon stops and restarts live view between two frames of a silent High-speed burst (release scenario seq 61, One-Shot
 * AF / MF). Without that the ~141-147 ms floor drops to ~109 ms; at the 9.0 setting it runs a steady 8.8 fps (camera
 * 2026-12-29, test build v5.150-nolv3: 66 frames clean, screen frozen on a picture until the burst ends).
 * Seq 62 (Servo AF) is never touched. Desk study + camera results: ghidra/notes/silent-noLV-desk.md.
 *
 * Canon runs a frame as step lists (ENTER, then AFTER / CONTI per frame, EXIT) and reads a list's pointer when the scene
 * starts. Our lists live in RAM; only pointers in the remapped page 0xE1187000 change:
 *   option on:          AFTER = ours
 *   end of our AFTER:   CONTI, EXIT = ours (a burst that ends before its first AFTER still gets Canon's EXIT)
 *   end of our EXIT:    CONTI, EXIT = Canon's; a switch-off made during the burst takes effect here
 * AFTER, CONTI and EXIT must match: ours has no LvReady / LvSet in AFTER, so EXIT brings live view back. */
#include "dryos.h"
#include "mem.h"
#include "romremap_r.h"
#include "silentlv_r.h"

#define SLV_SCN      0xE1187A78         /* seq 61: 5 scenes {steps, count, name}: ENTER AFTER CONTI EXIT CANCEL */
#define SLV_ENTRY(s) (SLV_SCN + (s) * 12)
#ifndef SLV_HOST
#define SLV_LOCK()       uint32_t slv_irq = cli()
#define SLV_UNLOCK()     sei(slv_irq)
#define SLV_CALL(f, ctx) ((void (*)(uint32_t *))(f))(ctx)
#endif

enum { SC_ENTER = 0, SC_AFTER, SC_CONTI, SC_EXIT };
#define F_AFTER_END 0xE0910121          /* PoEventShootEnd, last step of AFTER */
#define F_EXIT_END  0xE091005F          /* LvForceReleaseEnd, last step of EXIT */

struct slv_step { uint32_t func, z0, pred[2], succ[2], name, z1; };     /* Canon's 0x20-byte step */
struct slv_def  { uint32_t func, plo, phi; };                           /* Canon's function, steps it waits for */

/* desk study appendix A: Canon's steps minus the live view ones; the successors are worked out from the predecessors */
static const struct slv_def slv_d_after[] = {
    { 0xE0910C0D, 0x00, 0 },        /* 0 ShootCheckSimpleLvPermission */
    { 0xE0910BC1, 0x01, 0 },        /* 1 ShootRequestTransendTime */
    { 0xE0910B59, 0x02, 0 },        /* 2 ShootTransendCheck */
    { 0xE0910A55, 0x02, 0 },        /* 3 ShootReleaseEnd */
    { 0xE0910121, 0xCF, 0 },        /* 4 PoEventShootEnd: the last one */
    { 0xE09111EB, 0x00, 0 },        /* 5 StroboGetFlashResult */
    { 0xE09104A7, 0x20, 0 },        /* 6 PoSetAfterDataToJob */
    { 0xE0226F47, 0x00, 0 },        /* 7 LensNotifyAfterRelease */
};
static const struct slv_def slv_d_conti[] = {
    { 0xE0226E59, 0x10000000, 0 },  /*  0 LensReleaseEmdOpen */
    { 0xE0910A25, 0x00000000, 0 },  /*  1 ShootReleaseStart */
    { 0xE09107BD, 0x00000000, 0 },  /*  2 PoDummyStep */
    { 0xE09107DD, 0x00000400, 0 },  /*  3 PoDummyStep9 */
    { 0xE02262E7, 0x400880EC, 1 },  /*  4 AeAfCaptureCheck */
    { 0xE09107CD, 0x00000000, 0 },  /*  5 PoDummyStep5 */
    { 0xE09100E5, 0x00000000, 0 },  /*  6 PoEventShootStart */
    { 0xE0910A7F, 0x00000402, 0 },  /*  7 ShootPrepareExposure */
    { 0xE0910AD3, 0x00000010, 0 },  /*  8 ShootExposure */
    { 0xE0910145, 0x89902100, 0 },  /*  9 PoEventExposureEnd */
    { 0xE0910199, 0x20000000, 0 },  /* 10 PoCreateJob */
    { 0xE09101E1, 0x00000010, 0 },  /* 11 PoWaitCapready */
    { 0xE091048D, 0x00000800, 0 },  /* 12 PoExposureStart */
    { 0xE0910133, 0x00000800, 0 },  /* 13 PoEventExposureStart */
    { 0xE022652B, 0x00001000, 0 },  /* 14 AeReCalcExposureParam_Kick */
    { 0xE09107E1, 0x00000000, 0 },  /* 15 PoDummyMechaGetRushEndTime */
    { 0xE09107C1, 0x00000010, 0 },  /* 16 PoDummyStep2 */
    { 0xE09107C5, 0x00000010, 0 },  /* 17 PoDummyStep3 */
    { 0xE0910D31, 0x00000000, 0 },  /* 18 StroboPrepareRelease */
    { 0xE0910F31, 0x00040000, 0 },  /* 19 StroboReadyMainFlash */
    { 0xE09110CF, 0x00000010, 0 },  /* 20 StroboStartMainFlash */
    { 0xE0911157, 0x00020000, 0 },  /* 21 StroboNotifyRearCurtainWait */
    { 0xE0910773, 0x00020000, 0 },  /* 22 PoWaitRearCurtainCloseStart */
    { 0xE091118D, 0x00200000, 0 },  /* 23 StroboNotifyRearCurtainRunTime */
    { 0xE09111C1, 0x00010000, 0 },  /* 24 StroboNotifyRearCurtainComplete */
    { 0xE091052D, 0x00400000, 0 },  /* 25 BatteryCheckOnRelease */
    { 0xE09107C9, 0x02000000, 0 },  /* 26 PoDummyStep4 */
    { 0xE09107D1, 0x04000000, 0 },  /* 27 PoDummyStep6 */
    { 0xE0226D87, 0x00000000, 1 },  /* 28 LensNotifyRelease */
    { 0xE022700F, 0x00000001, 0 },  /* 29 LensReleaseEmdClose_Kick */
    { 0xE0227067, 0x20000000, 0 },  /* 30 LensReleaseEmdClose_Check */
    { 0xE0226ECD, 0x00000010, 0 },  /* 31 LensReleaseShutter */
    { 0xE02270C9, 0x00000000, 0 },  /* 32 LensReleaseEmdTimeReq */
};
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
struct slv_lists { struct slv_step after[COUNT(slv_d_after)], conti[COUNT(slv_d_conti)], exit[COUNT(slv_d_exit)]; };
static struct slv_lists *slv;
static uint32_t slv_canon[4][3];        /* the ROM entries of ENTER, AFTER, CONTI, EXIT */
static uint8_t *slv_page;
static int slv_ready;
static volatile int slv_want, slv_burst;        /* option on; between our first AFTER and our EXIT */

static void slv_entry(int scene, uint32_t steps, uint32_t n)
{
    volatile uint32_t *e = (volatile uint32_t *)(slv_page + (SLV_ENTRY(scene) & 0xFFF));
    e[0] = steps; e[1] = n;             /* e[2], the name, stays Canon's */
    romremap_flush((void *)e, 8);
}
static void slv_back(int scene) { slv_entry(scene, slv_canon[scene][0], slv_canon[scene][1]); }

static void slv_after_end(uint32_t *ctx)
{
    SLV_LOCK();
    if (!slv_burst)
    {
        slv_entry(SC_CONTI, (uint32_t)slv->conti, COUNT(slv_d_conti));
        slv_entry(SC_EXIT, (uint32_t)slv->exit, COUNT(slv_d_exit));
        slv_burst = 1;
    }
    SLV_UNLOCK();
    SLV_CALL(F_AFTER_END, ctx);         /* completes the step, may start the next scene */
}
static void slv_exit_end(uint32_t *ctx)
{
    SLV_LOCK();
    slv_back(SC_CONTI);
    slv_back(SC_EXIT);
    if (!slv_want) slv_back(SC_AFTER);
    slv_burst = 0;
    SLV_UNLOCK();
    SLV_CALL(F_EXIT_END, ctx);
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

static int slv_make(struct slv_step *s, const struct slv_def *d, int n)
{
    memset(s, 0, n * sizeof(*s));
    for (int i = 0; i < n; i++)
    {
        const struct slv_step *c = slv_find(d[i].func);
        if (!c) return 1;
        s[i].func = d[i].func == F_AFTER_END ? (uint32_t)slv_after_end
                  : d[i].func == F_EXIT_END  ? (uint32_t)slv_exit_end : d[i].func;
        s[i].name = c->name;
        s[i].pred[0] = d[i].plo; s[i].pred[1] = d[i].phi;
        for (int j = 0; j < n; j++)
            if ((i < 32 ? d[j].plo >> i : d[j].phi >> (i - 32)) & 1) s[i].succ[j >> 5] |= 1u << (j & 31);
    }
    romremap_flush(s, n * sizeof(*s));
    return 0;
}

/* 0, or the step that failed; nothing is active yet afterwards */
static int slv_setup(void)
{
    static const uint32_t want[4][2] = { { 0xE1202738, 23 }, { 0xE1202A18, 17 }, { 0xE1202C38, 38 }, { 0xE12030F8, 7 } };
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
    if (slv_make(slv->after, slv_d_after, COUNT(slv_d_after)) || slv_make(slv->conti, slv_d_conti, COUNT(slv_d_conti))
        || slv_make(slv->exit, slv_d_exit, COUNT(slv_d_exit))) return -24;
    slv_ready = 1;
    return 0;
}

/* 0 = ok. Off during a burst: that burst finishes without live view, then Canon's lists are back */
int slv_set(int on)
{
    if (!on && !slv_ready) return 0;
    int err = slv_setup();
    if (err) return err;
    SLV_LOCK();
    slv_want = on;
    if (on) slv_entry(SC_AFTER, (uint32_t)slv->after, COUNT(slv_d_after));
    else if (!slv_burst) slv_back(SC_AFTER);
    SLV_UNLOCK();
    if (on && *(volatile uint32_t *)SLV_ENTRY(SC_AFTER) != (uint32_t)slv->after)
    {
        slv_want = 0;
        slv_back(SC_AFTER);
        return -25;
    }
    return 0;
}

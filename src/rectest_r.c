/* riz/eosr-dmlog v13: frame-synchronous LV raw record test (EOS R 1.8.0).
 * Personal diagnostic build, not for upstream.
 *
 * v12 showed the card keeps up (110 MiB/s with ~15 MB writes) but a polling
 * capture loop at task priority 0x1e is starved in LV (msleep(1) = 2..46 ms):
 * at 29.97p 26 frames were never seen, 45 saved twice and 16 torn.
 * v13 syncs to the frame instead of polling:
 *  - IRQ sync: Mem1Path (lv_save_raw) programs EDMAC port 3 and registers an
 *    empty complete-CBR (0xE0638680: bx lr) with RegisterEDmacCompleteCBR
 *    (0xE0535A82). The EDMAC ISR (0xE0537990) calls table[port] = {cbr, ctx}
 *    at RAM 0x73DE8 on transfer complete. We swap port 3's cbr for a wrapper
 *    (records time + row hashes, wakes the capture task, then calls Canon's
 *    cbr) and put it back afterwards (only if Canon hasn't replaced it).
 *  - Timer sync (fallback / for comparison): HPTimer wakes the capture task
 *    3 ms before the next frame is due, then it polls briefly.
 *  - Capture task at priority 0x12; it blocks between frames and never spins
 *    for long. Duplicate guard: a frame whose bottom crop row equals the last
 *    saved frame's is skipped.
 * Before recording, a 1 s survey (HPTimer sampling the crop's top/bottom rows
 * every 1 ms, plus the IRQ log) measures frame period, readout and where the
 * IRQ falls; raw data -> ML/RTnn.SYN. Auto mode uses IRQ sync only if the
 * survey shows one IRQ per new frame.
 * Buffers/writer as v12: contiguous shoot_malloc chunks of ~16 MB, one
 * FIO_WriteFile per chunk -> ML/RTnn.BIN (.Bxx every ~2 GB); log
 * ML/RECTEST.TXT, per-frame ML/RTnn.IDX.
 * Every DMA wait has a timeout; on a timeout EDMAC is reset and released and
 * the run stops. No ROM writes, no property changes; the only write to Canon
 * RAM is the port-3 CBR pointer, restored at the end.
 */
#include "dryos.h"
#include "logtext.h"
#include "menu.h"
#include "propvalues.h"
#include "timer.h"
#include "mem.h"
#include "exmem.h"
#include "fio-ml.h"
#include "config.h"
#include "bmp.h"
#include "gui-common.h"
#include "property.h"   /* LVMS_ENABLE_MOVIE (crop marker) */
#include "zebra.h"      /* get_global_draw (crop marker) */
#ifndef RT_HOST
#include "romremap_r.h"  /* v5.42 romremap_flush (HFR rows words) */
#endif
#include "hfrtall_r.h"   /* v5.43 taller HFR readout (host: glue.c stubs) */
#include "hfrsolo_r.h"   /* v5.103 HFR raw without Canon's recording */
#include "caf_r.h"       /* v5.146 contrast AF in 4K raw uncropped */

#ifndef RT_HOST
static void *(*const ErscCreateLockEntry)(uint32_t *ids, int n) = (void *)0xE054761F;
static int   (*const ErscLock)(void *entry)                     = (void *)0xE0547807;
static int   (*const ErscUnlock)(void *entry)                   = (void *)0xE05478A7;
static int   (*const ErscDelete)(void *entry)                   = (void *)0xE0547703;
static int   (*const ErscCheck)(void *entry)                    = (void *)0xE0547799; /* 0 free, 0x1F busy */
static void  (*const PwrSubChipOn)(const void *list)            = (void *)0xE0671743;
static void  (*const PwrSubChipOff)(const void *list)           = (void *)0xE0671771;
static void  (*const M2mSetup)(uint32_t *ports)                 = (void *)0xE0712BAD; /* {rd, wr} */
static void  (*const M2mSetCbr)(void (*cbr)(void *), void *ctx) = (void *)0xE0712CA1;
static void  (*const M2mResetCbr)(void)                         = (void *)0xE0712CAB;
static void  (*const M2mSetAddr)(uint32_t *addr)                = (void *)0xE0712D87; /* {src, dst} */
static void  (*const M2mSetInfo)(uint32_t *p)                   = (void *)0xE0712DA1; /* {rd_info*, wr_info*, bitmode} */
static void  (*const M2mStart)(void)                            = (void *)0xE0712CB7;
static void  (*const EdmacUnregCbr)(int port)                   = (void *)0xE0535E17;
static void  (*const EdmacBoomerOff)(int port)                  = (void *)0xE0535F77;
static void  (*const EdmacReset)(int port)                      = (void *)0xE0535999;
#define RT_DMA_TIMER() GET_DIGIC_TIMER()
#define RT_SYNC_CACHES() sync_caches()
#define RT_DMB() asm volatile("dmb" ::: "memory")
#define RT_CALL_ORIG(f, ctx) ((void (*)(void *))(f))(ctx)
#else
#include "rt_host.h"
#endif

#define ERSC_MGR       0x10924
#define PWR_LIST_VCOPY ((const void *)0xE0F2673C)
#define RT_RD_PORT     0x2E
#define RT_WR_PORT     0x0D

#define RT_PATH    0x133CC              /* Mem1Path struct; +0x50 = initialised (port 3 CBR registered) */
#define RT_BUF     0x28EEA940
#define RT_BUFLEN  0xFB9D90
#define RT_UNC     0x40000000

#define EDMAC_CBR_TABLE 0x73DE8         /* {cbr, ctx} per port (RegisterEDmacCompleteCBR 0xE0535A82) */
#define M1_PORT         3
#define M1_CBR_CANON    0xE0638681      /* Mem1Path's complete CBR: bx lr */

#define RT_MAXCH      32                /* v20: silent pictures take one-frame chunks (v3.13: + SRM slots); video stays at 10 */
#define RT_CHUNK_TGT  (16 * 1024 * 1024)
#define RT_SPLIT      0x7F000000u       /* new part file before ~2.1 GB */
#define RT_MAXFR      3000
#define RT_MAXFR_HFR  7200              /* v5.29: 60 s at 119.88 (57.6 KB, fio_malloc'd per HFR clip) */
static int rt_maxfr = RT_MAXFR, fl_fio;
#define RT_MAXW       1024
#define RT_MAXTL      480               /* 250 ms timeline samples */
#define RT_MAXIRQ     160               /* v5.29: was 96 (0.8 s of the survey at 119.88 fps); malloc'd once */
#define RT_NSMP       1000              /* survey: 1 ms samples */
#define RT_LOGLEN     0x10000
#define RT_TIMEOUT    500               /* ms per DMA wait */
#define RT_CAP_PRIO   0x12

/* per-frame flags in the .IDX */
#define F_DROP   1                      /* no free slot: not recorded */
#define F_LATE   2                      /* timer mode: frame already there on the first poll after the wake */
#define F_TEAR   4                      /* top crop row changed before the copy started */
#define F_TOPCHG 8                      /* top crop row changed during the copy (informational) */
#define F_BOTCHG 16                     /* bottom crop row changed before the copy ended: torn */
#define F_DUP    32                     /* same bottom row as the last saved frame: skipped */
#define F_MIDTEAR 64                    /* v20: a sampled row of the copy differs from the source at copy start */
#define F_TORN   (F_TEAR | F_BOTCHG | F_MIDTEAR)

enum { SYNC_AUTO = 0, SYNC_IRQ, SYNC_TIMER };
static CONFIG_INT("r.rawrec.crop", rt_crop_sel, 0);             /* index into rt_crop_wh; v16.6: 3 = full MEM1 frame */
static int rt_dur_sel = 1;              /* 10, 20, 40 s */
static int rt_sync_sel = SYNC_AUTO;
static CONFIG_INT("r.rawrec.fmt", rt_fmt_sel, 0);              /* v15: 0 = BIN 14-bit Canon order, 1 = MLV 14-bit, 2 = MLV 12-bit, v16.6: 3 = MLV 10-bit */
static const char *rt_fmt_name[] = { "BIN 14-bit", "MLV 14-bit", "MLV 12-bit", "MLV 10-bit" };
static const int rt_fmt_bpp[] = { 14, 14, 12, 10 };
/* v17: crops as width x height; 0 x 0 = the whole MEM1 frame (FHD movie 2304x1290, 4K movie 4256x2214).
 * The 2560 crops need Canon's 4K movie size (MEM1 4256 px wide, 1:1); in FHD they clamp to 2304. */
static const uint16_t rt_crop_wh[][2] = { { 1920, 1080 }, { 1920, 960 }, { 1920, 800 }, { 0, 0 }, { 2560, 1080 }, { 2560, 1440 },
                                          { 2880, 1216 },       /* v17.2: 2.37:1, 10-bit 23.98p needs 100.1 MiB/s */
                                          { 3840, 2160 } };     /* v4.25: UHD (4K movie mode), for lossless */
/* v4.25 lossless (Movie > RAW video > Compression): each captured frame is compressed by Canon's CRX encoder
 * (algsmgr type 0 = Canon's lossless CR3 profile, crxtest_r.c) into MLV VIDF blocks; a PC tool (crx2mlv.py)
 * turns the clip into a standard uncompressed MLV. No audio and no pre-record with it yet. */
static CONFIG_INT("r.rawrec.crx", rr_crx, 0);
static CONFIG_INT("r.rawrec.crxsrc", rr_crx_src, 1);   /* v5.60: default Direct (the recommended choice; the entry is under Advanced...) */
static CONFIG_INT("r.rawrec.xsplit", rr_xsplit, 1);   /* v4.32: Direct copy-out on HPCopy + EDMAC (v4.31) or HPCopy only; v4.48: 2 = pipelined */    /* v4.28: 0 copy, 1 direct, 2 direct + RAWV verify frames */
#define RT_CROP_FULL 3
static const int rt_dur_s[] = { 10, 20, 40 };
static const char *rt_sync_name[] = { "auto", "IRQ", "timer" };

static volatile int rt_busy = 0;
volatile int r_crx_busy;          /* v4.17: Debug > CRX encode test owns the raw tap (crxtest_r.c) */
int rawrec_running(void) { return rt_busy || r_crx_busy; }   /* zebra.c: no overlay LV copies while the recorder runs */

/* ---- v5.118 (riz): RAW video (R) offers only camera-tested combinations ----
 * Resolution, Compression and Bit depth list only what a clean clip (>= 99 % of frames kept) proved in Canon's current
 * movie size and frame rate, or what needs less than such a clip: same Canon size and compression, a crop no bigger,
 * no more bits, no higher frame rate. Source: every RECTEST.TXT clip log (403 runs, diag + Archive 1, 2026-12-18) and
 * docs/eos-r/raw-video.md "Camera-tested modes". The saved settings stay as picked: when Canon's mode changes under
 * them, menus and REC use the nearest tested setting (REC says so on screen) and the saved one comes back in a mode
 * where it was tested. 50/59.94p has no tested setting: nothing is filtered there, the RAW video line warns. */
enum { RR_F24, RR_F25, RR_F30, RR_F60 };                        /* fps class: 23.98/24.00, 25, 29.97, 50/59.94 */
enum { RR_RK800, RR_RK960, RR_RK1080, RR_RK3840, RR_RKFULL };   /* crop size rank (bigger crop = higher rank) */
/* menu Resolution order -> rt_crop_wh index (v5.69: no 2560/2880, they stay for the research LV record test) */
static const int8_t rr_res_list[] = { 0, 1, 2, RT_CROP_FULL, 7 };
static const int8_t rr_res_rank[] = { RR_RK1080, RR_RK960, RR_RK800, RR_RKFULL, RR_RK3840 };
static const char *rr_res_names[] = { "1920x1080", "1920x960", "1920x800", "Full frame", "3840x2160" };
static const uint8_t rr_tested[][5] = {  /* 4K, crop rank, lossless, bits, fps class */
    { 1, RR_RK3840, 1, 10, RR_F30 },    /* 3840x2160 lossless 10-bit 29.97p: 480/483 frames, 24 s clean */
    { 1, RR_RK3840, 1, 12, RR_F24 },    /* 12-bit 23.98p 373/374 (12-bit 29.97p drops 1 in 3) */
    { 1, RR_RKFULL, 1, 12, RR_F24 },    /* 4104x2168 lossless 12-bit 23.98p 99.1 % 22 s; 10-bit 244/245 */
    { 1, RR_RK1080, 0, 14, RR_F30 },    /* 1920x1080 uncompressed 14-bit 29.97p in 4K, 20 s */
    { 0, RR_RKFULL, 1, 14, RR_F30 },    /* FHD 2256x1268 lossless 14-bit 29.97p (12-bit too) */
    { 0, RR_RK1080, 0, 14, RR_F30 },    /* FHD 1920x1080 uncompressed 14-bit 29.97p, 3 min */
    { 0, RR_RKFULL, 0, 10, RR_F30 },    /* FHD 2256x1268 uncompressed 10-bit 29.97p, 40 s */
    { 0, RR_RKFULL, 0, 12, RR_F24 },    /* 12-bit 23.98p, 20 s */
};
static int rr_combo_ok(int k4, int fc, int rank, int ll, int bits)
{
    if (!k4 && rank == RR_RK3840) return 0;     /* FHD: 3840x2160 would record the 2256x1268 frame (= Full frame) */
    for (int i = 0; i < COUNT(rr_tested); i++)
        if (rr_tested[i][0] == k4 && rr_tested[i][2] == ll && rr_tested[i][1] >= rank && rr_tested[i][3] >= bits && rr_tested[i][4] >= fc)
            return 1;
    return 0;
}
/* rules apply: Canon's size and rate are known and at least one setting was tested there */
static int rr_rules_on(int k4, int fc)
{
    if (k4 < 0 || fc < 0) return 0;
    for (int i = 0; i < COUNT(rr_tested); i++) if (rr_tested[i][0] == k4 && rr_tested[i][4] >= fc) return 1;
    return 0;
}
static int rr_res_ok(int k4, int fc, int r)
{
    for (int ll = 0; ll < 2; ll++) for (int b = 10; b <= 14; b += 2) if (rr_combo_ok(k4, fc, rr_res_rank[r], ll, b)) return 1;
    return 0;
}
static int rr_crx_ok(int k4, int fc, int r, int ll)
{
    for (int b = 10; b <= 14; b += 2) if (rr_combo_ok(k4, fc, rr_res_rank[r], ll, b)) return 1;
    return 0;
}
static int rr_src_ok(int k4, int fc, int src) { return src != 0 || (k4 == 1 && fc == RR_F24); }   /* Copy: tested in 4K 23.98p only */
static int rr_hfr_fmt(void) { return rt_fmt_sel == 3 ? 3 : 2; }   /* HFR raw (R): 10 / 12-bit tested; 14-bit -> 12 */
/* rt_crop_sel -> menu Resolution index; a research 2560/2880 crop shows in Full frame's slot */
static int rr_res_index_of(int crop)
{
    for (int k = 0; k < COUNT(rr_res_list); k++) if (rr_res_list[k] == crop) return k;
    return COUNT(rr_res_list) - 2;
}
static int rr_res_index(void) { return rr_res_index_of(rt_crop_sel); }
/* Canon movie size + rate from m_SensorMode (7 FHD, 12 4K, 8 HFR standby / photo LV, 9 HFR REC, 13 magnify; notes
 * lv-survey.md) and the SensorDrive fps slot (4 23.98, 9 24.00, 3 25, 2 29.97, 1 50, 0 59.94): 1 4K, 0 FHD, -1 not
 * known. MEM1's size (Mem1Path +0x10/+0x14) is no use here: it is filled only once ML's raw tap runs. */
static int rr_cm_class(uint32_t smode, uint32_t slot, int *fc)
{
    *fc = slot == 4 || slot == 9 ? RR_F24 : slot == 3 ? RR_F25 : slot == 2 ? RR_F30 : slot <= 1 ? RR_F60 : -1;
    if (*fc < 0) return -1;
    if (smode == 12) return 1;
    if (smode == 7 || (smode == 8 && *fc == RR_F60)) return 0;   /* FHD; HFR standby (59.94 / 50) */
    return -1;
}
static const char *rr_cm_name(int k4, int fc)
{
    static const char *n[2][4] = { { "FHD 23.98p", "FHD 25p", "FHD 29.97p", "FHD 50/59.94p" }, { "4K 23.98p", "4K 25p", "4K 29.97p", "4K 50/59.94p" } };
    return k4 < 0 || fc < 0 ? "?" : n[k4 & 1][fc & 3];
}
/* the setting REC uses: saved res (rr_res_list index), compression, fmt (rt_fmt_sel 1..3 = 14/12/10-bit), source;
 * returns what changed: 1 resolution, 2 compression, 4 bit depth, 8 lossless source */
struct rr_set { int res, crx, fmt, src; };
static int rr_eff(int k4, int fc, struct rr_set *s)
{
    if (s->fmt < 1 || s->fmt > 3) s->fmt = 1;
    if (s->res < 0 || s->res >= COUNT(rr_res_list)) s->res = 3;
    if (!rr_rules_on(k4, fc)) return 0;
    int chg = 0;
    if (!rr_res_ok(k4, fc, s->res))
    {   /* nearest tested crop size, the bigger one on a tie */
        int rk = rr_res_rank[s->res], best = -1, bd = 99;
        for (int r = 0; r < COUNT(rr_res_list); r++)
        {
            if (!rr_res_ok(k4, fc, r)) continue;
            int dr = rr_res_rank[r] - rk, d = (dr < 0 ? -dr : dr) * 2 - (dr > 0);
            if (d < bd) { bd = d; best = r; }
        }
        if (best >= 0) { s->res = best; chg |= 1; }
    }
    if (!rr_crx_ok(k4, fc, s->res, s->crx ? 1 : 0)) { s->crx = !s->crx; chg |= 2; }
    int rk = rr_res_rank[s->res], ll = s->crx ? 1 : 0;
    if (!rr_combo_ok(k4, fc, rk, ll, rt_fmt_bpp[s->fmt]))
    {   /* fewer bits first (higher fmt index), else more */
        int f = 0;
        for (int i = s->fmt + 1; i <= 3 && !f; i++) if (rr_combo_ok(k4, fc, rk, ll, rt_fmt_bpp[i])) f = i;
        for (int i = s->fmt - 1; i >= 1 && !f; i--) if (rr_combo_ok(k4, fc, rk, ll, rt_fmt_bpp[i])) f = i;
        if (f) { s->fmt = f; chg |= 4; }
    }
    if (s->crx && !rr_src_ok(k4, fc, s->src)) { s->src = 1; chg |= 8; }
    return chg;
}
/* v16: REC-button raw recording. rr_on = menu switch; rr_active = the current run was started by REC
 * (no fixed duration; stops on the next REC press, rr_stop); rr_t0/rr_frames feed the on-screen status. */
static CONFIG_INT("r.rawrec.rec", rr_on, 0);
static volatile int rr_active, rr_stop;
/* v18: personal recorder front end (Movie > RAW video). REC-button clips are named like mlv_lite's
 * (M<day>-<hhmm>.MLV at the card root). Their test diagnostics (.IDX/.SYN, USB exports, key log, timeline
 * and write lists in the log) are written only with Debug > LV record test > REC diagnostics ON; timed test
 * runs (menu Start, auto-run plans) always write them. */
#ifdef R_TESTS
static CONFIG_INT("r.rawrec.diag", rr_diag, 0);
#else
static int rr_diag = 0;                 /* v5.18: REC diagnostics are R_TESTS-only; a saved ON from older builds is ignored */
#endif
static CONFIG_INT("r.rawrec.card10", rr_card10, 1060);       /* card write speed of the last clip, MiB/s x10 */
static char rr_base[16];                /* clip name without extension */
static volatile int rr_full;            /* last clip stopped because the card was nearly full */
/* v4.8 pre-record (Movie > RAW video > Pre-record): the 1st REC press arms the recorder (capture runs into a ring of
 * rr_pre_chunks chunks, the writer idles: status PRE-REC), the 2nd starts the clip with the frames still in the ring
 * (rr_pre_trig, handled in the capture task: rr_pre_go), the 3rd stops. Opening the ML menu while armed cancels (the
 * empty clip file is removed). The writer starts at the oldest kept chunk (w_wi0) and renumbers the kept frames'
 * VIDF frame numbers and timestamps from 0 (w_fn0, w_ts0), so the MLV looks like a normal clip. No audio: the audio
 * path starts with the first video frame (v19), which a pre-recorded clip doesn't have. */
static CONFIG_INT("r.rawrec.pre", rr_pre_sel, 0);
static const int rr_pre_ms[] = { 0, 500, 1000, 2000 };
static volatile int rr_pre, rr_pre_trig, rr_pre_cancel;
static int rr_pre_chunks, rr_pre_disc, rr_pre_kept, rr_pre_kept_ms;
static volatile int w_wi0, w_renum;
static uint32_t w_fn0;
static uint64_t w_ts0;
/* v20: LV silent pictures (Shoot > LV silent pictures). A session is one rt_task run with sp_active set: it arms the
 * engine (MEM1 tap, pack unit in ML order, IRQ hook, chunks), copies whole MEM1 frames (4K movie LV: 4256x2214 1:1)
 * while the trigger is held (Burst) or all the time into a short ring (Pre-capture), and sp_writer turns each kept
 * frame into a DNG (4096-byte header in the slot, pixels byte-swapped to DNG's MSB-first order). Keys: see sp_keys. */
static CONFIG_INT("r.silent.lv", sp_mode, 0);            /* 0 OFF, 1 Burst, 2 Pre-capture */
static CONFIG_INT("r.silent.lv.bpp", sp_bits, 0);        /* v3.8: 0 = 10-bit, 1 = 12-bit (12-bit 4K copy ~30 ms: tears) */
static CONFIG_INT("r.silent.lv.pre", sp_pre_sel, 1);     /* frames kept before the press: sp_pre_n[] */
static CONFIG_INT("r.silent.lv.arm", sp_arm_sel, 0);     /* 0 half-press, 1 always (movie LV, ML menu closed) */
static const int sp_pre_n[] = { 3, 5, 7, 9 };
static volatile int sp_active;          /* the current rt_task run is a silent-picture session */
static volatile int sp_ready;           /* armed: capture loop running */
static volatile int sp_trig;            /* trigger held (may come while arming: saving starts once armed) */
static volatile int sp_end;             /* end the session (released, cancelled, LV gone) */
static volatile int sp_rel;             /* trigger released: end once at least one frame is kept (quick taps)  */
static volatile int sp_sim;             /* Debug timed test running */
static volatile int sp_kept, sp_saved, sp_pre_kept;   /* frames kept for DNG, DNGs written, of them before the press */
static volatile int sp_half;            /* v3.8: half-press held (0x7D seen, 0x7E not yet) */
static volatile int sp_n85;             /* lone 0x85 events in a row (full press held: see sp_keys) */
static volatile uint32_t sp_t85;        /* ms of the last 0x85 */
static volatile int sp_wait_rel;
/* v3.9: bmp.c skips ML display refreshes while this is set (from the press to the end of capture). It did NOT fix the
 * mid-burst slowdown (v3.9 camera: 0 refreshes, same 31-37 ms copies): that followed the chunk (v3.10 survey). Kept:
 * cheap, and the screen doesn't need updating during a ~0.4 s burst. */
volatile int r_refresh_hold;
static uint32_t sp_ref0, sp_ref_cap;   /* refreshes since the press / during capture */        /* a session ended with the full press still held: no new one until it's let go */
#define SP_TICK_GAP_MS  250
/* full press let go but the half-press still held: the 0x85 stream stops */
static inline void sp_check_tick_end(void)
{
    if (sp_trig && !sp_sim && !sp_rel && get_ms_clock() - sp_t85 > SP_TICK_GAP_MS) sp_rel = 1;
}
static inline int rt_diag(void) { return !(rr_active || sp_active) || rr_diag; }
static volatile int rt_osd_run;         /* auto-run "osd": show the REC status during a timed run (A/B cost test) */
static volatile uint32_t rr_t0_ms;
static int rt_runs = 0;
static int rt_run_id;
static char rt_last[80] = "";
#if defined(R_TESTS) || defined(RT_HOST)
#define RT_HFR_DIAG 1                   /* v5.34: HFR copy-out diagnostics (HFRCP.TSV, copy baseline) only in research / host builds */
#else
#define RT_HFR_DIAG 0
#endif
#define RT_VER "v5.150"                  /* build of the recorder, printed in the run / clip lines (v5.45: taller HFR, sensor VD words) */

/* ---- v5.29 HFR: raw recording alongside Canon's High Frame Rate movie (119.88 / 100 fps) ----
 * Camera facts (v5.27/v5.28, notes lv-survey.md): HFR standby = m_SensorMode 8, SensorDrive slot 0 (NTSC) / 1 (PAL),
 * Mem1Path +0x1c 922 rows with alt size +0x20/+0x24 = 2304x786 and +0x28 = 1, 59.94 / 50 fps. Only while Canon itself
 * records: m_SensorMode 9, slot 10 (119.88) / 11 (100), +0x1c 786, alt fields 0, MEM1 2304x786 at the usual buffer.
 * ML's RECORDING reads 0 there, so Canon's REC is detected from mode + slot. With Movie > HFR raw (R) ON (v5.67; was RAW video (R) >
 * HFR with Canon REC), a REC press in HFR standby goes through to Canon and arms the recorder; it starts once mode 9 + slot 10/11 +
 * 786 rows have been stable for RR_HFR_SETTLE_MS (pack unit set only then: Canon's 8->9 rebuild rewrites +0x18), and
 * stops when Canon leaves mode 9 (REC stopped, card full, 7:29 limit). Canon re-registers the port-3 CBR at each switch:
 * the hook is re-installed over Canon's own CBR (hfrprobe_r.c). Lossless 10-bit, Direct source only (data rate). */
#ifndef RT_HOST
#define RR_SMODE() MEM(0xef24 + 0xc)    /* m_SensorMode */
#define RR_SLOT()  MEM(0xcfd4 + 0x70)   /* SensorDrive fps slot */
#define RR_HD()    MEM(0xcfd4 + 0x78)   /* SensorDrive HD (line time) */
#endif
#define RR_HFR_W         2304
#define RR_HFR_H         786
#define RR_HFR_HMAX      3826           /* v5.132: 1:1 rows sets */
#define RR_HFR_HSTBY     922            /* standby (59.94 / 50) rows */
#define RR_HFR_SETTLE_MS 250
#define RR_HFR_WAIT_MS   6000           /* REC press -> Canon in mode 9 */
#define RR_OB_TOP_HFR    24             /* HFR 2304x786 top OB rows: ROM readout record 0xE1C759EC says 24 (FHD's said 24,
                                         * 22 measured): check on the first clip (the MLV keeps rows 0..785) */
#define RR_HFR_PADR      16             /* right-edge columns that read ~2060 sd 6-10 in HFR (pad/dark?): outside the active area */
static CONFIG_INT("r.rawrec.hfrraw", rr_hfr_on, 0);   /* v5.67: Movie > HFR raw (R), its own top-level entry; never ON
                                                         * together with RAW video (R) (new key: the old r.rawrec.hfr
                                                         * defaulted ON, which would have been ON beside RAW video) */
/* HFR copy-out settings (v5.31-v5.33 research, camera 2026-11-29 at 119.88: Off 30% of frames kept, task priority only ~49%,
 * priority 0x14 + pipelined copy-out 75-96% in plain scenes). v5.34 fixes the best setting for every HFR clip: compressor
 * task at 0x14 (just below algsmgr's 0x13) and the v4.48 pipelined copy-out. The menu entry is gone and the saved key
 * r.rawrec.hfrtune is ignored (a plain variable: a value saved by a test build must not act with no menu line to show it).
 * 0 = v5.29 behaviour, 1 = 0x16, 2 = 0x14, 3 = 0x14 + pipelined (host harness: RR_HFR_TUNE=n). */
static int rr_hfr_tune = 3;
static volatile int rr_hfr_req;         /* the REC press that started rr_task came in HFR standby */
static volatile int rr_hfr_wait;        /* armed, waiting for Canon's REC (status line) */
/* v5.103 (riz): Movie > HFR raw (R) > Canon recording: 0 = Canon 720p MP4 + raw (REC goes to Canon, as since v5.29),
 * 1 = Raw only: the REC press is ML's; ML switches LiveView to Canon's HFR readout itself (hfrsolo_r.c, camera-proven
 * by the C1 tool v5.102), records, and switches back. No Canon MP4, no Canon 7:29 limit, ~19 MiB/s more card for raw. */
static CONFIG_INT("r.rawrec.hfrsolo", rr_hfr_solo, 0);
static int rr_tall_miss;                /* v5.106: this HFR clip asked for 1080p / full, but the taller set was not applied */
static const char *rr_tall_note(void)
{
    return rr_tall_miss ? "\nHFR rows 1080p/full NOT applied: 786 rows.\nPower off/on, pick it before the first HFR REC." : "";
}
static volatile int rr_solo_clip;       /* this clip was started Raw only (from the press until rr_task ends) */
static int rr_solo_notback;             /* v5.104: the last Raw-only way back failed (box line; reset per run) */
static int c_hfr, c_hfr_slot;           /* this clip is an HFR clip; its slot (10/11) */
static volatile int rr_hfr_exit;        /* why the HFR capture stopped (rr_hfr_tick) */
static volatile uint32_t rr_hfr_rehooks, rr_hfr_reflex, rr_hfr_exit_t, rr_hfr_exit_w18, rr_hfr_exit_f2, rr_hfr_exit_m;
static int rr_hfr_slot_ok(uint32_t s) { return s == 10 || s == 11; }
#define RR_HFR_ROWS() ((uint32_t)hfrtall_rows())   /* v5.43: 786, or the taller set applied in standby (1106 / 1290) */
static int rr_hfr_rec_now(void) { return RR_SMODE() == 9 && rr_hfr_slot_ok(RR_SLOT()) && MEM(0x133CC + 0x1c) == RR_HFR_ROWS(); }
/* HFR standby (Canon's HFR movie mode on, not recording): mode 8, slot 0/1, alt size 2304x786 selected */
static int rr_hfr_standby_now(void)
{
    return RR_SMODE() == 8 && RR_SLOT() <= 1 && MEM(0x133CC + 0x28) == 1 && MEM(0x133CC + 0x20) == RR_HFR_W &&
           MEM(0x133CC + 0x24) >= RR_HFR_H && MEM(0x133CC + 0x24) <= RR_HFR_HMAX;   /* v5.43/44: alt rows follow record 7 (786 .. 1290) */
}
/* card breadcrumbs for the HFR steps (file closed per line: survives a battery pull) */
static void rr_hfr_bc(const char *fmt, ...)
{
    if (ml_shutdown_requested) return;  /* v5.139 */
    char b[200];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/HFRREC.TXT");
    if (f) { FIO_WriteFile(f, b, MIN(n, (int)sizeof(b) - 1)); FIO_CloseFile(f); }
}

/* ---- v5.42 HFR rows: Canon's 3-of-5 or FHD's 3x3 row pattern in Canon's HFR readout ----
 * Desk H1c + camera v5.41 (~/ml/ghidra/notes/hfr-desk.md 6d/6e): sensor regs 0x64/0x65 of the HFR full list k2 are the
 * vertical row pattern. Canon sends k2 from this RAM copy at the 8 -> 9 switch (LV_MdChg2A, sensor stopped); with FHD's
 * values (3x3) the HFR readout bins every 3 rows like FHD and the 2304x786 frame has square pixels (3x3 both ways),
 * covering ~6912 x 2358 sensor px = ~2.9:1 instead of Canon's 16:9 3x5 (camera 2026-12-01: P1 / P1b stretched picture).
 * Top: window start unchanged (camera-proven state, upper ~62% of the HFR view). Centred: window start reg 0x68 moved
 * 0xd1 -> 0x206 (v5.42 had the calculated 0x248 [(1910 - 786 x 1.474) / 2 units]; camera: band ~3% below centre) in k2 AND in the nine per-gain lists Canon DMAs every HFR frame
 * (else the next frame puts 0xd1 back); not camera-run yet. Words go in at the REC press in HFR standby (k2 and the
 * per-gain lists are only used in mode 9), are checked against Canon's values first (refused on any mismatch) and are
 * restored once Canon has left mode 9 (never during Canon's REC: the per-gain lists are sent every frame). RAM only;
 * a power cycle restores them too. Canon's own HFR clip and screen look vertically squeezed-up (stretched) meanwhile. */
static CONFIG_INT("r.rawrec.hfr33", rr_hfr33, 0);   /* Movie > RAW video (R) > HFR rows: 0 Canon 3 of 5, 1 3x3 top, 2 3x3 centred */
#ifdef RT_RESEARCH
/* v5.141: where an HFR clip starts in the MEM1 line: 0 = whole frame (OB border recorded), 1 = column 48, the picture's
 * first (60 B into the line at 10-bit: not a 16-byte address, camera-unproven), 2 = column 64 (16-byte address like the
 * proven 4K crops). Top: the first picture row. */
static CONFIG_INT("r.rawrec.hfrcut", rr_hfr_cut, 0);
#else
#define rr_hfr_cut 0
#endif
#define RR_H33_MAX 16                   /* 0..4 menu, 5..15 research tests, 16 4K raw uncropped */
/* v5.142 (riz): Movie menu = 1080p raw / 4K raw cropped / 4K raw uncropped / HFR, one saved mode. It drives the switches the
 * recorder and tall4k_r.c read (rr_on, t4_pmode, rr_hfr_on, rt_crop_sel); turning one on turns the others off.
 * Uncropped = the 1:1 3826-row HFR set, border cut at 48, Raw only (camera-proven v5.141); HFR keeps its own settings. */
enum { RR_M_OFF, RR_M_1080, RR_M_4K, RR_M_UNCROP, RR_M_HFR };
static CONFIG_INT("r.rawrec.mode", rr_mode, -1);         /* -1: not set yet, taken from the older switches at init */
static CONFIG_INT("r.rawrec.res1080", rr_res1080, 3);    /* rt_crop_wh index 0..3 */
static CONFIG_INT("r.rawrec.res4k", rr_res4k, 0);        /* 0 3840x2160, 1 full frame, 2..6 = t4_pmode 1..5, 7 1920x1080 */
static int rr_h33_test;                                  /* research: 0 OFF, else HFR rows set 4 + n; OFF at every power-on */
static CONFIG_INT("r.rawrec.uncrate", rr_unc_rate, 0);   /* v5.150 4K raw uncropped: 0 = 23.976p (set 18), 1 = 25p (set 17) */
static int rr_rows_sel(void)
{
    if (rr_mode == RR_M_UNCROP) return rr_unc_rate == 1 ? 17 : 18;
    return rr_h33_test ? 4 + rr_h33_test : rr_hfr33 >= 5 ? 14 + rr_hfr33 : rr_hfr33;   /* v5.150: rows 5 / 6 = 3:2 at 50 / 59.93 fps (sets 19 / 20) */
}
static int rr_cut_sel(void)  { return rr_mode == RR_M_UNCROP ? 1 : rr_rows_sel() >= 13 && rr_rows_sel() <= 18 ? rr_hfr_cut : 0; }   /* else: 1:1 rows sets only */
static int rr_solo_sel(void) { return rr_mode == RR_M_UNCROP || rr_rows_sel() >= 19 ? 1 : rr_hfr_solo; }   /* v5.149: 3:2 sets: Raw only */
extern int t4_pmode;
static const int8_t rr_res4k_crop[] = { 7, RT_CROP_FULL, RT_CROP_FULL, RT_CROP_FULL, RT_CROP_FULL, RT_CROP_FULL, RT_CROP_FULL, 0 };
static int rr_m_on[5];                                   /* menu ON / OFF per mode */
static int rr_t4_of(void) { return rr_res4k >= 2 && rr_res4k <= 6 ? rr_res4k - 1 : 0; }   /* t4_pmode of the 4K size picked */
static void rr_mode_sync(void)                           /* saved mode -> the switches */
{
    if (rr_mode < 0) return;
    rr_hfr_on = rr_mode == RR_M_UNCROP || rr_mode == RR_M_HFR;
    t4_pmode = rr_mode == RR_M_4K ? rr_t4_of() : 0;
    rr_on = rr_mode == RR_M_1080 || (rr_mode == RR_M_4K && !t4_pmode);
    if (rr_mode == RR_M_1080) rt_crop_sel = rr_res1080;
    if (rr_mode == RR_M_4K) rt_crop_sel = rr_res4k_crop[rr_res4k];
    for (int m = 1; m < COUNT(rr_m_on); m++) rr_m_on[m] = rr_mode == m;
}
static void rr_mode_init(void)
{
    if (rr_mode < 0 || rr_mode > RR_M_HFR)
    {   /* first start of v5.142: take over the older switches */
        if (rt_crop_sel >= 0 && rt_crop_sel <= 3) rr_res1080 = rt_crop_sel;
        if (t4_pmode >= 1 && t4_pmode <= 5) rr_res4k = t4_pmode + 1;
        rr_mode = rr_on ? (rt_crop_sel == 7 ? RR_M_4K : RR_M_1080) : t4_pmode ? RR_M_4K :
                  rr_hfr_on ? (rr_hfr33 >= 13 ? RR_M_UNCROP : RR_M_HFR) : RR_M_OFF;
        if (rr_on && rt_crop_sel == 7) rr_res4k = 0;
    }
    if (rr_unc_rate < 0 || rr_unc_rate > 1) rr_unc_rate = 0;
    if (rr_hfr33 < 0 || rr_hfr33 > 6) rr_hfr33 = 0;      /* test sets are no longer saved */
    if (rr_res1080 < 0 || rr_res1080 > 3) rr_res1080 = 3;
    if (rr_res4k < 0 || rr_res4k >= COUNT(rr_res4k_crop)) rr_res4k = 0;
    rr_mode_sync();
}
static int rr_canon_hfr_want(void)                       /* hfrtall_canon_want: 1 on, 0 off, -1 leave it */
{
    int s = rr_rows_sel();
    if (rr_mode <= 0 || rr_mode == RR_M_UNCROP || !hfrtall_auto) return -1;
    if (rr_mode != RR_M_HFR) return 0;
    return s < 3 || (s >= 10 && s <= 12) ? 1 : -1;       /* taller sets: ht_auto_step */
}
static int rr_size_pick;                                 /* v5.144: counts mode picks: ML sets Canon's Movie rec. size once per pick */
static int rr_canon_size_want(void)
{
    return rr_mode == RR_M_4K ? CSZ_4K24 : rr_mode == RR_M_1080 ? CSZ_FHD_RAW : rr_mode == RR_M_UNCROP || rr_mode == RR_M_HFR ? CSZ_FHD : CSZ_NONE;
}
/* what Canon has to be set to for the mode, 0 = fine. k4 / fc: rr_cm_class, hfr: Canon is in HFR standby */
static const char *rr_canon_need(int m, int k4, int fc, int hfr)
{
    if (m == RR_M_1080 || m == RR_M_4K)
    {
        if (hfr) return "Set Canon's High Frame Rate: Disable";
        if (m == RR_M_1080) return k4 == 1 ? "Set Canon's movie size to Full HD" :
                                   k4 == 0 && fc == RR_F60 ? "Set Canon to 23.98p, 25p or 29.97p" : 0;
        return k4 == 0 ? "Set Canon's movie size to 4K" : k4 == 1 && rr_t4_of() && fc != RR_F24 ? "This size needs Canon 4K 23.98p" : 0;
    }
    if (m == RR_M_UNCROP || m == RR_M_HFR)
        return k4 == 1 ? "Set Canon's movie size to Full HD" : k4 == 0 && !hfr ? "Canon HFR is off: wait 5 s or Enable it" : 0;
    return 0;
}
static const char *rr_mode_name(int m)
{
    static const char *n[] = { "RAW", "1080p raw", "4K raw cropped", "4K raw uncropped", "HFR" };
    return n[m > 0 && m <= RR_M_HFR ? m : 0];
}
struct rr_h33w { uint32_t ram, old, top, ctr; };
static const struct rr_h33w rr_h33w[] = {
    { 0x415012F4, 0x19201244, 0x19201242, 0x19201242 },   /* k2 w21 reg 0x64 row pattern (ROM 0xE1C61AF4) */
    { 0x415012F8, 0x19503500, 0x19502301, 0x19502301 },   /* k2 w22 reg 0x65 row pattern */
#ifdef RT_RESEARCH
    { 0x415012FC, 0x19C1CD24, 0x19C1CD24, 0x19C1CD24 },   /* k2 w23 reg 0x67 (v5.131: 1:1 rows test B only; must stay entry 2) */
#endif
    { 0x41501300, 0x1A0000D1, 0x1A0000D1, 0x1A000206 },   /* k2 w24 reg 0x68 window start (v5.43: 0x248 -> 0x206, camera v5.42 sat ~3% low) */
    { 0x41502308, 0x00D11A00, 0x00D11A00, 0x02061A00 },   /* per-gain list 0..8 w30 reg 0x68, halfword-swapped (DMA form) */
    { 0x415023B4, 0x00D11A00, 0x00D11A00, 0x02061A00 },
    { 0x41502460, 0x00D11A00, 0x00D11A00, 0x02061A00 },
    { 0x4150250C, 0x00D11A00, 0x00D11A00, 0x02061A00 },
    { 0x415025B8, 0x00D11A00, 0x00D11A00, 0x02061A00 },
    { 0x41502664, 0x00D11A00, 0x00D11A00, 0x02061A00 },
    { 0x41502710, 0x00D11A00, 0x00D11A00, 0x02061A00 },
    { 0x415027BC, 0x00D11A00, 0x00D11A00, 0x02061A00 },
    { 0x41502868, 0x00D11A00, 0x00D11A00, 0x02061A00 },
};
static volatile int rr_h33_on;          /* words currently patched: 1 top, 2 centred */
static volatile int rr_h33_res;         /* result of the last apply (words written, -1 refused) */
static int c_h33;                       /* this clip's rows setting (0 Canon 3x5, 1/2 3x3, 10..12 1:1 rows tests) */
#ifndef RT_HOST
static uint32_t rr_h33_rd(int i) { return MEM(rr_h33w[i].ram); }
static void rr_h33_wr(int i, uint32_t v)
{
    uint32_t *c = (uint32_t *)(rr_h33w[i].ram & ~0x40000000u);   /* cached alias, then clean: cached and uncached readers agree */
    *c = v;
    romremap_flush(c, 4);
    if (MEM(rr_h33w[i].ram) != v) MEM(rr_h33w[i].ram) = v;
}
#else
static uint32_t rr_h33_fake[COUNT(rr_h33w)];
static int rr_h33_fake_init;
static uint32_t rr_h33_rd(int i)
{
    if (!rr_h33_fake_init) { for (int k = 0; k < COUNT(rr_h33w); k++) rr_h33_fake[k] = rr_h33w[k].old; rr_h33_fake_init = 1; }
    return rr_h33_fake[i];
}
static void rr_h33_wr(int i, uint32_t v) { rr_h33_rd(i); rr_h33_fake[i] = v; }
#endif
/* v5.131 research, HFR rows 10..12: Canon's 1:1 (4K / magnify) row pattern in the HFR readout, which bins 3 columns: does the
 * sensor bin columns without binning rows? Same 786 rows, window start, clock and sizes as "3x3 top", so a 1:1 result shows
 * the scene 3x taller than 3x3 top. A = 4K's 0x64/0x65; B = A + 4K's 0x67; C = 4K's row half of 0x64 with the
 * binned modes' upper byte 0x20 (not a value Canon ships). Not camera-run. */
#define RR_H33_11(sel) ((sel) >= 10 && (sel) <= 12)
#define RR_H33_WORDS(sel) ((sel) == 1 || (sel) == 2 || RR_H33_11(sel))   /* sets written at the REC press (3..9: hfrtall_r.c) */
#ifdef RT_RESEARCH
static const uint32_t rr_h11w[3][3] = {
    { 0x19320921, 0x19401101, 0x19C1CD24 },
    { 0x19320921, 0x19401101, 0x19C1CD25 },
    { 0x19200921, 0x19401101, 0x19C1CD24 },
};
#endif
static uint32_t rr_h33_new(int i, int sel)
{
#ifdef RT_RESEARCH
    if (RR_H33_11(sel)) return i < 3 ? rr_h11w[sel - 10][i] : rr_h33w[i].old;
#endif
    return sel == 2 ? rr_h33w[i].ctr : sel == 1 ? rr_h33w[i].top : rr_h33w[i].old;
}
/* key handler, HFR standby (mode 8): returns words written, or -1 (Canon's values not as expected: nothing written) */
static int rr_h33_apply(int sel)
{
    if (!RR_H33_WORDS(sel) || sel > RR_H33_MAX || rr_h33_on || RR_SMODE() == 9) return 0;
    for (int i = 0; i < COUNT(rr_h33w); i++)
        if (rr_h33_rd(i) != rr_h33w[i].old) return -1;
    int n = 0;
    for (int i = 0; i < COUNT(rr_h33w); i++)
        if (rr_h33_new(i, sel) != rr_h33w[i].old) { rr_h33_wr(i, rr_h33_new(i, sel)); n++; }
    for (int i = 0; i < COUNT(rr_h33w); i++)
        if (rr_h33_rd(i) != rr_h33_new(i, sel))
        {
            for (int k = 0; k < COUNT(rr_h33w); k++) rr_h33_wr(k, rr_h33w[k].old);
            return -1;
        }
    rr_h33_on = sel;
    return n;
}
/* Canon's values back; only outside mode 9 (the per-gain lists are sent every HFR frame) */
static int rr_h33_restore(void)
{
    if (!rr_h33_on || RR_SMODE() == 9) return 0;
    for (int i = 0; i < COUNT(rr_h33w); i++) rr_h33_wr(i, rr_h33w[i].old);
    rr_h33_on = 0;
    return 1;
}

/* ---- log ---- */
static char *rt_logbuf;
static int rt_loglen;

static void rt_printf_(const char *fmt, ...)
{
    if (!rt_logbuf || rt_loglen > RT_LOGLEN - 200) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(rt_logbuf + rt_loglen, RT_LOGLEN - rt_loglen, lt_get(fmt), ap);
    va_end(ap);
    if (n > 0) rt_loglen += MIN(n, RT_LOGLEN - rt_loglen - 1);
}
#define rt_printf(fmt, ...) rt_printf_(LT(fmt), ##__VA_ARGS__)   /* text in ML/data/logtext.bin */

static void rt_flush(void)
{
    if (!rt_logbuf || !rt_loglen) return;
    FILE *f = FIO_CreateFileOrAppend("ML/RECTEST.TXT");
    if (f)
    {
        FIO_WriteFile(f, rt_logbuf, rt_loglen);
        FIO_CloseFile(f);
    }
    rt_loglen = 0;
}

static inline uint32_t rt_us(void) { return (uint32_t)get_us_clock(); }
static inline uint32_t d20(uint32_t a, uint32_t b) { return (a - b) & 0xFFFFF; }   /* DIGIC timer difference */

static void sort_u32(uint32_t *v, int n)
{
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) { uint32_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
}

static uint32_t median_u32(uint32_t *v, int n)
{
    if (n <= 0) return 0;
    sort_u32(v, n);
    return n & 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

/* ---- EDMAC m2m (sequence as Canon's EFsCropVcopy; verified on camera in v11/v12) ---- */
static uint32_t rt_res_ids[2] = { 0x000100AD, 0x000100BB };
static void *rt_entry;
static int rt_locked, rt_begun;
static struct semaphore *rt_dsem;
static volatile uint32_t rt_cbr_t, rt_cbr_n;
struct rt_info { uint32_t w[15]; };     /* off1s off1a off1b off2s off2a off2b off3 xs xa xb ys ya yb xn yn */
static struct rt_info rt_ri, rt_wi;

static void rt_cbr(void *ctx)
{
    rt_cbr_t = RT_DMA_TIMER();
    rt_cbr_n++;
    give_semaphore(rt_dsem);
}

static int rt_lock(void)
{
    rt_entry = ErscCreateLockEntry(rt_res_ids, 2);
    if (!rt_entry) return -1;
    void *rl = (void *)MEM(ERSC_MGR + 0x0C);
    AcquireRecursiveLock(rl, 0);
    int st = ErscCheck(rt_entry);
    ReleaseRecursiveLock(rl);
    if (st) return st;
    st = ErscLock(rt_entry);
    rt_locked = !st;
    return st;
}

static void rt_unlock(void)
{
    if (rt_locked) { ErscUnlock(rt_entry); rt_locked = 0; }
    if (rt_entry) { ErscDelete(rt_entry); rt_entry = 0; }
}

static void rt_begin(void)
{
    PwrSubChipOn(PWR_LIST_VCOPY);
    uint32_t ports[2] = { RT_RD_PORT, RT_WR_PORT };
    M2mSetup(ports);
    M2mSetCbr(rt_cbr, 0);
    rt_begun = 1;
}

static void rt_end(void)
{
    if (!rt_begun) return;
    M2mResetCbr();
    EdmacUnregCbr(RT_RD_PORT);
    EdmacUnregCbr(RT_WR_PORT);
    EdmacBoomerOff(RT_WR_PORT);
    PwrSubChipOff(PWR_LIST_VCOPY);
    rt_begun = 0;
}

static void rt_fail(void)
{
    EdmacReset(RT_RD_PORT);
    EdmacReset(RT_WR_PORT);
    rt_end();
}

static int rt_copy(uint32_t src, uint32_t src_pitch, uint32_t dst, uint32_t row_bytes, uint32_t rows, uint32_t *dma_us)
{
    memset(&rt_ri, 0, sizeof(rt_ri));
    memset(&rt_wi, 0, sizeof(rt_wi));
    rt_ri.w[2] = src_pitch - row_bytes; rt_ri.w[9] = row_bytes; rt_ri.w[12] = rows - 1;
    rt_wi.w[9] = row_bytes; rt_wi.w[12] = rows - 1;
    uint32_t a[2] = { src, dst };
    uint32_t p[3] = { (uint32_t)&rt_ri, (uint32_t)&rt_wi, 0 };
    M2mSetAddr(a);
    M2mSetInfo(p);
    uint32_t n0 = rt_cbr_n;
    uint32_t t0 = RT_DMA_TIMER();
    M2mStart();
    int r = take_semaphore(rt_dsem, RT_TIMEOUT);
    if (r || rt_cbr_n == n0) { *dma_us = 0; return r ? r : -1; }
    *dma_us = d20(rt_cbr_t, t0);
    return 0;
}

/* v4.24: the m2m EDMAC copy for crxtest_r.c (lossless step 3b), same lock / setup / cleanup as the recorder.
 * Only while the recorder is idle: crxtest sets r_crx_busy, and rt_busy gates the recorder's own use. */
int r_m2m_open(void)
{
    if (rt_busy || rt_begun) return -2;
    if (!rt_dsem) rt_dsem = create_named_semaphore("rt_dma", SEM_CREATE_LOCKED);
    int st = rt_lock();
    if (st) { rt_unlock(); return st; }
    rt_begin();
    return 0;
}
int r_m2m_copy(uint32_t src, uint32_t src_pitch, uint32_t dst, uint32_t row_bytes, uint32_t rows, uint32_t *dma_us)
{
    if (!rt_begun) return -3;
    int r = rt_copy(src, src_pitch, dst, row_bytes, rows, dma_us);
    if (r) rt_fail();                   /* resets the ports and ends the session: open again before reuse */
    return r;
}
void r_m2m_close(void)
{
    rt_end();
    rt_unlock();
}

/* ---- buffers: contiguous shoot_malloc chunks ---- */
struct rt_chunk { struct memSuite *suite; uint32_t base; volatile int state; volatile int n;
                  uint32_t seq, t_us; int fl; uint32_t cp_us; };   /* v20 silent pictures (1 frame per chunk): frame event no., time, flags; v3.10 survey copy time */
enum { CH_FREE = 0, CH_FILL, CH_FULL, CH_RING, CH_SKIP };   /* v20: CH_RING = pre-capture frame, not (yet) to be written; v3.10: CH_SKIP = too slow to copy into */
#define RT_MAXCH_VIDEO 10                   /* raw video: as before v20 */
static struct rt_chunk ch[RT_MAXCH];
static int nch, kslots;
static uint32_t slot_bytes, frame_bytes;

static void rt_free_chunks(void)
{
    for (int i = 0; i < nch; i++) if (ch[i].suite) shoot_free_suite(ch[i].suite);
    memset(ch, 0, sizeof(ch));
    nch = 0;
}

/* ---- v3.13: Canon's still-capture (SRM "1st job") buffers as extra silent-picture memory (Shoot > LV silent
 * pictures > Extra memory). Addresses from static RE (lv-survey.md "SRM 1st job buffers on the R"). Each buffer is
 * carved into one-frame slots appended to ch[] (suite 0: not shoot memory). Freed in allocation order after the
 * writer is done. Canon can't take a photo while they're held (Err 70 on other bodies); movie mode doesn't. */
#ifndef RT_HOST
static void (*const SRM_Alloc1st)(void (*cbr)(void *, void *, uint32_t), void *ctx) = (void *)0xE04E41BF;
static void (*const SRM_Free1st)(void *buf, void *cbr, void *ctx)                    = (void *)0xE04E7591;
#endif
static CONFIG_INT("r.silent.lv.srm", sp_srm_sel, 0);    /* 0 OFF, 1 one buffer, 2 up to 4 */
#define SP_SRM_MAX 4
static void *volatile sp_srm_buf[SP_SRM_MAX + 1];
static volatile uint32_t sp_srm_sz[SP_SRM_MAX + 1];
static int sp_srm_n;
static struct semaphore *sp_srm_sem;
static void sp_srm_cbr(void *ctx, void *buf, uint32_t size)
{
    int i = (int)ctx;
    if (i >= 0 && i <= SP_SRM_MAX) { sp_srm_buf[i] = buf; sp_srm_sz[i] = size; }
    give_semaphore(sp_srm_sem);
}
static void sp_srm_alloc(int want)
{
    if (!sp_srm_sem) sp_srm_sem = create_named_semaphore("sp_srm", SEM_CREATE_LOCKED);
    for (int i = 0; i <= SP_SRM_MAX; i++) { sp_srm_buf[i] = 0; sp_srm_sz[i] = 0; }
    sp_srm_n = 0;
    for (int i = 0; i < MIN(want, SP_SRM_MAX); i++)
    {
        SRM_Alloc1st(sp_srm_cbr, (void *)i);
        if (take_semaphore(sp_srm_sem, 1000)) { rt_printf("SRM: request %d got no buffer within 1 s\n", i); break; }
        rt_printf("SRM: buffer %d at %08x, %d KB\n", i, (uint32_t)sp_srm_buf[i], sp_srm_sz[i] / 1024);
        sp_srm_n++;
    }
}
static void sp_srm_free(void)
{
    for (int i = 0; i < sp_srm_n; i++) { SRM_Free1st(sp_srm_buf[i], 0, 0); msleep(20); }
    if (sp_srm_n < SP_SRM_MAX && sp_srm_buf[sp_srm_n])        /* a request served after its timeout */
    { rt_printf("SRM: late buffer %08x freed\n", (uint32_t)sp_srm_buf[sp_srm_n]); SRM_Free1st(sp_srm_buf[sp_srm_n], 0, 0); sp_srm_buf[sp_srm_n] = 0; }
    if (sp_srm_n) rt_printf("SRM: %d buffers freed\n", sp_srm_n);
    sp_srm_n = 0;
}
/* append each SRM buffer's whole slots to ch[] */
static void sp_srm_carve(void)
{
    for (int b = 0; b < sp_srm_n; b++)
    {
        uint32_t a = (uint32_t)sp_srm_buf[b], base = ((uint32_t)UNCACHEABLE(a) + 4095) & ~4095;
        uint32_t end = (uint32_t)UNCACHEABLE(a) + sp_srm_sz[b];
        int k = 0;
        for (uint32_t p = base; p + slot_bytes <= end && nch < RT_MAXCH; p += slot_bytes, k++)
        {
            memset(&ch[nch], 0, sizeof(ch[nch]));
            ch[nch].base = p; ch[nch].state = CH_FREE;
            nch++;
        }
        rt_printf("SRM buffer %d: %d frame slots\n", b, k);
    }
}

static void rt_alloc_chunks(int maxch)
{
    uint32_t want = kslots * slot_bytes + 4096;
    for (int i = 0; i < MIN(maxch, RT_MAXCH); i++)
    {
        struct memSuite *s = shoot_malloc_suite_contig(want);
        if (!s) { rt_printf("chunk %d: shoot_malloc_suite_contig(%d) failed\n", i, want); break; }
        struct memChunk *c = GetFirstChunkFromSuite(s);
        uint32_t a = (uint32_t)GetMemoryAddressOfMemoryChunk(c);
        uint32_t sz = GetSizeOfMemoryChunk(c);
        if (sz < want) { rt_printf("chunk %d smaller than requested (%d), dropping it\n", i, sz); shoot_free_suite(s); break; }
        ch[i].suite = s;
        ch[i].base = ((uint32_t)UNCACHEABLE(a) + 4095) & ~4095;
        ch[i].state = CH_FREE; ch[i].n = 0;
        rt_printf("chunk %d at %08x, used from %08x, %d bytes\n", i, a, ch[i].base, sz);   /* v3.10 */
        nch++;
    }
    RT_SYNC_CACHES();                   /* no dirty cache lines may later land on DMA-written data */
}

/* ---- MEM1 row probes ---- */
static uint32_t m1_w, m1_h, pitch, ubuf, r_top, r_bot;

static uint32_t rt_probe(uint32_t row)
{
    uint32_t h = 0x811C9DC5;
    for (int s = 1; s <= 3; s++)
    {
        const volatile uint32_t *p = (const volatile uint32_t *)(ubuf + row * pitch + ((pitch * s / 4) & ~3));
        for (int i = 0; i < 4; i++) h = (h ^ p[i]) * 0x01000193;
    }
    return h;
}

/* value once the row has been unchanged for 50 us. Re-reads before every time
 * check: v12 could return a stale mid-write value after being preempted. */
static uint32_t rt_probe_stable(uint32_t row)
{
    uint32_t a = rt_probe(row);
    uint32_t t0 = rt_us(), t = t0;
    for (;;)
    {
        uint32_t b = rt_probe(row);
        uint32_t now = rt_us();
        if (b != a) { a = b; t = now; continue; }
        if (now - t >= 50 || now - t0 > 2000) break;
    }
    return a;
}

/* ---- frame-end IRQ hook ---- */
static struct semaphore *rt_fsem;       /* wakes the capture task (IRQ, HPTimer) */
static uint32_t hook_orig;
static int hook_on;
static volatile uint32_t irq_seq, irq_n, irq_t, irq_top, irq_bot;
static volatile int irq_armed, irq_log_on, irq_log_n;
struct rt_ev { uint32_t t, top, bot; };
static struct rt_ev *irq_log;           /* allocated once, never freed (the ISR may use it) */

/* v3.11 (silent pictures, mid-frame copy): at each frame-end IRQ hash SP_NIH rows of the frame just completed; the
 * copy of that frame, started mid-frame, is checked against them afterwards. Two sets, by IRQ number parity. */
#define SP_NIH 16
static volatile int sp_ih_on;
static uint32_t sp_ih_row[SP_NIH];
static volatile uint32_t sp_ih[2][SP_NIH], sp_ih_n[2];

static void rt_m1_isr(void *ctx)
{
    uint32_t t = RT_DMA_TIMER();
    uint32_t top = rt_probe(r_top), bot = rt_probe(r_bot);
    irq_seq++;
    RT_DMB();
    irq_t = t; irq_top = top; irq_bot = bot; irq_n++;
    RT_DMB();
    irq_seq++;
    if (sp_ih_on)
    {
        uint32_t nn = irq_n, k = nn & 1;
        sp_ih_n[k] = 0;
        for (int j = 0; j < SP_NIH; j++) sp_ih[k][j] = rt_probe(sp_ih_row[j]);
        RT_DMB();
        sp_ih_n[k] = nn;
    }
    if (irq_log_on && irq_log_n < RT_MAXIRQ)
    {
        irq_log[irq_log_n].t = t; irq_log[irq_log_n].top = top; irq_log[irq_log_n].bot = bot;
        irq_log_n++;
    }
    if (irq_armed) give_semaphore(rt_fsem);
    RT_CALL_ORIG(hook_orig, ctx);
}

static int rt_hook(void)
{
    uint32_t e = EDMAC_CBR_TABLE + M1_PORT * 8;
    uint32_t cbr = MEM(e), ctx = MEM(e + 4), init = MEM(RT_PATH + 0x50);
    rt_printf("port 3 complete CBR %08x ctx %08x, Mem1Path initialised %d\n", cbr, ctx, init);
    if (cbr != M1_CBR_CANON || init != 1) { rt_printf("not Canon's Mem1Path CBR: no IRQ hook\n"); return -1; }
    hook_orig = cbr;
    irq_n = 0;
    RT_DMB();
    MEM(e) = (uint32_t)&rt_m1_isr;
    hook_on = 1;
    return 0;
}

static void rt_unhook(void)
{
    if (!hook_on) return;
    uint32_t e = EDMAC_CBR_TABLE + M1_PORT * 8;
    irq_armed = 0; irq_log_on = 0;
    if (MEM(e) == (uint32_t)&rt_m1_isr) { MEM(e) = hook_orig; rt_printf("IRQ hook removed, %d IRQs seen\n", irq_n); }
    else rt_printf("IRQ hook was already replaced by Canon (%08x), left alone\n", MEM(e));
    hook_on = 0;
}

static int rt_irq_snapshot(uint32_t *n, uint32_t *t, uint32_t *top, uint32_t *bot)
{
    for (int i = 0; i < 100; i++)
    {
        uint32_t s1 = irq_seq;
        RT_DMB();
        *n = irq_n; *t = irq_t; *top = irq_top; *bot = irq_bot;
        RT_DMB();
        if (s1 == irq_seq && !(s1 & 1)) return 0;
    }
    return -1;
}

/* ---- HPTimer: self-check, survey sampler, wake-up ---- */
static volatile uint32_t hpt_fired;
static int hpt_ok;
static struct rt_ev *smp;
static volatile int smp_n, smp_over;

static void rt_hpt_chk(int last_expiry, void *p) { hpt_fired = RT_DMA_TIMER(); give_semaphore(rt_fsem); }
static void rt_hpt_wake(int last_expiry, void *p) { give_semaphore(rt_fsem); }

static void rt_smp_over(int last_expiry, void *p);
static void rt_smp_cbr(int last_expiry, void *p)
{
    if (smp_n < RT_NSMP)
    {
        smp[smp_n].t = RT_DMA_TIMER(); smp[smp_n].top = rt_probe(r_top); smp[smp_n].bot = rt_probe(r_bot);
        smp_n++;
    }
    if (smp_n < RT_NSMP) SetHPTimerNextTick(last_expiry, 1000, rt_smp_cbr, rt_smp_over, 0);
    else give_semaphore(rt_fsem);
}

static void rt_smp_over(int last_expiry, void *p)
{
    smp_over++;
    if (smp_n < RT_NSMP && smp_over < 200) SetHPTimerAfterNow(1000, rt_smp_cbr, rt_smp_over, 0);
    else give_semaphore(rt_fsem);
}

static void rt_drain(struct semaphore *s)
{
    for (int i = 0; i < 1000 && !take_semaphore(s, 1); i++) ;
}

/* ---- survey: 1 s of 1 ms samples + IRQ log ---- */
static uint32_t sv_est, sv_irq_med, sv_readout, sv_irq_after_bot, sv_irq_to_top;
static int sv_irq_n, sv_irq_new, sv_bot_events, sv_irq_chk, sv_irq_settled;

static void rt_survey(void)
{
    sv_est = sv_irq_med = sv_readout = sv_irq_after_bot = sv_irq_to_top = 0;
    sv_irq_n = sv_irq_new = sv_bot_events = sv_irq_chk = sv_irq_settled = 0;
    smp_n = 0; smp_over = 0; irq_log_n = 0;
    irq_log_on = hook_on;
    rt_drain(rt_fsem);
    if (hpt_ok)
    {
        int r = SetHPTimerAfterNow(1000, rt_smp_cbr, rt_smp_over, 0);
        if (r & 1) { rt_printf("survey: SetHPTimerAfterNow returned %d\n", r); msleep(1000); }
        else take_semaphore(rt_fsem, 3000);
    }
    else msleep(1000);
    irq_log_on = 0;
    int ns = smp_n, ni = irq_log_n;
    rt_printf("survey: %d samples (%d overruns), %d IRQs\n", ns, smp_over, ni);

    /* change events in the samples (new value vs the previous sample; >3 ms apart = new event) */
    uint32_t *bt = malloc(3 * 200 * sizeof(uint32_t));
    if (!bt) { rt_printf("survey: no memory for analysis\n"); return; }
    uint32_t *tt = bt + 200, *tmp = bt + 400;
    int nb = 0, nt = 0, k;
    for (int i = 1; i < ns; i++)
    {
        if (smp[i].bot != smp[i - 1].bot && nb < 200 && (!nb || d20(smp[i].t, bt[nb - 1]) > 3000)) bt[nb++] = smp[i].t;
        if (smp[i].top != smp[i - 1].top && nt < 200 && (!nt || d20(smp[i].t, tt[nt - 1]) > 3000)) tt[nt++] = smp[i].t;
    }
    sv_bot_events = nb;
    k = 0;
    for (int i = 1; i < nb; i++) tmp[k++] = d20(bt[i], bt[i - 1]);
    sv_est = median_u32(tmp, k);
    uint32_t est_med = sv_est;
    if (sv_est && (sv_est < 12000 || c_hfr) && k >= 10)   /* v5.29: 1 ms samples make an 8.34 ms period 8 or 9 ms: median 8.0, use the mean */
    {
        uint64_t sum = 0; int ok = 1;
        for (int i = 0; i < k; i++) { sum += tmp[i]; if (tmp[i] < sv_est / 2 || tmp[i] > sv_est * 3 / 2) ok = 0; }
        if (ok) sv_est = (uint32_t)(sum / k);
    }
    k = 0;                              /* readout: top change -> following bottom change */
    for (int i = 0; i < nb; i++)
    {
        uint32_t best = 0xFFFFFFFF;
        for (int j = 0; j < nt; j++) { uint32_t d = d20(bt[i], tt[j]); if (d < best) best = d; }
        if (best < (sv_est ? sv_est : 200000)) tmp[k++] = best;
    }
    sv_readout = median_u32(tmp, k);

    sv_irq_n = ni;
    k = 0;
    for (int i = 1; i < ni; i++) { tmp[k++] = d20(irq_log[i].t, irq_log[i - 1].t); if (irq_log[i].bot != irq_log[i - 1].bot) sv_irq_new++; }
    sv_irq_med = median_u32(tmp, k);
    k = 0;                              /* IRQ: time since the last bottom change */
    for (int i = 0; i < ni; i++)
    {
        uint32_t best = 0xFFFFFFFF;
        for (int j = 0; j < nb; j++) { uint32_t d = d20(irq_log[i].t, bt[j]); if (d < best) best = d; }
        if (best < 500000) tmp[k++] = best;
    }
    sv_irq_after_bot = median_u32(tmp, k);
    k = 0;                              /* IRQ: time until the next top change */
    for (int i = 0; i < ni; i++)
    {
        uint32_t best = 0xFFFFFFFF;
        for (int j = 0; j < nt; j++) { uint32_t d = d20(tt[j], irq_log[i].t); if (d < best) best = d; }
        if (best < 500000) tmp[k++] = best;
    }
    sv_irq_to_top = median_u32(tmp, k);
    /* the IRQ must mark a frame that has just completed: the bottom crop row
     * changed within the last 8 ms, and the next frame hasn't reached the top
     * crop row yet (no top change within 1 ms after the IRQ).
     * v17.1: 8 ms was tuned with the probe row ~107 rows above the frame end (FHD 1080 crop). A probe row
     * higher up (4K mode 2560x1080: 568 rows above the end, IRQ ~7.8 ms after it, rejected on 6-8 of 31 IRQs)
     * gets the measured time of the extra rows added: rows to the standard probe row x (readout / probe span). */
    uint32_t pm = MAX(107, m1_h * 107 / 1290), lim = 8000;
    if (sv_readout && r_bot > r_top + 64 && m1_h > pm && r_bot < m1_h - pm)
        lim += (uint32_t)((uint64_t)(m1_h - pm - r_bot) * sv_readout / (r_bot - r_top));
    lim = MIN(lim, 20000);
    /* v5.29: HFR (period < 12 ms): 119.88 has only ~1.2 ms between the frame-end IRQ and the next top row (vertical blank,
     * ROM SensorDrive slot 10), 100 fps ~2.9 ms. The fixed "no top change within 1 ms" and "bottom change < 8 ms" tests
     * were set for 24-30p; scale them with the measured period / blank (blank from the readout over the whole frame). */
    uint32_t ntmin = 1000;
    if (sv_est && (sv_est < 12000 || c_hfr))   /* v5.43: taller HFR runs 11.2-12.9 ms with the same ~1.2 ms blank */
    {
        uint32_t full = sv_readout && r_bot > r_top ? (uint32_t)((uint64_t)sv_readout * m1_h / (r_bot - r_top)) : 0;
        uint32_t blank = full && sv_est > full ? sv_est - full : 0;
        ntmin = MAX(300, MIN(1000, blank / 2));
        lim = MIN(lim, sv_est / 2);
        rt_printf("v5.29 survey: period %d us (median %d) < 12 ms: readout over the frame ~%d us, blank ~%d us -> top-row test %d us, "
                  "bottom-row test %d us\n", sv_est, est_med, full, blank, ntmin, lim);
    }
    if (nb)
        for (int i = 0; i < ni; i++)
        {
            uint32_t ab = 0xFFFFFFFF, nt_ = 0xFFFFFFFF;
            for (int j = 0; j < nb; j++) { uint32_t d = d20(irq_log[i].t, bt[j]); if (d < ab) ab = d; }
            for (int j = 0; j < nt; j++) { uint32_t d = d20(tt[j], irq_log[i].t); if (d < nt_) nt_ = d; }
            if (ab > 500000) continue;      /* no sample coverage around this IRQ */
            sv_irq_chk++;
            if (ab < lim && nt_ > ntmin) sv_irq_settled++;
        }
    rt_printf("survey: %d bottom-row changes, period %d us; readout (top->bottom crop row) %d us\n", nb, sv_est, sv_readout);
    rt_printf("survey: IRQ period %d us, %d of %d IRQ intervals had a new bottom row; IRQ %d us after the bottom-row "
              "change; next top-row change %d us after the IRQ\n", sv_irq_med, sv_irq_new, ni > 1 ? ni - 1 : 0,
              sv_irq_after_bot, sv_irq_to_top);
    rt_printf("survey: IRQ right after a completed frame (bottom row changed < %d.%d ms before, top row not yet) "
              "in %d of %d checked IRQs\n", lim / 1000, lim / 100 % 10, sv_irq_settled, sv_irq_chk);

    char n[32]; snprintf(n, sizeof(n), "ML/RT%02d.SYN", rt_run_id);
    FILE *f = rt_diag() ? FIO_CreateFile(n) : 0;
    if (f)
    {
        uint32_t hdr[4] = { 0x4E595352, ns, ni, sizeof(struct rt_ev) };   /* "RSYN", samples, IRQs, record size */
        FIO_WriteFile(f, hdr, sizeof(hdr));
        if (ns) FIO_WriteFile(f, smp, ns * sizeof(struct rt_ev));
        if (ni) FIO_WriteFile(f, irq_log, ni * sizeof(struct rt_ev));
        FIO_CloseFile(f);
    }
    free(bt);
}

/* ---- writer ---- */
/* ---- v15: MLV output ----
 * Pack-unit settings found by the v14.1 test (notes lv-survey.md): Mem1Path pack cfg
 * f3 = 0 gives ML raw_pixblock bit order, f2 = 1 gives 12-bit (with the width field
 * +0x18 set so Canon's port-3 xsize = (width*14)>>3 = w*12/8). Canon re-applies the
 * struct every frame. In MLV mode each buffer slot is one MLV block group:
 * VIDF header (32) + frameSpace (224) + frame, then a NULL block for any slack, so
 * the card writes stay whole chunks. Each file starts with MLVI+RAWI+IDNT+RTCI; the
 * MLVI frame count is rewritten when the file is closed. */
#define RT_VIDF_PRE  256
#define RT_BLACK14   2043               /* left OB of the movie-LV dump */
#define RT_WHITE14   16300              /* clip pile-up at 16382 */
#define RT_OB_LEFT   48                 /* FHD movie MEM1 2304x1290: optical-black columns (left) */
#define RT_OB_TOP    22                 /* ... and rows (top) */
#define RT_HDR_INFO  (52 + 180 + 84 + 44)
#define RT_HDR_BYTES 4096               /* header + NULL padding: keeps every chunk write 4 KiB-aligned in the file.
                                         * v15/v16 wrote 360-byte headers and the card ran at 98-99 MiB/s instead of
                                         * the 111-112 of BIN runs (all writes 360 bytes off sector alignment). */
struct __attribute__((packed)) rt_mlvi
{
    char magic[4]; uint32_t size; char ver[8]; uint64_t guid; uint16_t file_num, file_count; uint32_t flags;
    uint16_t vclass, aclass; uint32_t vframes, aframes, fps_nom, fps_den;
};
struct __attribute__((packed)) rt_vidf
{
    char type[4]; uint32_t size; uint64_t ts; uint32_t frame; uint16_t crop_x, crop_y, pan_x, pan_y; uint32_t space;
};
struct __attribute__((packed)) rt_blk { char type[4]; uint32_t size; uint64_t ts; };
static int c_bpp = 14, c_mlv, c_dng, pk_applied, c_fmt;   /* v5.118: c_fmt = rt_fmt_sel the clip records (names) */   /* v20: c_dng = silent-picture session (DNG per frame) */
static int c_crx;                       /* v4.25: lossless CRX clip */
static uint32_t c_rb, c_ch;
static uint32_t slot_pre, slot_null, c_x0, c_y0, c_cw, mlv_fps_nom, mlv_fps_den;
static uint64_t mlv_guid;
static uint32_t pk_orig[5], pk_w0, pk_wset;
static uint8_t *mlv_hdr;                /* RT_HDR_BYTES, malloc'd per MLV run */

/* v17: EDMAC copy self-test with the run's exact geometry: source pitch, crop byte offset, bytes per row and
 * address alignment (chunk bases are 4 KiB-aligned like MEM1 at 0x...A940 mod 64 = 0). In 4K movie mode the
 * 4256-px rows are only 8-byte aligned at 10/14-bit; every camera-verified copy before had 16-byte aligned rows.
 * Copies a 64-row pattern from chunk 0 to chunk 1 and compares every word. 0 = exact, -1 = mismatch, -2 = DMA timeout. */
static int rt_copy_selftest(uint32_t xoff, uint32_t chunk_bytes, uint32_t db)   /* v4.28: db passed in (direct source has 1 chunk) */
{
    uint32_t rows = 64, sb = ch[0].base;
    rows = MIN(rows, MIN(chunk_bytes / pitch, chunk_bytes / c_rb));
    for (uint32_t r = 0; r < rows; r++)
        for (uint32_t i = 0; i < pitch / 4; i++) MEM(sb + r * pitch + 4 * i) = 0xA5000000u ^ (r << 16) ^ i;
    for (uint32_t i = 0; i < rows * c_rb / 4; i++) MEM(db + 4 * i) = 0xEEEEEEEEu;
    uint32_t us = 0;
    if (rt_copy(sb + xoff, pitch, db, c_rb, rows, &us)) { rt_printf("!! copy self-test: DMA timed out\n"); return -2; }
    int bad = 0;
    for (uint32_t r = 0; r < rows; r++)
        for (uint32_t j = 0; j < c_rb / 4; j++)
        {
            uint32_t got = MEM(db + r * c_rb + 4 * j), want = MEM(sb + r * pitch + xoff + 4 * j);
            if (got != want)
            {
                if (!bad) rt_printf("!! copy self-test: row %d byte %d: got %08x, want %08x\n", r, 4 * j, got, want);
                bad++;
                break;                      /* count rows */
            }
        }
    rt_printf("copy self-test: %d rows, pitch %d, offset %d, %d bytes/row, row starts mod 16 = %d/%d: %s (%d bad rows), dma %d us\n",
              rows, pitch, xoff, c_rb, xoff % 16, (xoff + pitch) % 16, bad ? "MISMATCH" : "exact", bad, us);
    return bad ? -1 : 0;
}

extern int tall4k_active(void);          /* v4.75 tall4k_r.c: taller 4K frame held (10-bit ML order, tap owned there) */
extern int tall4k_width(void);           /* v5.03 tall4k_r.c: held frame width (4256, or 4480 when Wide is held) */
extern int tall4k_wfield(void);          /* v5.03: its 10-bit width field (3040 / 3200) */
extern int tall4k_open_gate(void);       /* v5.70: 4K tall/wide Open gate 3:2 held (Tall frame, record 3840x2560) */
extern int tall4k_held_mode(void);       /* v5.107: t4.mode value of the frame held now, 0 = none (readout figure) */
extern int fro_on;                       /* v5.119 fastro_r.c: Movie > RAW video (R) / 4K tall/wide (R) > Fast readout */
extern int fro_held(void);               /* v5.119: the fast line is up (normal 4K or with the taller frame) */
extern int fro_keys(int k);
extern void fro_tick(void);
extern MENU_UPDATE_FUNC(fro_menu_update);
static int rt_m1_4k(uint32_t w, uint32_t h) { return (w == 4256 || (w == 4480 && (h == 2214 || h == 2478))) && h >= 2214 && h <= 3098; }   /* v4.75: 4K incl. taller; v5.03 wide */

static int rt_pack_apply(int bpp, int ml_order)
{
    if (tall4k_active())
    {
        /* v4.75: the taller test holds port 3 at 10-bit, ML order, width field 3040. Only 10-bit fits MEM1 at that
         * height; flip the bit order only (same bytes per line), and put it back the same way. */
        for (int i = 0; i < 5; i++) pk_orig[i] = MEM(RT_PATH + 0x64 + 4 * i);
        pk_w0 = MEM(RT_PATH + 0x18);
        if (bpp != 10 || pk_orig[2] != 0 || pk_w0 != (uint32_t)tall4k_wfield())
        { rt_printf("taller 4K held: needs 10-bit (bpp %d, f2 %d, width field %d)\n", bpp, pk_orig[2], pk_w0); return -1; }
        uint32_t old = cli();
        MEM(RT_PATH + 0x64 + 12) = ml_order ? 0 : 1;
        sei(old);
        pk_applied = 2;
        msleep(100);
        rt_printf("pack cfg (taller 4K held): order %d -> %d only, unit reg %08x\n", pk_orig[3], ml_order ? 0 : 1, MEM(0xD0422224u));
        return 0;
    }
    for (int i = 0; i < 5; i++) pk_orig[i] = MEM(RT_PATH + 0x64 + 4 * i);
    pk_w0 = MEM(RT_PATH + 0x18);
    uint32_t md = MEM(RT_PATH);
    if (pk_orig[0] != 0 || pk_orig[1] != 1 || pk_orig[2] != 2 || pk_orig[3] != 1 || pk_orig[4] != 0)
    { rt_printf("pack cfg {%d,%d,%d,%d,%d} is not Canon's default: not touching it\n", pk_orig[0], pk_orig[1], pk_orig[2], pk_orig[3], pk_orig[4]); return -1; }
    if (md >= 0x14 || (MEM(RT_PATH + 0x28) && (md == 0xb || md == 0xf || md == 9)) || pk_w0 != MEM(RT_PATH + 0x10))
    { rt_printf("Mem1Path mode %d / width source %d vs %d: not the layout tested in v14.1\n", md, pk_w0, MEM(RT_PATH + 0x10)); return -1; }
    uint32_t wset = pk_w0, f2 = bpp == 14 ? 2 : bpp == 12 ? 1 : 0;   /* v14.1: f2 2/1/0 = 14/12/10-bit */
    if (bpp != 14)
    {
        uint32_t lb = pk_w0 * bpp / 8;
        wset = (lb * 8 + 13) / 14;                  /* Canon sets port-3 xsize = (width * 14) >> 3 */
        if (((wset * 14) >> 3) != lb || (pk_w0 * bpp) % 8) { rt_printf("no width field gives %d bytes per line\n", lb); return -1; }
    }
    uint32_t old = cli();
    MEM(RT_PATH + 0x18) = wset;
    MEM(RT_PATH + 0x64 + 8) = f2;
    MEM(RT_PATH + 0x64 + 12) = ml_order ? 0 : 1;
    sei(old);
    pk_applied = 1;
    pk_wset = wset;                                 /* v5.29: HFR exit reflex (rr_hfr_tick) */
    msleep(300);
    rt_printf("pack cfg: f2=%d f3=%d, width field %d -> %d (port-3 line %d bytes); unit reg %08x\n", f2,
              ml_order ? 0 : 1, pk_w0, wset, (wset * 14) >> 3, MEM(0xD0422224u));
    return 0;
}

static void rt_pack_restore(void)
{
    if (!pk_applied) return;
    if (pk_applied == 2)                   /* v4.75: taller 4K held: bit order back only (never Canon's 14-bit here) */
    {
        uint32_t old = cli(); MEM(RT_PATH + 0x64 + 12) = pk_orig[3]; sei(old);
        pk_applied = 0;
        rt_printf("pack cfg order restored (taller 4K held), unit reg %08x\n", MEM(0xD0422224u));
        return;
    }
    uint32_t old = cli();
    MEM(RT_PATH + 0x18) = pk_w0;
    MEM(RT_PATH + 0x64 + 8) = pk_orig[2];
    MEM(RT_PATH + 0x64 + 12) = pk_orig[3];
    sei(old);
    pk_applied = 0;
    msleep(100);
    rt_printf("pack cfg restored: width field %d, unit reg %08x\n", MEM(RT_PATH + 0x18), MEM(0xD0422224u));
}

/* v5.29 HFR, capture task, every frame / 20 ms timeout. 0 = keep recording, else why the clip ends:
 * 1 Canon left mode 9, 2 slot left 10/11, 3 Canon rewrote the width field (path rebuild), 4 +0x1c not 786.
 * Reflex (as tall4k's): once Canon has written its own width into +0x18 while our 10-bit depth is set, put Canon's
 * 14-bit depth back at once, so the port-3 line length and depth agree again (a 14-bit line at 922 rows is 3.7 MB, far
 * inside the 16 MB MEM1 buffer, so the mismatch can't overrun; it is logged). Also re-hooks the frame-end IRQ when
 * Canon re-registered its own port-3 CBR (only over Canon's CBR, as hfrprobe_r.c). No logging here (not task-safe). */
static int rr_hfr_tick(void)
{
    uint32_t w18 = MEM(RT_PATH + 0x18), f2 = MEM(RT_PATH + 0x64 + 8);
    uint32_t m = RR_SMODE(), sl = RR_SLOT(), h1c = MEM(RT_PATH + 0x1c);
    int e = m != 9 ? 1 : !rr_hfr_slot_ok(sl) ? 2 : h1c != RR_HFR_ROWS() ? 4 : 0;
    if (pk_applied == 1 && f2 != pk_orig[2] && w18 != pk_wset)
    {
        uint32_t o = cli();
        MEM(RT_PATH + 0x64 + 8) = pk_orig[2];
        MEM(RT_PATH + 0x64 + 12) = pk_orig[3];
        sei(o);
        rr_hfr_reflex++;
        if (!e) e = 3;
    }
    if (e)
    {
        rr_hfr_exit_t = rt_us(); rr_hfr_exit_w18 = w18; rr_hfr_exit_f2 = f2;
        rr_hfr_exit_m = (m & 0xff) | (sl & 0xff) << 8 | h1c << 16;
        return e;
    }
    uint32_t ent = EDMAC_CBR_TABLE + M1_PORT * 8;
    if (hook_on && MEM(ent) == M1_CBR_CANON && MEM(RT_PATH + 0x50) == 1)
    {
        RT_DMB();
        MEM(ent) = (uint32_t)&rt_m1_isr;
        rr_hfr_rehooks++;
    }
    return 0;
}

static void rt_fps_of(uint32_t period_us, uint32_t *nom, uint32_t *den)
{
    static const uint32_t c[][2] = { { 24000, 1001 }, { 24000, 1000 }, { 25000, 1000 }, { 30000, 1001 }, { 30000, 1000 },
                                     { 50000, 1000 }, { 60000, 1001 }, { 100000, 1000 }, { 120000, 1001 } };   /* v5.29: HFR */
    *nom = period_us ? (uint32_t)(1000000000ULL / period_us) : 30000; *den = 1000;
    for (int i = 0; i < COUNT(c); i++)
    {
        uint32_t p = (uint32_t)(1000000ULL * c[i][1] / c[i][0]);
        if (period_us > p - p / 50 && period_us < p + p / 50) { *nom = c[i][0]; *den = c[i][1]; return; }
    }
}

/* v5.146 contrast AF (caf_r.c): sharpness of a box in the frame just completed (v5.148: a tenth of the picture each way, at
 * Canon's AF point). 32 row pairs, 8 rows apart, 112 green pixels each: squared differences over 4 px and between the two rows, over the mean squared (so exposure
 * doesn't matter). ~18 KB of uncached reads; the next frame overwrites these rows ~20 ms after the IRQ. */
#define CAF_NPX 112
#define CAF_NR  32
static int rr_caf_fx = 500, rr_caf_fy = 500;
void rr_caf_place(int fx, int fy) { rr_caf_fx = fx; rr_caf_fy = fy; }
static CONFIG_INT("r.rawrec.uncropaf", rr_caf_on, 1);
int rr_caf_live(void)
{
    return rr_caf_on && rr_mode == RR_M_UNCROP && rr_active && c_hfr && rr_t0_ms && !rr_stop && hook_on && c_bpp <= 12 && c_bpp >= 10;
}
static void caf_row(uint32_t row, uint32_t x, int16_t *out)     /* green of an even row: odd columns; x multiple of 16 */
{
    const volatile uint32_t *p = (const volatile uint32_t *)(ubuf + row * pitch + x * c_bpp / 8);
    uint64_t acc = 0;
    int have = 0;
    const uint32_t mask = (1u << c_bpp) - 1;
    for (int i = 0; i < CAF_NPX * 2; i++)
    {
        if (have < c_bpp) { acc |= (uint64_t)*p++ << have; have += 32; }
        if (i & 1) out[i >> 1] = (uint32_t)acc & mask;
        acc >>= c_bpp; have -= c_bpp;
    }
}
int rr_caf_sample(uint32_t *last)
{
    uint32_t n = irq_n;
    if (!*last) *last = n;                                      /* start with the next frame */
    if (n == *last) return RR_CAF_WAIT;
    *last = n;
    if (c_cw < CAF_NPX * 2 + 64 || c_ch < 400) return -1;
    static int16_t a[CAF_NPX], b[CAF_NPX];
    uint32_t bh = c_ch / 10, dy = ((bh - 10) / CAF_NR) & ~1u;
    uint32_t x = (c_x0 + COERCE((int)(c_cw * rr_caf_fx / 1000) - CAF_NPX, 0, (int)c_cw - 2 * CAF_NPX - 16) + 15) & ~15u;
    uint32_t y0 = (c_y0 + COERCE((int)(c_ch * rr_caf_fy / 1000) - (int)bh / 2, 0, (int)(c_ch - bh))) & ~1u;
    uint64_t sh = 0, sv = 0;
    uint32_t sum = 0;
    for (int r = 0; r < CAF_NR; r++)
    {
        caf_row(y0 + r * dy, x, a);
        caf_row(y0 + r * dy + 8, x, b);
        for (int i = 0; i < CAF_NPX; i++)
        {
            int d = a[i] - b[i];
            sv += d * d; sum += a[i] + b[i];
            if (i < 2) continue;
            d = a[i] - a[i - 2]; sh += d * d;
            d = b[i] - b[i - 2]; sh += d * d;
        }
    }
    if (d20(RT_DMA_TIMER(), irq_t) > 14000) return RR_CAF_WAIT; /* started or ran late: maybe half the next frame */
    const int black = RT_BLACK14 >> (14 - c_bpp);
    int mean = (int)(sum / (CAF_NR * 2 * CAF_NPX)) - black;
    if (mean < 2 << (c_bpp - 10)) return -2;
    return (int)MIN((sh + 2 * sv) * 100000 / (CAF_NR * 2 * CAF_NPX) / (uint32_t)(mean * mean), 100000000);
}

static uint32_t rr_hfr_obt(void) { return RR_H33_11(hfrtall_33()) ? 46 : RR_OB_TOP_HFR; }   /* HFR MEM1: top optical-black rows */

/* v5.141 crop origin in MEM1: centred, x on 64 px. 4K 3840x2160 centred on MEM1 started at row 26, but the picture starts
 * at row 46 (20 black rows on top, camera M22-1434): such a crop is centred on the picture's rows instead (even row). */
static void rt_crop_origin(uint32_t mw, uint32_t mh, uint32_t cw, uint32_t ch, uint32_t *x0, uint32_t *y0)
{
    *x0 = ((mw - cw) / 2) & ~63;
    *y0 = ((mh - ch) / 2) & ~1;
    if (rt_m1_4k(mw, mh) && cw < mw && *y0 < 46 && ch + 46 <= mh) *y0 = (46 + (mh - 46 - ch) / 2) & ~1;
}

/* MLVI + RAWI + IDNT + RTCI (+ WAVI with audio, v19) for one file */
static volatile int ra_on;              /* v19 audio (see below) */
static volatile uint32_t ra_part_count;
static void rt_mlv_build_hdr(int file_num, uint32_t vframes)
{
    memset(mlv_hdr, 0, RT_HDR_BYTES);
    struct rt_mlvi *m = (struct rt_mlvi *)mlv_hdr;
    memcpy(m->magic, "MLVI", 4); m->size = 52; memcpy(m->ver, "v2.0", 5); m->guid = mlv_guid;
    m->file_num = file_num; m->file_count = 0; m->vclass = c_crx ? (1 | 0x1000) : 1; m->vframes = vframes;   /* v4.25: 0x1000 = CRX (ours) */
    m->fps_nom = mlv_fps_nom; m->fps_den = mlv_fps_den;
    if (ra_on) { m->aclass = 1; m->aframes = ra_part_count; }
    uint8_t *p = mlv_hdr + 52;
    struct rt_blk *b = (struct rt_blk *)p;                       /* RAWI */
    memcpy(b->type, "RAWI", 4); b->size = 180;
    uint16_t *res = (uint16_t *)(p + 16); res[0] = c_cw; res[1] = c_ch;
    int32_t *ri = (int32_t *)(p + 20);                           /* raw_info, 40 words */
    static const int32_t cm[9] = { 6446, -366, -864, -4436, 12204, 2513, -952, 2496, 6348 };  /* Adobe EOS R D65 */
    ri[0] = 1; ri[2] = c_ch; ri[3] = c_cw; ri[4] = c_rb; ri[5] = frame_bytes; ri[6] = c_bpp;
    int lsh = 14 - c_bpp;                                        /* hardware drops low bits: 12-bit ~ /4, 10-bit ~ /16 */
    ri[7] = (RT_BLACK14 + (lsh ? 1 << (lsh - 1) : 0)) >> lsh; ri[8] = RT_WHITE14 >> lsh;
    /* v16.7: optical-black borders of the FHD movie MEM1 frame (2304x1290, measured on v16.6 full-frame runs:
     * 48 columns left, 22 rows top, black 127.5 at 10-bit). Mark them outside the active area so raw
     * converters crop them (DNG ActiveArea); the data stays in the file for black-level checks. */
    uint32_t ax = 0, ay = 0, obl = 0, obt = 0;
    if (m1_w == 2304 && m1_h == 1290) { obl = RT_OB_LEFT; obt = RT_OB_TOP; }
    if (rt_m1_4k(m1_w, m1_h)) { obl = 144; obt = 46; }   /* v17.1: 4K movie MEM1, measured on v17 RT00 (black 2049 @14-bit) */
    if (c_hfr && m1_w == RR_HFR_W && m1_h == RR_HFR_ROWS()) { obl = RT_OB_LEFT; obt = rr_hfr_obt(); }   /* v5.29 HFR 2304x786; v5.43 taller; v5.132 1:1 rows: 46 (camera v5.131) */
    if (c_x0 < obl) ax = obl - c_x0;
    if (c_y0 < obt) ay = obt - c_y0;
    uint32_t ay2 = c_ch;
    if (tall4k_active() && c_cw == 4256 && c_ch == 2414 && c_y0 == 0)
    {   /* v4.85 4K frame height 16:9: the +200 centred frame's 4112x2368 picture cropped to 16:9 (same centre as
         * Canon's 4K). Only the active area changes: all rows stay in the file, raw converters show 16:9.
         * v4.87: 28 rows off each end -> 4112x2312 (1.7785). v4.85's 27/28 (2313 rows) put the active area's top
         * on an odd row (73): the Bayer phase flipped and LibRaw rendered M16-2152 grey with green edges. */
        ay += 28; ay2 = c_ch - 28;
    }
    uint32_t ax2 = c_cw;
    if (rt_m1_4k(m1_w, m1_h) && m1_w == 4256 && c_cw == 4256 && c_x0 == 0) ax2 = 4248;
        /* v5.18: 4K Full frame, 16:9 and Tall: the last 8 columns of a 4256 line (4248..4255) are receiver pad with the
         * Bayer phase shuffled (R/G swapped in 4248-4249, 4252-4255; every clip since v17.1, a magenta line at the right
         * edge of a render). Active area 144..4247 = 4104 wide. Wide (4480) drops its own 16 below. */
    if (tall4k_active() && c_cw == 4480 && c_x0 == 0)
    {   /* v5.04 4K frame height Wide: the last 16 columns (4464..4479) come out with the Bayer order shuffled (camera
         * M18-1958: R/G phase swapped in 4464-4469, 4472-4473, 4476-4479), like normal 4K's 8 receiver pad columns
         * at the end of the line. Active area 144..4463 = 4320x2168. */
        ax2 = 4464;
        if (c_ch == 2478 && c_y0 == 0) ay += 2;   /* v5.05 Wide 16:9: rows 48..2477 = 2430 -> 4320x2430 (16:9, even top row) */
    }
    if (c_hfr && c_cw == RR_HFR_W && c_x0 == 0) ax2 = c_cw - RR_HFR_PADR;
        /* v5.29 HFR: the last 16 columns read ~2060 sd 6-10 in the v5.28 tap probe (pad / dark?, like 4K's pad columns):
         * active area 48..2287 x 24..785 = 2240x762 until a full-row check on the PC says otherwise. */
    ri[9] = 0; ri[10] = 0; ri[11] = ax2 - ax; ri[12] = ay2 - ay;  /* jpeg crop, relative to the active area */
    ri[13] = ay; ri[14] = ax; ri[15] = ay2; ri[16] = ax2;         /* active area: y1, x1, y2, x2 */
    ri[19] = 0x02010100; ri[20] = 21;                            /* RGGB, D65 */
    for (int i = 0; i < 9; i++) { ri[21 + 2 * i] = cm[i]; ri[22 + 2 * i] = 10000; }
    ri[39] = 1100;
    p += 180;
    b = (struct rt_blk *)p;                                      /* IDNT */
    memcpy(b->type, "IDNT", 4); b->size = 84;
    memcpy(p + 16, "Canon EOS R", 11);
    *(uint32_t *)(p + 48) = 0x80000424;
    p += 84;
    b = (struct rt_blk *)p;                                      /* RTCI */
    memcpy(b->type, "RTCI", 4); b->size = 44;
    struct tm now;
    memset(&now, 0, sizeof(now));
    LoadCalendarFromRTC(&now);
    uint16_t *t = (uint16_t *)(p + 16);
    t[0] = now.tm_sec; t[1] = now.tm_min; t[2] = now.tm_hour; t[3] = now.tm_mday; t[4] = now.tm_mon;
    t[5] = now.tm_year; t[6] = now.tm_wday; t[7] = now.tm_yday; t[8] = now.tm_isdst;
    p += 44;
    int wavi = 0, rawc = 0;
    if (c_hfr)                                                   /* v5.29: RAWC (mlv_rawc_hdr_t): 3x5 subsampled readout */
    {
        b = (struct rt_blk *)p;
        memcpy(b->type, "RAWC", 4); b->size = 32; b->ts = 1;
        uint16_t *r16 = (uint16_t *)(p + 16);
        r16[0] = 6720; r16[1] = 4480; r16[2] = 100; r16[3] = 0;  /* sensor resolution, crop factor x100, reserved */
        uint8_t *r8 = p + 24;
        r8[0] = 3; r8[1] = 0;                                    /* columns: 3 (binning vs skipping unknown) */
        if (c_h33) { r8[2] = RR_H33_11(c_h33) ? 1 : 3; r8[3] = 0; }   /* v5.42 HFR rows 3x3: rows binned in threes like FHD (square px) */
        else { r8[2] = 1; r8[3] = 4; }                           /* rows: 1 read of 5 (readout record {3, 5, ..}) */
        int16_t *o16 = (int16_t *)(p + 28); o16[0] = -32768; o16[1] = -32768;   /* offset unknown */
        p += 32; rawc = 32;
    }
    if (ra_on)                                                   /* v19: WAVI, 48 kHz 16-bit stereo PCM */
    {
        b = (struct rt_blk *)p;
        memcpy(b->type, "WAVI", 4); b->size = 32; b->ts = 1;         /* non-zero: mlv_dump ignores a WAVI at 0 */
        uint16_t *w16 = (uint16_t *)(p + 16); uint32_t *w32 = (uint32_t *)(p + 20);
        w16[0] = 1; w16[1] = 2;                                  /* format PCM, channels */
        w32[0] = 48000; w32[1] = 192000;                         /* sampling rate, bytes per second */
        uint16_t *w16b = (uint16_t *)(p + 28); w16b[0] = 4; w16b[1] = 16;   /* block align, bits per sample */
        p += 32; wavi = 32;
    }
    b = (struct rt_blk *)p;                                      /* NULL padding to RT_HDR_BYTES */
    memcpy(b->type, "NULL", 4); b->size = RT_HDR_BYTES - RT_HDR_INFO - wavi - rawc;
}

/* rewrite this file's MLVI with its frame count, then close it */
static void rt_mlv_close(FILE *f, int file_num, uint32_t vframes)
{
    rt_mlv_build_hdr(file_num, vframes);
    FIO_SeekSkipFile(f, 0, SEEK_SET);
    FIO_WriteFile(f, mlv_hdr, 52);
    FIO_CloseFile(f);
}

/* headers inside a slot: VIDF before the frame, NULL block after it */
static void rt_mlv_slot(uint32_t slot, uint32_t frame_no, uint32_t ts_us)
{
    struct rt_vidf v;
    memset(&v, 0, sizeof(v));
    memcpy(v.type, "VIDF", 4); v.size = RT_VIDF_PRE + frame_bytes; v.ts = ts_us; v.frame = frame_no;
    v.crop_x = c_x0 & ~7; v.crop_y = c_y0; v.pan_x = c_x0; v.pan_y = c_y0; v.space = RT_VIDF_PRE - sizeof(v);
    memcpy((void *)slot, &v, sizeof(v));
    if (slot_null)
    {
        struct rt_blk n = { { 'N', 'U', 'L', 'L' }, slot_null, ts_us };
        memcpy((void *)(slot + RT_VIDF_PRE + frame_bytes), &n, sizeof(n));
    }
}

static struct semaphore *rt_wsem;
static uint32_t first_t;     /* v19: forward (capture section) */

/* ---- v19 audio: the camera's microphone into the MLV (48 kHz, 16-bit, stereo) ----
 * Canon's SoundDev API (stage 2 probe, camera-verified 2026-10-30: clean start/stop, 0.5 s chunks of 96096 B at
 * 29.97p in a 5 s ring, samples big-endian). Canon's callbacks only queue chunk addresses; ra_task copies each chunk
 * (uncached, byte-swapped to little-endian) into a prepared AUDF block (padded with a NULL block to a 4 KiB multiple,
 * so the video writes stay 4 KiB-aligned); the writer task writes prepared blocks between video chunks.
 * Audio starts (SetInStart) just before video capture; the samples before the first video frame are dropped, so
 * audio and video start together (within about a frame). Needs Canon's live-view audio already on (Sound recording
 * Auto/Manual): ML never lets Canon allocate its audio area while the recorder holds the shoot memory. */
#ifndef RT_HOST                         /* host test: fakes in tests/rectest_host */
static int      (*const SoundDev_SetAudioInit)(int mode, int z, int sync, int fmt) = (void *)0xE05EDAF7;
static int      (*const SoundDev_SetRecParam)(int *p)                               = (void *)0xE05EE3F9;
static int      (*const SoundDev_SetMovieStart)(int mode)                           = (void *)0xE05EDB95;
static int      (*const SoundDev_SetInStart)(void)                                  = (void *)0xE05EDDF7;
static int      (*const SoundDev_SetMovieStop)(int mode)                            = (void *)0xE05EDD73;
static int      (*const SoundDev_SetAudioEnd)(int mode)                             = (void *)0xE05EDDAF;
static uint32_t (*const AprocCtrl_GetMovieAdr)(void)                                = (void *)0xE0293C4F;
static uint32_t (*const AprocCtrl_GetMovieSize)(void)                               = (void *)0xE0293C81;
static uint32_t (*const AprocCtrl_GetRecEndian)(void)                               = (void *)0xE0293DA9;
static int      (*const ACTRL_IsActiveState)(int mask, int lock)                    = (void *)0xE024D0FD;
#endif

static CONFIG_INT("r.rawrec.audio", rr_audio, 0);

#if defined(RR_STAGEA) && !defined(RT_HOST)
/* v5.149 read-only: does Canon's movie audio memory exist in HFR? RAM reads only: AprocCtrl_GetMovieAdr / Size assert when
 * the object is missing. Object pointer *(0x9C58 + 0x28), address +0x10, size +0x14 [ROM E0293C4E / E0293C80]; state flags as in
 * ra_start (0x11 play, 0x22 record), Canon's own check without taking its lock. */
#define RA_APROC 0x9C58
static void ra_probe(const char *when)
{
    uint32_t o = MEM(RA_APROC + 0x28), c = MEM(0x9D04);
    int ok = o >= 0x1000 && o < 0x40000000 && !(o & 3);
    rr_hfr_bc("t=%d audio %s: mode %d, object %x, adr %x size %x, state 11:%d 22:%d, ML audio %d\n", get_ms_clock(), when, RR_SMODE(), o,
              ok ? MEM(o + 0x10) : 0, ok ? MEM(o + 0x14) : 0, c ? ACTRL_IsActiveState(0x11, 0) : -1,
              c ? ACTRL_IsActiveState(0x22, 0) : -1, rr_audio);
}
#else
#define ra_probe(when) do { } while (0)
#endif

#define RA_NBUF   4
#define RA_BLK    98304                 /* AUDF 24 + RA_PAYLOAD 96000 + NULL padding, a multiple of 4096 */
#define RA_QMAX   32
struct __attribute__((packed)) rt_audf { char type[4]; uint32_t size; uint64_t ts; uint32_t frame, space; };
struct ra_q { uint32_t adr1, size1, adr2, size2; };
static struct ra_q ra_q[RA_QMAX];
static volatile int ra_qhead, ra_qtail, ra_qover;
static uint8_t *ra_buf;                 /* RA_NBUF x RA_BLK, fio_malloc'd before the video chunks */
static volatile int ra_ready[RA_NBUF];  /* 0 free, else bytes ready to write */
static int ra_widx;                     /* writer side */
static volatile int ra_started, ra_start_cb, ra_stop_cb, ra_err_cb, ra_stop_req, ra_task_done, ra_task_alive;   /* ra_on, ra_part_count: above */
static volatile int ra_skip_d, ra_skip_logged;
static int ra_stuck;                    /* Canon never confirmed a stop: no audio until power-cycle */   /* first frame - audio start (us); logged by the main task */
static uint32_t ra_count, ra_samples, ra_skip, ra_lost, ra_t_in, ra_endian, ra_bytes_written;
static int ra_sync;
static int ra_p[19];

static void ra_queue(int *info)
{
    int h = ra_qhead, n = (h + 1) % RA_QMAX;
    if (!info) return;
    if (n == ra_qtail) { ra_qover++; return; }
    ra_q[h].adr1 = info[0x35]; ra_q[h].size1 = info[0x36]; ra_q[h].adr2 = info[0x37]; ra_q[h].size2 = info[0x38];
    ra_qhead = n;
}
static void ra_cb_start(int inst, int err) { ra_start_cb = 1; }
static void ra_cb_rec(int inst, int *info) { ra_queue(info); }
static void ra_cb_stop(int inst, int *info) { ra_queue(info); ra_stop_cb = 1; }
static void ra_cb_err(int inst, int code) { ra_err_cb++; }
static void ra_cb_pause(int inst, int *info) { }

static int ra_sync_code(void)
{
    if (mlv_fps_nom == 30000 && mlv_fps_den == 1001) return 4;
    if (mlv_fps_nom == 24000 && mlv_fps_den == 1001) return 7;
    if (mlv_fps_nom == 25000) return 5;
    if (mlv_fps_nom == 24000) return 6;
    if (mlv_fps_nom == 60000 && mlv_fps_den == 1001) return 1;
    if (mlv_fps_nom == 50000) return 2;
    return -1;
}

/* Audio goes into the MLV in fixed 0.5 s AUDF blocks (RA_PAYLOAD bytes each, the last one padded with silence):
 * mlv_dump places each AUDF at frameNumber x its own payload size, so a short block (the trimmed first chunk, the
 * stop chunk) left gaps or overwrote audio in its WAV. Canon's chunks (~0.5 s, size depends on the sync code) are
 * re-cut into these blocks. Timestamps: WAVI 1 us, AUDF n = 2 us + n x 0.5 s (non-zero: mlv_dump treats a WAVI with
 * timestamp 0 as missing, and AUDF must sort after WAVI). */
#define RA_PAYLOAD 96000                /* 0.5 s of 48 kHz 16-bit stereo */
static int ra_fill_idx, ra_fill_n;      /* block being filled, bytes in it */
static volatile uint32_t ra_fpk[2], ra_fclip_n[2];   /* v19.2: peak / full-scale samples over EVERY sample (ra_task) */

/* close the block being filled (pad with silence to RA_PAYLOAD), hand it to the writer */
static void ra_finish_block(void)
{
    if (!ra_fill_n) return;
    uint8_t *blk = ra_buf + ra_fill_idx * RA_BLK;
    if (ra_fill_n < RA_PAYLOAD) memset(blk + 24 + ra_fill_n, 0, RA_PAYLOAD - ra_fill_n);
    struct rt_audf *h = (struct rt_audf *)blk;
    memcpy(h->type, "AUDF", 4); h->size = 24 + RA_PAYLOAD; h->frame = ra_count; h->space = 0;
    h->ts = 2 + (uint64_t)ra_count * 500000;
    ra_count++;
    ra_samples += ra_fill_n / 4;            /* real samples (padding not counted) */
    uint32_t used = 24 + RA_PAYLOAD, total = (used + 16 + 4095) & ~4095;
    struct rt_blk *nb = (struct rt_blk *)(blk + used);
    memcpy(nb->type, "NULL", 4); nb->size = total - used; nb->ts = h->ts;
    ra_ready[ra_fill_idx] = total;
    ra_fill_idx = (ra_fill_idx + 1) % RA_NBUF;
    ra_fill_n = 0;
    give_semaphore(rt_wsem);
}

/* append one Canon chunk (skip applied, byte-swapped) to the AUDF blocks */
static void ra_consume(struct ra_q *q)
{
    uint32_t parts[2][2] = { { q->adr1, q->size1 }, { q->adr2, q->size2 } };
    for (int k = 0; k < 2; k++)
    {
        uint32_t a = parts[k][0], sz = parts[k][1] & ~3;
        if (!a || !sz) continue;
        if (ra_skip) { uint32_t s = MIN(ra_skip, sz); a += s; sz -= s; ra_skip -= s; }
        while (sz)
        {
            if (!ra_fill_n)                     /* new block: wait for the writer to free this buffer */
            {
                int waited = 0;
                while (ra_ready[ra_fill_idx] && waited < 3000) { msleep(10); waited += 10; }
                if (ra_ready[ra_fill_idx]) { ra_lost++; return; }   /* writer stuck: drop the rest of this chunk */
            }
            uint32_t take = MIN(sz, (uint32_t)(RA_PAYLOAD - ra_fill_n));
            const uint8_t *src = UNCACHEABLE(a);
            uint8_t *d = ra_buf + ra_fill_idx * RA_BLK + 24 + ra_fill_n;
            if (ra_endian == 1)
                for (uint32_t i = 0; i < take; i += 2) { d[i] = src[i + 1]; d[i + 1] = src[i]; }
            else
                memcpy(d, src, take);
            {   /* v19.2: meter peaks and clips from every sample (the live meter reads only 20 ms per 125 ms and
                 * missed claps on the camera); d is frame-aligned (skip, take and ra_fill_n are multiples of 4) */
                const int16_t *sm = (const int16_t *)d;
                uint32_t p0 = ra_fpk[0], p1 = ra_fpk[1], c0 = 0, c1 = 0;
                for (uint32_t i = 0; i < take / 2; i += 2)
                {
                    int l = sm[i], r = sm[i + 1];
                    if (l < 0) l = -l;
                    if (r < 0) r = -r;
                    if ((uint32_t)l > p0) p0 = l;
                    if ((uint32_t)r > p1) p1 = r;
                    if (l >= 32767) c0++;
                    if (r >= 32767) c1++;
                }
                ra_fpk[0] = p0; ra_fpk[1] = p1; ra_fclip_n[0] += c0; ra_fclip_n[1] += c1;
            }
            ra_fill_n += take; a += take; sz -= take;
            if (ra_fill_n == RA_PAYLOAD) ra_finish_block();
        }
    }
}

static void ra_task(void *unused)
{
    for (;;)
    {
        if (ra_qtail == ra_qhead) { if (ra_stop_req) break; msleep(20); continue; }
        if (!first_t) { if (ra_stop_req) break; msleep(10); continue; }   /* skip is known once the first frame is in */
        if (ra_skip == 0xFFFFFFFF)
        {
            int32_t d = (int32_t)(first_t - ra_t_in);
            ra_skip = d > 0 ? ((uint32_t)((uint64_t)d * 48000 / 1000000) * 4) : 0;
            ra_skip_d = d; ra_skip_logged = 1;    /* printed by the main task (rt_printf is not task-safe) */
        }
        ra_consume(&ra_q[ra_qtail]);
        ra_qtail = (ra_qtail + 1) % RA_QMAX;
    }
    if (first_t) ra_finish_block();          /* last partial block, padded with silence */
    ra_task_done = 1;
    ra_task_alive = 0;
}

/* ---- v19.1 audio meters while recording (Movie > RAW video > Audio meters) ----
 * Canon hands chunks over only every ~0.5 s, too slow for a meter, so ra_meter_task reads the newest 20 ms of
 * samples straight from Canon's MEM2 ring behind its write pointer (AprocCtrl_GetWriteAdr: MMIO read, polled
 * every 0.5 s by the camera-verified audio probe) ~8x/s, takes the peak per channel and draws two bars on ML's layer
 * under the REC status: -48..0 dBFS, green / yellow from -12 / red from -3, a peak-hold tick (1.5 s) and a CLIP box
 * per channel (lit for 2 s after a sample at full scale). Read-only; drawing uses bmp_fill only. The clip log gets
 * update count, peak levels, clip counts and the screen-refresh cost during the clip (A/B against meters off). */
#ifndef RT_HOST
static uint32_t (*const AprocCtrl_GetWriteAdr)(void)                                = (void *)0xE0293BBB;
#endif
extern uint32_t r_refresh_count, r_refresh_us_max, r_ximr_us_max;
static CONFIG_INT("r.rawrec.meter", rr_meter, 1);
static const uint16_t ra_db_tbl[49] = { 32767, 29205, 26029, 23198, 20675, 18427, 16423, 14637, 13045, 11627, 10362, 9235, 8231, 7336, 6538, 5827, 5193, 4629, 4125, 3677, 3277, 2920, 2603, 2320, 2068, 1843, 1642, 1464, 1305, 1163, 1036, 924, 823, 734, 654, 583, 519, 463, 413, 368, 328, 292, 260, 232, 207, 184, 164, 146, 130 };   /* 32768 x 10^(-k/20) */
static volatile int ra_meter_alive, ra_meter_stop;
static uint32_t ra_madr, ra_msize;
static uint32_t ra_m_updates, ra_m_bad, ra_m_clip[2], ra_m_maxpk[2], ra_m_ref0, ra_m_refus0, ra_m_ximr0;

/* v19.3: to the right of the REC status (riz), in the black band above the 16:9 movie image (rows 0-36 on the rear
 * screen; v19.2's bars below the status covered the image top and ML's top info line). The bars start after the
 * widest status text and run to the right edge; rr_meter_layout() computes x and the scale once (fonts loaded). */
static int RA_M_X = 300, RA_M_W = 384, RA_M_PX = 8, rr_m_layout_done;
#define RA_M_Y   10
#define RA_M_H   8
#define RA_M_GAP 2
#define RA_M_CLIP_W 20
#define RA_M_RIGHT 712
static void rr_meter_layout(void)
{
    if (rr_m_layout_done) return;
    int w = bmp_string_width(FONT(FONT_MED, COLOR_WHITE, COLOR_BLACK), " REC 00:00 2880x1216 14b ");
    int x = (8 + w + 10 + 3) & ~3;
    if (x < 200 || x > 420) x = 300;                 /* font not measurable: fixed fallback */
    int px = (RA_M_RIGHT - 4 - RA_M_CLIP_W - x) / 48;
    if (px < 4) px = 4;
    RA_M_X = x; RA_M_PX = px; RA_M_W = 48 * px;
    rr_m_layout_done = 1;
}

static int ra_db_of(uint32_t pk)        /* 0 .. 48 = dB below full scale, 49 = below -48 dB */
{
    for (int k = 0; k < 49; k++) if (pk >= ra_db_tbl[k]) return k;
    return 49;
}

/* peaks of the newest ~20 ms in Canon's ring; 0 if the write pointer looks wrong */
static int ra_meter_read(uint32_t *pl, uint32_t *pr)
{
    uint32_t w = AprocCtrl_GetWriteAdr();
    if (w < ra_madr || w >= ra_madr + ra_msize) { ra_m_bad++; return 0; }
    uint32_t off = (w - ra_madr) & ~3;
    uint32_t back = 256 + 960 * 4;        /* skip the last 256 B (may be in flight), then 960 frames = 20 ms */
    off = (off + ra_msize - back) % ra_msize;
    const uint8_t *ring = UNCACHEABLE(ra_madr);
    uint32_t L = 0, R = 0;
    for (int i = 0; i < 960; i++)
    {
        const uint8_t *p = ring + off;
        int16_t l, r;
        if (ra_endian == 1) { l = (int16_t)(p[0] << 8 | p[1]); r = (int16_t)(p[2] << 8 | p[3]); }
        else { l = (int16_t)(p[1] << 8 | p[0]); r = (int16_t)(p[3] << 8 | p[2]); }
        uint32_t al = l < 0 ? -(int)l : l, ar = r < 0 ? -(int)r : r;
        if (al > L) L = al;
        if (ar > R) R = ar;
        off += 4; if (off >= ra_msize) off = 0;
    }
    *pl = L; *pr = R;
    return 1;
}

static void ra_meter_bar(int ch, int db, int hold_db, int clip_lit)
{
    int y = RA_M_Y + ch * (RA_M_H + RA_M_GAP);
    int len = db >= 48 ? 0 : (48 - db) * RA_M_PX;      /* 0 .. RA_M_W px */
    int g = MIN(len, 36 * RA_M_PX), yl = MIN(len, 45 * RA_M_PX);   /* green to -12 dB, yellow to -3 dB, red above */
    if (g) bmp_fill(COLOR_GREEN1, RA_M_X, y, g, RA_M_H);
    if (yl > g) bmp_fill(COLOR_YELLOW, RA_M_X + g, y, yl - g, RA_M_H);
    if (len > yl) bmp_fill(COLOR_RED, RA_M_X + yl, y, len - yl, RA_M_H);
    if (len < RA_M_W) bmp_fill(COLOR_GRAY(20), RA_M_X + len, y, RA_M_W - len, RA_M_H);
    if (hold_db < 48)
    {
        int hx = RA_M_X + (48 - hold_db) * RA_M_PX - 3;
        if (hx < RA_M_X) hx = RA_M_X;
        bmp_fill(COLOR_WHITE, hx, y, 3, RA_M_H);
    }
    bmp_fill(clip_lit ? COLOR_RED : COLOR_GRAY(20), RA_M_X + RA_M_W + 4, y, RA_M_CLIP_W, RA_M_H);
}

static void ra_meter_task(void *unused)
{
    int hold[2] = { 49, 49 }, hold_ms[2] = { 0, 0 }, clip_ms[2] = { 0, 0 }, clip_on[2] = { 0, 0 }, drawn = 0;
    uint32_t last_clipn[2] = { ra_fclip_n[0], ra_fclip_n[1] };
    rr_meter_layout();
    ra_m_updates = ra_m_bad = 0; ra_m_clip[0] = ra_m_clip[1] = ra_m_maxpk[0] = ra_m_maxpk[1] = 0;
    ra_m_ref0 = r_refresh_count; ra_m_refus0 = r_refresh_us_max; ra_m_ximr0 = r_ximr_us_max;
    r_refresh_us_max = r_ximr_us_max = 0;   /* v3.19: the clip log's maxima are for this clip (were since power-on) */
    while (!ra_meter_stop)
    {
        msleep(125);
        if (ra_meter_stop) break;
        if (gui_menu_shown()) { drawn = 0; continue; }
        uint32_t pk[2];
        if (!ra_meter_read(&pk[0], &pk[1])) continue;
        int now = get_ms_clock();
        if (!drawn)
        {
            bmp_fill(COLOR_BLACK, RA_M_X - 4, RA_M_Y - 1, RA_M_W + RA_M_CLIP_W + 12, 2 * RA_M_H + RA_M_GAP + 2);
            drawn = 1;
        }
        uint32_t fp[2] = { ra_fpk[0], ra_fpk[1] };      /* every sample since the last update (ra_task, <= 0.5 s late) */
        ra_fpk[0] = ra_fpk[1] = 0;
        for (int c = 0; c < 2; c++)
        {
            int db = ra_db_of(pk[c]);                     /* bar: live 20 ms */
            uint32_t eff = MAX(pk[c], fp[c]);             /* hold / peak / clip: nothing missed */
            int edb = ra_db_of(eff);
            uint32_t cn = ra_fclip_n[c];
            int new_clip = cn != last_clipn[c] || pk[c] >= 32767;
            last_clipn[c] = cn;
            if (eff > ra_m_maxpk[c]) ra_m_maxpk[c] = eff;
            if (clip_on[c] && now - clip_ms[c] >= 2000) clip_on[c] = 0;
            if (new_clip) { if (!clip_on[c]) ra_m_clip[c]++; clip_on[c] = 1; clip_ms[c] = now; }   /* flags, not time 0: robust to clock wrap */
            if (edb <= hold[c] || now - hold_ms[c] > 1500) { hold[c] = edb; hold_ms[c] = now; }
            ra_meter_bar(c, db, hold[c], clip_on[c]);
        }
        ra_m_updates++;
    }
    if (drawn && !gui_menu_shown())
        bmp_fill(COLOR_EMPTY, RA_M_X - 4, RA_M_Y - 1, RA_M_W + RA_M_CLIP_W + 12, 2 * RA_M_H + RA_M_GAP + 2);
    ra_meter_alive = 0;
}

static void ra_meter_start(uint32_t madr, uint32_t msize)
{
    ra_meter_stop = 0;
    if (!rr_meter || !rr_active || ra_meter_alive) return;    /* REC-button clips only (timed tests: no overlay) */
    ra_madr = madr; ra_msize = msize;
    ra_meter_alive = 1;
    task_create("ra_meter", 0x1f, 0x1000, ra_meter_task, 0);
}

static void ra_meter_end(void)
{
    if (!ra_meter_alive) return;
    ra_meter_stop = 1;
    for (int t = 0; t < 1000 && ra_meter_alive; t += 10) msleep(10);
    rt_printf("meters: %d updates (%d bad write pointer), peak L/R -%d/-%d dBFS, clip events L/R %d/%d (full-scale samples %d/%d); "
              "screen refreshes %d, refresh max %d us, Ximr max %d us\n",
              (int)ra_m_updates, (int)ra_m_bad, ra_db_of(ra_m_maxpk[0]), ra_db_of(ra_m_maxpk[1]),
              (int)ra_m_clip[0], (int)ra_m_clip[1], (int)ra_fclip_n[0], (int)ra_fclip_n[1], (int)(r_refresh_count - ra_m_ref0), (int)r_refresh_us_max, (int)r_ximr_us_max);
}

/* writer side: one prepared block, if any; returns bytes written, < 0 on error */
static int ra_write_one(FILE *f)
{
    int n = ra_ready[ra_widx];
    if (!n) return 0;
    int r = FIO_WriteFile(f, ra_buf + ra_widx * RA_BLK, n);
    if (r != n) return r ? r : -1;
    ra_ready[ra_widx] = 0;
    ra_widx = (ra_widx + 1) % RA_NBUF;
    ra_part_count++;
    ra_bytes_written += n;
    return n;
}

/* start Canon's audio (before the video capture). 0 = running, else why not */
static int ra_start(void)
{
    ra_on = ra_started = ra_start_cb = ra_stop_cb = ra_err_cb = ra_stop_req = ra_task_done = 0;
    ra_qhead = ra_qtail = ra_qover = 0; ra_widx = 0; ra_count = ra_samples = ra_lost = ra_bytes_written = 0;
    ra_part_count = 0; ra_skip = 0xFFFFFFFF; ra_skip_d = 0; ra_skip_logged = 0;
    ra_fill_idx = 0; ra_fill_n = 0;
    ra_fpk[0] = ra_fpk[1] = 0; ra_fclip_n[0] = ra_fclip_n[1] = 0;
    first_t = 0;                        /* ra_task waits for this clip's first frame, not the last clip's */
    for (int i = 0; i < RA_NBUF; i++) ra_ready[i] = 0;
    if (!ra_buf) return 1;
    if (ra_stuck) { rt_printf("audio: off until power-cycle (Canon didn't confirm the last audio stop), no audio\n"); return 7; }
    ra_sync = ra_sync_code();
    if (ra_sync < 0) { rt_printf("audio: no sync code for %d/%d fps, no audio\n", mlv_fps_nom, mlv_fps_den); return 2; }
    uint32_t madr = AprocCtrl_GetMovieAdr(), msize = AprocCtrl_GetMovieSize();
    if (!madr || !msize) { rt_printf("audio: Canon's audio is off (Sound recording disabled?), no audio\n"); return 3; }
    if (ACTRL_IsActiveState(0x11, 0)) { rt_printf("audio: Canon audio busy (playback), no audio\n"); return 4; }
    int rc = SoundDev_SetAudioInit(1, 0, ra_sync, 1);
    if (rc) { rt_printf("audio: SetAudioInit = %d, no audio\n", rc); return 5; }
    ra_endian = AprocCtrl_GetRecEndian();
    memset(ra_p, 0, sizeof(ra_p));
    ra_p[0] = 48000; ra_p[1] = 16; ra_p[2] = 2; ra_p[5] = 1; ra_p[8] = ra_sync;
    ra_p[9] = (int)ra_cb_start; ra_p[10] = (int)ra_cb_rec; ra_p[11] = (int)ra_cb_stop; ra_p[13] = (int)ra_cb_err;
    ra_p[15] = (int)ra_cb_pause;
    rc = SoundDev_SetRecParam(ra_p);
    if (!rc) rc = SoundDev_SetMovieStart(2) ? 100 : 0;
    if (rc) { rt_printf("audio: SetRecParam/SetMovieStart failed (%d), no audio\n", rc); SoundDev_SetAudioEnd(4); return 6; }
    ra_started = 1;
    for (int t = 0; t < 1000 && !ra_start_cb; t += 10) msleep(10);
    SoundDev_SetInStart();
    ra_t_in = rt_us();
    ra_task_alive = 1;
    task_create("ra_task", 0x1d, 0x1000, ra_task, 0);
    ra_on = 1;
    rt_printf("audio: on, sync %d, endian %d, ring %08x+%x, StartCBR %d\n", ra_sync, (int)ra_endian, (int)madr, (int)msize, ra_start_cb);
    ra_meter_start(madr, msize);
    return 0;
}

/* stop Canon's audio and let ra_task finish preparing; the writer still has to write the rest */
static void ra_stop(void)
{
    if (!ra_started) return;
    ra_meter_end();                     /* v19.1: before Canon's audio stops */
    SoundDev_SetMovieStop(3);
    for (int t = 0; t < 3000 && !ra_stop_cb; t += 10) msleep(10);
    ra_stop_req = 1;
    for (int t = 0; t < 5000 && ra_on && !ra_task_done; t += 10) msleep(10);
    if (ra_stop_cb) SoundDev_SetAudioEnd(4);
    else { ra_stuck = 1; rt_printf("audio: no stop confirmation from Canon: audio left on; power-cycle before the next clip\n"); }
    if (ra_skip_logged) rt_printf("audio: first frame %d us after audio start, %d bytes skipped\n", ra_skip_d, (int)(((uint32_t)(ra_skip_d > 0 ? ra_skip_d : 0) * 48ULL / 1000) * 4));
    if (ra_task_alive) rt_printf("audio: ra_task still running after stop (audio blocks kept allocated)\n");
    rt_printf("audio: %d blocks, %d.%03d s, %d chunks lost (queue %d), err CBR %d\n", (int)ra_count,
              (int)(ra_samples / 48000), (int)(ra_samples % 48000 / 48), (int)ra_lost, (int)ra_qover, ra_err_cb);
    ra_started = 0;
}

static volatile int w_stop, w_done, w_err;
static volatile uint64_t w_bytes;      /* > 4 GB in a 40 s run */
static int w_part, w_n;
static uint64_t w_us_sum;               /* all writes (wl[] keeps only the first RT_MAXW for the log) */
static uint32_t w_us_min, w_us_max;
static uint32_t w_part_frames;
static FILE *w_file;
static char w_name[32];
static uint32_t w_fsize;
struct rt_wrec { uint32_t t_ms, us, bytes; };
static struct rt_wrec *wl;
static uint32_t rt_t0;

static void rt_part_name(char *out, int run, int part)
{
    if (rr_active && c_mlv)             /* v18: REC-button clip, mlv_lite-style names at the card root */
    { if (part) snprintf(out, 32, "%s.M%02d", rr_base, part - 1); else snprintf(out, 32, "%s.MLV", rr_base); return; }
    if (c_mlv) { if (part) snprintf(out, 32, "ML/RT%02d.M%02d", run, part - 1); else snprintf(out, 32, "ML/RT%02d.MLV", run); }
    else if (part) snprintf(out, 32, "ML/RT%02d.B%02d", run, part);
    else snprintf(out, 32, "ML/RT%02d.BIN", run);
}

/* v18: clip name M<day>-<hhmm> (8.3, like mlv_lite); a second clip in the same minute gets A..Z for the dash */
static void rr_pick_name(void)
{
    struct tm now;
    memset(&now, 0, sizeof(now));
    LoadCalendarFromRTC(&now);
    static const char sep[] = "-ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    for (int i = 0; sep[i]; i++)
    {
        char n[24];
        /* no %c: Canon's vsnprintf (the one ML uses) doesn't support it; v18.1 named a clip "M29------------" */
        snprintf(rr_base, sizeof(rr_base), "M%02d-%02d%02d", now.tm_mday % 100, now.tm_hour % 100, now.tm_min % 100);
        rr_base[3] = sep[i];
        snprintf(n, sizeof(n), "%s.MLV", rr_base);
        if (!is_file(n)) return;
    }
}

/* v18: stop before the card is full: free space at the start minus what's written, the buffer still to
 * be written and 64 MB spare. A write that runs out of space would leave a cut-off block at the file end. */
static uint64_t c_free0;
static int rt_card_low(void)
{
    uint64_t reserve = (uint64_t)nch * kslots * slot_bytes + (64 << 20) + (uint64_t)(w_part + 2) * RT_HDR_BYTES;
    return c_free0 && w_bytes + reserve > c_free0;
}

/* v4.8 pre-record: shift the kept frames' VIDF frame numbers / timestamps (and the NULL block's) to start at 0.
 * Chunk memory is uncached (rt_alloc_chunks), so these CPU writes need no cache clean before the card write. */
static void rt_pre_renum(uint32_t base, int n)
{
    for (int s = 0; s < n; s++)
    {
        uint32_t slot = base + s * slot_bytes;
        struct rt_vidf v;
        memcpy(&v, (void *)slot, sizeof(v));
        if (memcmp(v.type, "VIDF", 4)) continue;
        v.frame -= w_fn0; v.ts -= w_ts0;
        memcpy((void *)slot, &v, sizeof(v));
        if (slot_null)
        {
            struct rt_blk b;
            memcpy(&b, (void *)(slot + RT_VIDF_PRE + frame_bytes), sizeof(b));
            b.ts -= w_ts0;
            memcpy((void *)(slot + RT_VIDF_PRE + frame_bytes), &b, sizeof(b));
        }
    }
}

static void rt_writer(void *unused)
{
    int wi = 0, pre_wait = rr_pre;
    for (;;)
    {
        if (rr_pre)                             /* v4.8: armed (pre-record): nothing is written until the trigger */
        {
            if (w_stop) break;
            take_semaphore(rt_wsem, 50);
            continue;
        }
        if (pre_wait) { RT_DMB(); wi = w_wi0; pre_wait = 0; }
        if (ra_on && ra_ready[ra_widx])        /* v19: prepared audio block first (small, keeps the A/V order) */
        {
            int r = ra_write_one(w_file);
            if (r < 0) { w_err = r; break; }
            w_fsize += r; w_bytes += r;
            continue;
        }
        if (ch[wi].state == CH_FULL)
        {
            uint32_t bytes = ch[wi].n * slot_bytes;
            if (w_fsize + bytes > RT_SPLIT)
            {
                if (c_mlv) rt_mlv_close(w_file, w_part, w_part_frames);
                else FIO_CloseFile(w_file);
                ra_part_count = 0;
                rt_part_name(w_name, rt_run_id, ++w_part);
                w_file = FIO_CreateFile(w_name);
                w_fsize = 0; w_part_frames = 0;
                if (!w_file) { w_err = -2; break; }
                if (c_mlv)
                {
                    rt_mlv_build_hdr(w_part, 0);
                    if (FIO_WriteFile(w_file, mlv_hdr, RT_HDR_BYTES) != RT_HDR_BYTES) { w_err = -3; break; }
                    w_fsize = RT_HDR_BYTES;
                }
            }
            uint32_t t = rt_us();
            if (w_renum) rt_pre_renum(ch[wi].base, ch[wi].n);   /* v4.8 */
            int r = FIO_WriteFile(w_file, (void *)ch[wi].base, bytes);
            t = rt_us() - t;
            if (w_n < RT_MAXW) { wl[w_n].t_ms = (rt_us() - rt_t0) / 1000; wl[w_n].us = t; wl[w_n].bytes = bytes; }
            w_n++;
            w_us_sum += t; if (t < w_us_min) w_us_min = t; if (t > w_us_max) w_us_max = t;
            if (r != (int)bytes) { w_err = r ? r : -1; break; }
            w_fsize += bytes;
            w_bytes += bytes;
            w_part_frames += ch[wi].n;
            ch[wi].n = 0;
            ch[wi].state = CH_FREE;
            wi = (wi + 1) % nch;
            continue;
        }
        if (w_stop) break;
        take_semaphore(rt_wsem, 50);
    }
    w_done = 1;
}

/* ---- v4.25 lossless: compressor task (raw chunks -> CRX VIDF blocks in staging buffers) + its writer ----
 * Frame record in a staging buffer (all offsets 64-aligned, staging bases 4 KiB-aligned):
 *   VIDF header (32) + frameSpace 32 | CRXV header 192: 'CRXV', version 1, n entries, main header size, encode us,
 *   3 x 0, sizes[32] | CMP1 main header (padded to 64) | entries (mdat header + tile/plane chunks), each padded to 64.
 * The CR3 sample = the entries concatenated at their real sizes. A staging buffer is closed with a NULL block to a
 * 4 KiB multiple, so every card write stays 4 KiB-aligned in the file (RT_HDR_BYTES note). */
extern int crx_rec_begin(void);
extern uint32_t *crx_rec_encode(uint32_t w, uint32_t h, uint32_t bpp, uint32_t addr, uint32_t *us);
extern int crx_rec_start(uint32_t w, uint32_t h, uint32_t bpp, uint32_t addr, uint32_t line);   /* v4.28 */
extern uint32_t *crx_rec_wait(uint32_t *us);
extern int crx_rec_parts(uint32_t *hd, uint32_t *ha, uint32_t *hs, uint32_t *n, uint32_t **ea, uint32_t **es);
extern uint32_t crx_rec_free(uint32_t *hd);
extern uint32_t crx_rec_free_q(uint32_t *hd);   /* v4.48 */
extern uint32_t *crx_rec_wait_ms(uint32_t *us, int ms);   /* v4.49 */
extern int crx_rec_copy(uint32_t dst, uint32_t src, uint32_t len);
extern int crx_rec_copy_n(int n, const uint32_t *dst, const uint32_t *src, const uint32_t *len, int maxpar);   /* v4.30 */
extern int crx_rec_hpc_channels(void);
extern volatile uint32_t crx_cs_calls, crx_cs_retry, crx_cs_max_us, crx_cs_slp_us, crx_cs_ch0;   /* v5.30 HFR copy diagnostics */
extern void crx_cs_reset(void);
extern void crx_rec_end(void);
#define RT_XSB_BYTES (16 * 1024 * 1024)
#define RT_XSB_MAX   12                 /* v4.26: was 3; the raw ring is now only RT_XRAW chunks, the rest is staging */
#define RT_XRAW      3                  /* v4.26: raw chunks for a lossless clip (compressor keeps up: peak 1 at 23.98p) */
#define AL64(x) (((x) + 63) & ~63u)
enum { SB_FREE = 0, SB_FULL };
struct rt_sb { struct memSuite *suite; uint32_t base, len, nfr; volatile int state; };
static struct rt_sb xsb[RT_XSB_MAX];
static int nsb;
static struct semaphore *rt_xsem;
static volatile int x_stop, x_done;
static uint32_t x_last_cp, x_last_fr;   /* v4.29 */
static int c_xpar, c_xch;               /* v4.30: HPCopy copies in flight, XDMAC channel count */
static uint32_t x_cp_lost;
/* v4.31 split copy-out (Direct source only: there the m2m EDMAC is otherwise idle during a clip). The camera's
 * HPCopy pool has only 2 XDMAC channels (v4.30), so the second engine is the EDMAC: task rt_xcp copies the first
 * xe_f64/64 of each frame's bytes (4 KiB rows) while the compressor HPCopies the rest; the share follows whichever
 * finished later. Any EDMAC error or timeout redoes its part with HPCopy and turns the split off for the clip. */
#define XE_MAX 34
static struct semaphore *xe_go, *xe_done;
static volatile int xe_n, xe_err, xe_quit, xe_alive;
static uint32_t xe_d[XE_MAX], xe_s[XE_MAX], xe_r[XE_MAX];
static volatile uint32_t xe_us;
static int c_xsplit, xe_f64, x_split_ok = 1;   /* x_split_ok: host harness A/B switch (RR_XSPLIT=0) */
/* v4.48 pipelined copy-out (Lossless copy-out = Pipelined, Direct source): frame N's output stays held while frame
 * N+1 encodes, and N is HPCopied out meanwhile, so a frame costs max(encode, copy) instead of their sum (12-bit 4K
 * 29.97p: ~12 + ~13 ms > 33.4 ms with overhead). algsmgr's output buffers are a ring (algsmgrEncSetBuffer
 * e02f4a02): a second encode gets the next addresses. Rules kept from the CRX tests: no StartEncode while a free is
 * being processed (each free waits for its callback first), and no free while an encode runs (N-1 is freed right
 * after N finished, before N+1 may start). The free during a clip never empties the list, so Canon's encoder buffer
 * resource stays allocated (no per-frame release/re-request). No EDMAC split with it. */
static int c_xpipe, x_pipe_ok = 0;             /* v4.50: off on the camera (harness: RR_XPIPE=1). Camera 2026-11-10: froze
                                                 * at 12-bit 4K 29.97p (any overlap with the encode does there), no gain
                                                 * elsewhere, so the menu choice is gone; the code stays for reference. */
static uint32_t x_pipe_frees, x_pipe_fmax, x_pipe_addr_moves, x_pipe_a0;
/* v4.49: algsmgr's per-plane output buffer only rewinds when no handle is held (camera 2026-11-10: each frame lands
 * right after the previous one, and with one frame always held the encode after ~24 MB per plane was queued for
 * space that never came: 21-27 frames, then -10). So the pipeline drains: before the bytes since the last empty
 * ring (largest plane per frame) plus two frames' worth pass x_ring_cap, that frame is freed before the next start
 * (the pre-v4.48 path: buffers released, ring rewinds). Backstop: an encode not back within X_RING_WAIT_MS while a
 * frame is held is taken as queued for space: free the held frame, take the late encode and discard it (it started
 * late, may be torn), and lower x_ring_cap for the rest of the clip. */
#define X_RING_CAP_KB   18432           /* 18 MB: camera ran out at ~23-24 MB per plane (10-bit 4K) */
#define X_RING_WAIT_MS  60              /* encode p99 15 ms on the camera */
static uint32_t x_ring_bytes, x_ring_cap, x_drains, x_ring_full, x_ring_disc, x_ring_max;
static uint32_t xe_fail, xe_frames, xe_sum_e, xe_sum_h;
static int rt_copy(uint32_t src, uint32_t src_pitch, uint32_t dst, uint32_t row_bytes, uint32_t rows, uint32_t *dma_us);
static void rt_fail(void);
/* v4.32 breadcrumbs (v4.31 froze in the first frames of a 12-bit 29.97p Direct clip): the compressor appends one
 * line per step of the first XB_N frames of each clip to ML/LOGS/CRXBC.TXT and closes the file each time, so after a
 * battery pull the last line says how far it got (no line for frame 0 = the encode itself never came back). */
#define XB_N 3
static int x_bc;
static void rt_bc(const char *fmt, ...)
{
    char b[400];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/CRXBC.TXT");
    if (f) { FIO_WriteFile(f, b, MIN(n, (int)sizeof(b) - 1)); FIO_CloseFile(f); }
}
static volatile int x_stage, xe_busy;      /* v4.32b: where the compressor / EDMAC task are (status-task breadcrumbs) */
static void rt_xcp_task(void *unused)
{
    while (!xe_quit)
    {
        if (take_semaphore(xe_go, 100)) continue;
        if (xe_quit) break;
        uint32_t t0 = (uint32_t)get_us_clock(), us = 0;
        int err = 0; xe_busy = 1;
        for (int i = 0; i < xe_n && !err; i++) if (rt_copy(xe_s[i], 4096, xe_d[i], 4096, xe_r[i], &us)) err = 1;
        if (err) rt_fail();                     /* ports reset, session ended; the compressor stops using the split */
        xe_us = (uint32_t)get_us_clock() - t0; xe_err = err; xe_busy = 0;
        give_semaphore(xe_done);
    }
    xe_alive = 0;
}
static uint32_t x_frames, x_enc_max, x_cp_max, x_free_max, x_wait_ms, x_big, x_hdr0[4], x_max_used;
static uint64_t x_bytes, x_enc_sum, x_cp_sum;
/* v4.26 pre-record with lossless: while armed the compressor keeps the newest ~rr_pre_want frames in FULL staging
 * buffers (rt_x_pre_trim); at the trigger (capture task: rr_pre_go_crx) it hands the writer the oldest kept buffer
 * (w_xs0, x_go), and the writer renumbers frames from the first one it writes (rt_x_renum). */
static volatile int x_go, w_xs0, w_fn0_set;
static volatile uint32_t x_trig_fn, x_trig_ts, x_written, x_kb, w_pre_cnt;
static int rr_pre_want;
/* v4.28 direct source: the capture task starts the encoder on MEM1 right after the frame-end IRQ (x_dstate 1), the
 * compressor waits for the result, stages it and frees it (x_dstate 0). A frame arriving while the encoder is still
 * busy is dropped. Direct+verify: about once a second the same frame is also EDMAC-copied into ch[0] and written as
 * a 'RAWV' block (v5.29; 'RAWC' before, MLV's capture-info type) (an uncompressed VIDF under another name) for the PC to compare with the decoded CRX frame. */
static int c_crxd;
static volatile int x_dstate;
static volatile uint32_t x_dfn, x_dts, x_dbusy, x_vn, x_vnext;
#define RT_XVERIFY_EVERY 30
/* v4.29 early start (see rt_direct_tick) */
#define X_LEAD_US 5500                  /* v4.30: was 4000; v4.29 camera starts ran ~1.5 ms after the plan (-2.5 ms) */
#define X_LAT_US  4500                  /* start latency the deadline allows for (v4.28 camera: up to ~5.3 ms seen) */
/* v4.46: the lead must stay below the encoder's read time, or the encoder overtakes the sensor and reads the previous
 * frame's rows. FHD MEM1 (2304x1290) encodes in ~4.2-4.5 ms against a 14 ms readout: with the 5.5 ms lead ~44% of
 * 12/14-bit frames had 1-48 rows (around row 1110-1185) identical to the previous frame (riz 2026-11-09,
 * rowstale.py). No overtaking needs lead (minus the ~0.8 ms from the bottom row to the IRQ) <= encode time. FHD uses
 * X_LEAD_FHD_US: still before the IRQ (a frame counts as recorded only if its encode started before its IRQ; lead 0
 * dropped 12-27% in the harness) and ~2.5 ms under the encode time. 4K keeps X_LEAD_US (encode 10-14 ms). */
#define X_LEAD_FHD_US 2500
/* v5.29 HFR (period < 12 ms, 2304x786): encode ~2.4-3.7 ms (scaled from FHD), so lead <= encode - ~0.9 ms; the next
 * frame's top row is overwritten one vertical blank after the IRQ (ROM: 1210 us at 119.88, 2860 at 100), so the
 * deadline is IRQ + blank - X_LAT_HFR_US. The 4K/FHD rule (IRQ + top-row time - 4.5 ms) ended before the planned
 * start at 119.88: every frame dropped (desk hfr-probe item 8). */
#define X_LEAD_HFR_US 1500
#define X_LAT_HFR_US  900
static uint32_t x_top_hfr;              /* blank (us) used for the HFR deadline; 0 = not an HFR clip */
static uint32_t x_lead = X_LEAD_US;
static volatile int x_plan;
static int x_primed, x_counted;         /* first IRQ of a clip: planning only */
static volatile uint32_t x_plan_t, x_plan_dl, x_cmd_t, x_started_fn, x_late, x_rel_bad;
static volatile int32_t x_drel;         /* start command time - frame-end IRQ, us (negative = before) */
struct x_flog { uint32_t fn; int16_t rel; uint16_t enc, cp, fr, cyc, wt, ring; };   /* 0.1 ms units; ring = KB used (v4.49) */
static struct x_flog *x_log;
/* v5.121: the CRXREC.TSV / HFRCP.TSV text buffer rides at the end of the x_log / x_dg allocation (made at clip start).
 * It was a 64 KB fio_malloc at clip END, when the recorder's buffers still hold shoot_malloc and AllocateMemory is near
 * its 512 KB floor (Global Draw ON in 4K tall: "Memory Error alloc(64K|tmp|dma)", riz 2026-12-19): no allocator. */
#define RT_TSVBUF 16384
static char *x_tsv, *x_dg_tsv;
/* v5.30 HFR copy diagnostics (ML/LOGS/HFRCP.TSV): why is a frame's copy-out slow? One row per recorded frame. Read-only. */
struct x_dg { uint32_t fn, t_us; uint16_t wd, cp, slow, kb, slp; uint8_t calls, retry, ch0, wr; };
static struct x_dg *x_dg;
static uint32_t x_dgn, x_dgmax;
static volatile uint32_t x_dg_t, x_dg_cp, x_dg_kb, x_dg_wr;     /* set by rt_x_put for the frame just copied */
static volatile uint32_t w_wr_in, w_wr_cnt;                     /* the writer is inside FIO_WriteFile / writes started */
static volatile uint32_t x_logn;
#define X_LOGMAX 2400
#define X_LOGMAX_HFR 7200               /* v5.29: 60 s at 119.88 (115 KB, fio_malloc'd like the 2400 one) */
static uint32_t x_logmax, x_logcap;      /* entries used this clip / allocated */

static int x_sbmax = RT_XSB_MAX;        /* v5.29: HFR takes fewer (Canon is recording at the same time) */
#define RT_XSB_HFR 8
static void rt_alloc_staging(void)
{
    nsb = 0;
    for (int i = 0; i < MIN(x_sbmax, RT_XSB_MAX); i++)
    {
        struct memSuite *s = shoot_malloc_suite_contig(RT_XSB_BYTES + 4096);
        if (!s) break;
        uint32_t a = (uint32_t)GetMemoryAddressOfMemoryChunk(GetFirstChunkFromSuite(s));
        xsb[i].suite = s; xsb[i].base = ((uint32_t)UNCACHEABLE(a) + 4095) & ~4095u;
        xsb[i].len = xsb[i].nfr = 0; xsb[i].state = SB_FREE;
        rt_printf("lossless staging %d at %08x\n", i, xsb[i].base);
        nsb++;
    }
}
static void rt_free_staging(void)
{
    for (int i = 0; i < RT_XSB_MAX; i++) if (xsb[i].suite) shoot_free_suite(xsb[i].suite);
    memset(xsb, 0, sizeof(xsb));
    nsb = 0;
}

static void rt_x_close(int si, uint32_t pos, uint32_t nfr)
{
    uint32_t end = (pos + 4095) & ~4095u;
    if (end != pos && end - pos < 16) end += 4096;
    if (end != pos)
    {
        struct rt_blk n = { { 'N', 'U', 'L', 'L' }, end - pos, 0 };
        memcpy((void *)(xsb[si].base + pos), &n, sizeof(n));
    }
    xsb[si].len = end; xsb[si].nfr = nfr;
    RT_DMB();
    xsb[si].state = SB_FULL;
    give_semaphore(rt_wsem);
}

/* v4.26 armed: drop the oldest FULL staging buffers while the rest still holds rr_pre_want frames, and so that the
 * buffer the compressor fills next is free. After the trigger the compressor needs the oldest kept buffer back after
 * ~3 frames, the writer frees it in ~110 ms, and the RT_XRAW raw chunks cover the difference. Writer idle. */
static void rt_x_pre_trim(int si)
{
    for (;;)
    {
        int full = 0, frames = 0, old = -1;
        for (int k = 1; k <= nsb; k++)          /* ring order from the oldest; si (just closed) is the newest */
        {
            int i = (si + k) % nsb;
            if (xsb[i].state != SB_FULL) continue;
            if (old < 0) old = i;
            full++; frames += xsb[i].nfr;
        }
        if (old < 0 || old == si) return;
        if (full <= nsb - (c_crxd ? 2 : 1) && frames - (int)xsb[old].nfr < rr_pre_want) return;   /* v4.29: direct has no raw ring to bridge the first write after the trigger: one more free */
        rr_pre_disc += xsb[old].nfr;
        xsb[old].len = xsb[old].nfr = 0;
        RT_DMB();
        xsb[old].state = SB_FREE;
    }
}

/* v4.26 triggered: the clip starts at the oldest kept buffer (else the one being filled) */
static void rt_x_go(int si)
{
    int st = si;
    for (int k = 1; k < nsb; k++) { int i = (si + k) % nsb; if (xsb[i].state == SB_FULL) { st = i; break; } }
    w_xs0 = st;
    RT_DMB();
    x_go = 1;
    give_semaphore(rt_wsem);
}

/* v4.26 writer, pre-record clip: frame numbers / timestamps from the first frame written; counts the kept frames */
static void rt_x_renum(uint32_t base, uint32_t len)
{
    for (uint32_t o = 0; o + 16 <= len; )
    {
        struct rt_vidf v;
        memcpy(&v, (void *)(base + o), sizeof(v));
        if (v.size < 16) break;
        if (!memcmp(v.type, "VIDF", 4))
        {
            if (!w_fn0_set)
            {
                w_fn0 = v.frame; w_ts0 = v.ts; w_fn0_set = 1;
                rr_pre_kept_ms = x_trig_ts > (uint32_t)v.ts ? (int)((x_trig_ts - (uint32_t)v.ts) / 1000) : 0;
                rr_t0_ms -= rr_pre_kept_ms;     /* on-screen clip time includes the kept part */
            }
            if (v.frame < x_trig_fn) w_pre_cnt++;
            v.frame -= w_fn0; v.ts -= w_ts0;
            memcpy((void *)(base + o), &v, sizeof(v));
        }
        o += v.size;
    }
}

/* one encoded frame (handle hd, VIDF fields in v) into the staging buffers, then free it. 0 = ok, else w_err code.
 * Hands a full staging buffer to the writer and waits for the next one to be free. (v4.28: from rt_crx_task) */
static int rt_x_put(uint32_t *hd, uint32_t us, struct rt_vidf *pv, int *psi, uint32_t *ppos, uint32_t *pnfr, int keep)
{   /* keep (v4.48): the caller frees hd later, also on errors */
    uint32_t ha = 0, hs = 0, n = 0, *ea = 0, *es = 0;
    if (crx_rec_parts(hd, &ha, &hs, &n, &ea, &es) || hs > 128) { if (!keep) crx_rec_free(hd); return -11; }
    if (x_bc < XB_N)                            /* v4.32 */
    {
        char eb[300]; int el = 0;
        for (uint32_t i = 0; i < n && i < 17 && el < 280; i++) if (es[i]) el += snprintf(eb + el, sizeof(eb) - el, " %x+%d", ea[i], es[i]);
        rt_bc("t=%d frame %d: encoded in %d us; header %x+%d; %d entries:%s\n", get_ms_clock(), x_bc, us, ha, hs, n, eb);
    }
    if (keep)                                   /* v4.48: first chunk's address moving = algsmgr's ring in use */
    {
        uint32_t a1 = 0;
        for (uint32_t i = 1; i < n && !a1; i++) if (es[i]) a1 = ea[i];
        if (x_pipe_a0 && a1 != x_pipe_a0) x_pipe_addr_moves++;
        x_pipe_a0 = a1;
    }
    uint32_t need = 64 + 192 + AL64(hs);
    for (uint32_t i = 0; i < n; i++) need += AL64(es[i]);
    if (need + 4096 + 16 > RT_XSB_BYTES) { x_big++; if (!keep) crx_rec_free(hd); return -12; }
    if (*ppos + need + 4096 + 16 > RT_XSB_BYTES)   /* this staging buffer is full: hand it to the writer */
    {
        rt_x_close(*psi, *ppos, *pnfr);
        if (rr_pre) rt_x_pre_trim(*psi);        /* v4.26: armed: keep only the newest frames */
        int closed = *psi;
        *psi = (*psi + 1) % nsb; *ppos = 0; *pnfr = 0;
        uint32_t tw = get_ms_clock();
        x_stage = 2;
        while (xsb[*psi].state != SB_FREE && !w_err)
        {
            /* v4.29: pre-record triggered while the last free buffer was being filled: every buffer is full now and
             * only the writer can free one, so hand it the clip start here (v4.28 harness: deadlock, nothing written) */
            if (!x_go && !rr_pre) rt_x_go(closed);
            take_semaphore(rt_xsem, 50);
        }
        x_wait_ms += get_ms_clock() - tw;
        if (w_err) { if (!keep) crx_rec_free(hd); return w_err; }
    }
    uint32_t b = xsb[*psi].base + *ppos;
    struct rt_vidf v = *pv;
    v.size = need; v.space = 32;
    memcpy((void *)b, &v, sizeof(v));
    uint32_t *xh = (uint32_t *)(b + 64);
    memset(xh, 0, 192);
    xh[0] = 0x56585243; xh[1] = 1; xh[2] = n; xh[3] = hs; xh[4] = us;   /* 'CRXV' */
    for (uint32_t i = 0; i < n; i++) xh[8 + i] = es[i];
    uint32_t o = b + 64 + 192, tc = (uint32_t)get_us_clock();
    uint32_t cd[33], cs[33], cl[33]; int nc = 0;     /* v4.30: one list, copied with up to c_xpar in flight */
    cd[nc] = o; cs[nc] = ha; cl[nc++] = AL64(hs); o += AL64(hs);
    for (uint32_t i = 0; i < n; i++) if (es[i]) { cd[nc] = o; cs[nc] = ea[i]; cl[nc++] = AL64(es[i]); o += AL64(es[i]); }
    int r;
    uint32_t dg_kb = 0; for (int i = 0; i < nc; i++) dg_kb += cl[i];
    uint32_t dg_wr0 = w_wr_in, dg_wc0 = w_wr_cnt;   /* v5.30 */
    crx_cs_reset();
    x_dg_t = rt_us() - rt_t0;
    if (c_xsplit)                               /* v4.31 */
    {
        uint64_t tot = 0; for (int i = 0; i < nc; i++) tot += cl[i];
        uint32_t want = (uint32_t)(tot * (uint32_t)xe_f64 / 64), got = 0, hd[33], hsrc[33], hl[33], th, te = 0;
        int nh = 0; xe_n = 0;
        for (int i = 0; i < nc; i++)
        {
            uint32_t take = 0, off = 0;
            if (got < want && !((cd[i] | cs[i]) & 7))   /* EDMAC rows from 8-byte aligned addresses are exact (v17); encoder chunks are 16-aligned */ take = MIN(cl[i], want - got) & ~4095u;
            while (take - off >= 4096 && xe_n < XE_MAX)
            {
                uint32_t rows = MIN((take - off) >> 12, 2048);
                xe_d[xe_n] = cd[i] + off; xe_s[xe_n] = cs[i] + off; xe_r[xe_n++] = rows; off += rows << 12;
            }
            got += off;
            if (cl[i] > off) { hd[nh] = cd[i] + off; hsrc[nh] = cs[i] + off; hl[nh++] = cl[i] - off; }
        }
        if (xe_n) give_semaphore(xe_go);
        x_stage = 3;
        uint32_t t1 = (uint32_t)get_us_clock();
        r = crx_rec_copy_n(nh, hd, hsrc, hl, 1);
        th = (uint32_t)get_us_clock() - t1;
        x_stage = 4;
        if (xe_n)
        {
            if (take_semaphore(xe_done, 1000)) { c_xsplit = 0; xe_fail++; if (!r) r = -2; }
            else if (xe_err)
            {
                c_xsplit = 0; xe_fail++;
                for (int i = 0; i < xe_n && !r; i++) r = crx_rec_copy(xe_d[i], xe_s[i], xe_r[i] << 12);
            }
            else te = xe_us;
        }
        if (te && th)
        {
            if (te > th + 500 && xe_f64 > 4) xe_f64--;
            else if (th > te + 500 && xe_f64 < 60) xe_f64++;
            xe_sum_e += te; xe_sum_h += th; xe_frames++;
        }
    }
    else r = crx_rec_copy_n(nc, cd, cs, cl, c_xpar);
    if (r == -2) x_cp_lost++;
    tc = (uint32_t)get_us_clock() - tc;
    x_dg_cp = tc; x_dg_kb = dg_kb >> 10;                                    /* v5.30 */
    x_dg_wr = (dg_wr0 & 1) | (w_wr_in << 1) | (w_wr_cnt != dg_wc0 ? 4 : 0);
    if (x_bc < XB_N) { rt_bc("t=%d frame %d: copied (r %d, %d us, EDMAC jobs %d, split %d, fail %d)\n", get_ms_clock(), x_bc, r, tc, c_xsplit ? xe_n : 0, c_xsplit, xe_fail); x_bc++; }
    if (!x_frames && !r) memcpy(x_hdr0, (void *)(b + 64 + 192), 16);   /* CMP1 start (staging copy), logged at the end */
    x_stage = 5;
    uint32_t fu = keep ? 0 : crx_rec_free(hd);
    x_stage = 1;
    x_last_cp = tc; if (!keep) x_last_fr = fu;  /* v4.29 per-frame log (v4.48 pipelined: set by the delayed free) */
    if (r) return -13;
    *ppos += need; (*pnfr)++;
    x_kb += need >> 10;                         /* v4.26: status line rate */
    x_frames++; x_bytes += need - 64 - 192 - AL64(hs);
    x_enc_sum += us; if (us > x_enc_max) x_enc_max = us;
    x_cp_sum += tc; if (tc > x_cp_max) x_cp_max = tc;
    if (fu > x_free_max) x_free_max = fu;
    return 0;
}

/* v5.30: HPCopy speed outside the clip's own traffic. A frame's 9 chunk copies (~112 KB each) between two idle staging
 * buffers, 20 times, then one 1 MB copy: what the copy-out costs when only Canon's own work is running. Run right after
 * Canon's REC ended (Canon still closing its clip) and again 1.5 s later (Canon idle). Compare with the in-clip copy times. */
static void rt_hfr_cp_base(const char *tag)
{
    if (nsb < 2 || !xsb[0].base || !xsb[1].base) return;
    uint32_t d[9], sc[9], l[9];
    for (int i = 0; i < 9; i++) { sc[i] = xsb[0].base + i * 0x40000; d[i] = xsb[1].base + i * 0x40000; l[i] = 112 * 1024; }
    uint32_t sum = 0, mx = 0, mn = 0xFFFFFFFF, over = 0; int bad = 0;
    crx_cs_reset();
    for (int k = 0; k < 20; k++)
    {
        uint32_t t = rt_us();
        if (crx_rec_copy_n(9, d, sc, l, c_xpar)) bad++;
        t = rt_us() - t;
        sum += t; if (t > mx) mx = t; if (t < mn) mn = t; if (t > 8335) over++;
    }
    uint32_t big = rt_us();
    if (crx_rec_copy_n(1, d, sc, (const uint32_t[]){ 1024 * 1024 }, 1)) bad++;
    big = rt_us() - big;
    rt_printf("v5.30 HFR copy baseline (%s): 9 x 112 KB avg %d us (min %d, max %d, %d of 20 over 8.3 ms), %d retries, 1 MB %d us, errors %d, pool free %d\n",
              tag, sum / 20, mn, mx, over, crx_cs_retry, big, bad, crx_cs_ch0);
}

static int nfr;                         /* tentative (defined with the capture state below) */
static volatile int c_done;
static volatile uint32_t x_hfr_disc;    /* v5.29: encodes discarded at an HFR clip's end (their frame-end IRQ never came) */
static inline uint32_t rt_nfr_now(void) { return (uint32_t)*(volatile int *)&nfr; }   /* (rt_crx_task has a local nfr) */
static void rt_crx_task(void *unused)
{
    int ri = 0, si = 0;
    uint32_t pos = 0, nfr = 0;
    uint32_t *held = 0;                         /* v4.48 pipelined: previous frame, copied, not freed yet */
    while (c_crxd)                              /* v4.28 direct source: the capture task started the encode */
    {
        if (w_err) break;
        if (!x_go && !rr_pre) rt_x_go(si);
        if (x_dstate != 1)
        {
            if (x_stop) break;
            take_semaphore(rt_xsem, 50);
            continue;
        }
        uint32_t us = 0;
        uint32_t *hd = held ? crx_rec_wait_ms(&us, X_RING_WAIT_MS) : crx_rec_wait(&us);
        if (!hd && held)                        /* v4.49: queued for ring space (see x_ring_cap): free, discard the late one */
        {
            x_stage = 8;
            uint32_t fu = crx_rec_free_q(held);
            held = 0; x_pipe_frees++;
            if (fu >= 500000) { w_err = -15; break; }
            hd = crx_rec_wait(&us);
            if (!hd) { w_err = -10; break; }
            crx_rec_free(hd);                   /* list empty: buffers released, the ring rewinds */
            x_ring_full++; x_ring_disc++;
            uint32_t kb = x_ring_bytes >> 10;
            if (x_ring_cap > kb * 3 / 4) x_ring_cap = MAX(kb * 3 / 4, 4096);
            x_ring_bytes = 0;
            RT_DMB();
            x_dstate = 0;
            if (x_plan) give_semaphore(rt_fsem);
            continue;
        }
        uint32_t t_wd = rt_us();                /* v5.30: the encode's callback has run */
        if (!hd) { w_err = -10; break; }        /* x_dstate stays 1: no more encodes start */
        if (c_hfr && x_dfn >= rt_nfr_now())     /* v5.29: this frame's IRQ not seen yet (the encode ran ahead of it); v5.33: also with a frame held (pipelined) */
        {
            for (int i = 0; i < 40 && x_dfn >= rt_nfr_now() && !c_done; i++) msleep(1);
            if (x_dfn >= rt_nfr_now() && c_done)   /* the clip ended first (Canon left mode 9 / REC press): never completed */
            {
                if (held) { crx_rec_free_q(held); held = 0; x_pipe_frees++; }   /* v5.33: in encode order, then this one */
                crx_rec_free(hd);
                x_hfr_disc++;
                RT_DMB();
                x_dstate = 0;
                continue;
            }
        }
        if (held)                               /* v4.48: no encode runs now (this one is done, the next not started) */
        {
            x_stage = 6;
            uint32_t fu = crx_rec_free_q(held);
            held = 0; x_pipe_frees++; x_last_fr = fu;
            if (fu > x_pipe_fmax) x_pipe_fmax = fu;
            if (fu > x_free_max) x_free_max = fu;
            if (fu >= 500000) { held = hd; w_err = -15; break; }   /* free callback never came: stop the clip */
        }
        struct rt_vidf v;
        memset(&v, 0, sizeof(v));
        memcpy(v.type, "VIDF", 4); v.ts = x_dts; v.frame = x_dfn;
        v.crop_x = c_x0 & ~7; v.crop_y = c_y0; v.pan_x = c_x0; v.pan_y = c_y0;
        int32_t rel = x_drel;                   /* v4.48: read before the next start can change them */
        uint32_t cmd_t = x_cmd_t;
        uint32_t w0 = x_wait_ms;
        int pipe = c_xpipe;
        if (pipe)                               /* v4.49: drain before the ring can fill (largest plane of this frame) */
        {
            uint32_t ha = 0, hs = 0, n = 0, *ea = 0, *es = 0, mx = 0;
            if (!crx_rec_parts(hd, &ha, &hs, &n, &ea, &es)) for (uint32_t i = 1; i < n; i++) if (es[i] > mx) mx = es[i];
            x_ring_bytes += AL64(mx);
            if (x_ring_bytes > x_ring_max) x_ring_max = x_ring_bytes;
            if ((x_ring_bytes >> 10) + 2 * (AL64(mx) >> 10) > x_ring_cap) pipe = 0;
        }
        uint32_t ring_kb = x_ring_bytes >> 10;
        if (c_xpipe && !pipe) { x_drains++; x_ring_bytes = 0; }   /* this frame is freed in rt_x_put: the ring rewinds */
        if (pipe)                               /* v4.48: the next frame may start encoding while this one is copied */
        {
            RT_DMB();
            x_dstate = 0;
            if (x_plan) give_semaphore(rt_fsem);
        }
        int e = rt_x_put(hd, us, &v, &si, &pos, &nfr, pipe);
        if (pipe) held = hd;                    /* freed after the next frame's encode (also on errors) */
        if (!e && x_dg && x_dgn < x_dgmax)      /* v5.30 */
        {
            struct x_dg *G = &x_dg[x_dgn++];
            G->fn = v.frame; G->t_us = x_dg_t;
            G->wd = MIN((t_wd - cmd_t) / 100, 65535); G->cp = MIN(x_dg_cp / 100, 65535);
            G->slow = MIN(crx_cs_max_us / 100, 65535); G->kb = MIN(x_dg_kb, 65535); G->slp = MIN(crx_cs_slp_us / 100, 65535);
            G->calls = MIN(crx_cs_calls, 255); G->retry = MIN(crx_cs_retry, 255); G->ch0 = MIN(crx_cs_ch0, 255); G->wr = x_dg_wr;
        }
        if (!e && x_log && x_logn < x_logmax)   /* v4.29 per-frame timing (ML/LOGS/CRXREC.TSV) */
        {
            struct x_flog *L = &x_log[x_logn++];
            L->fn = v.frame; L->rel = rel == 0x7FFF ? 0x7FFF : (int16_t)(rel / 100);
            L->enc = MIN(us / 100, 65535); L->cp = MIN(x_last_cp / 100, 65535); L->fr = MIN(x_last_fr / 100, 65535);
            L->cyc = MIN((rt_us() - cmd_t) / 100, 65535); L->wt = MIN((x_wait_ms - w0) * 10, 65535);
            L->ring = MIN(ring_kb, 65535);
        }
        if (!pipe)
        {
            RT_DMB();
            x_dstate = 0;
            if (x_plan) give_semaphore(rt_fsem);    /* v4.29: a planned start may be waiting for the encoder */
        }
        if (e) { w_err = e; break; }
    }
    if (held)                                   /* v4.48: free in encode order; the last free releases the buffers */
    {
        x_stage = 7;
        if (w_err) msleep(60);                  /* let the capture task see w_err: no start during the final free */
        uint32_t *h2 = 0, u2 = 0;
        int lost = w_err == -15 || w_err == -10;    /* algsmgr didn't answer a free / an encode: FreeAll cleans up */
        if (x_dstate == 1 && !lost)             /* an encode was started: let it finish first */
        {
            h2 = crx_rec_wait_ms(&u2, X_RING_WAIT_MS);
            if (!h2)                            /* v4.49: queued for ring space: free the held one, then it runs */
            {
                if (crx_rec_free_q(held) >= 500000) lost = 1;
                held = 0;
                if (!lost) h2 = crx_rec_wait(&u2);
                if (h2) { crx_rec_free(h2); h2 = 0; x_dstate = 0; }
                lost = 1;                       /* both handled */
            }
        }
        if (!lost)
        {
            if (h2) { crx_rec_free_q(held); crx_rec_free(h2); }
            else crx_rec_free(held);
        }
        held = 0;
        if (x_dstate == 1 && !h2 && !w_err) w_err = -10;
    }

    for (;;)
    {
        if (c_crxd) break;
        if (w_err) break;
        if (!x_go && !rr_pre) rt_x_go(si);     /* v4.26: pre-record triggered */
        if (ch[ri].state != CH_FULL)
        {
            if (x_stop) break;
            take_semaphore(rt_xsem, 50);
            continue;
        }
        for (int s = 0; s < ch[ri].n && !w_err; s++)
        {
            uint32_t slot = ch[ri].base + s * slot_bytes, us = 0;
            uint32_t *hd = crx_rec_encode(c_cw, c_ch, c_bpp, slot + slot_pre, &us);
            if (!hd) { w_err = -10; break; }
            struct rt_vidf v;
            memcpy(&v, (void *)slot, sizeof(v));       /* frame number / timestamp / crop from the capture's VIDF */
            int e = rt_x_put(hd, us, &v, &si, &pos, &nfr, 0);
            if (e) { w_err = e; break; }
        }
        int used = 0;
        for (int i = 0; i < nch; i++) if (ch[i].state != CH_FREE) used += ch[i].n;
        if ((uint32_t)used > x_max_used) x_max_used = used;
        ch[ri].n = 0;
        RT_DMB();
        ch[ri].state = CH_FREE;                         /* the raw slots can take new frames */
        ri = (ri + 1) % nch;
    }
    if (pos) rt_x_close(si, pos, nfr);      /* also after an encoder error: the frames already compressed are valid */
    x_done = 1;
    give_semaphore(rt_wsem);
}

/* new part file when the next write would pass RT_SPLIT. 0 = ok, else w_err code */
static int rt_x_part_check(uint32_t bytes)
{
    if (w_fsize + bytes <= RT_SPLIT) return 0;
    rt_mlv_close(w_file, w_part, w_part_frames);
    ra_part_count = 0;
    rt_part_name(w_name, rt_run_id, ++w_part);
    w_file = FIO_CreateFile(w_name);
    w_fsize = 0; w_part_frames = 0;
    if (!w_file) return -2;
    rt_mlv_build_hdr(w_part, 0);
    if (FIO_WriteFile(w_file, mlv_hdr, RT_HDR_BYTES) != RT_HDR_BYTES) return -3;
    w_fsize = RT_HDR_BYTES;
    return 0;
}

static void rt_writer_crx(void *unused)
{
    int wi = 0, started = 0;
    for (;;)
    {
        if (!x_go)                              /* v4.26: armed pre-record: nothing is written until the trigger */
        {
            if (w_stop && x_done) break;
            take_semaphore(rt_wsem, 50);
            continue;
        }
        if (!started) { RT_DMB(); wi = w_xs0; started = 1; }
        if (ra_on && ra_ready[ra_widx])        /* v4.26: audio as in rt_writer (prepared block first) */
        {
            int r = ra_write_one(w_file);
            if (r < 0) { w_err = r; break; }
            w_fsize += r; w_bytes += r;
            continue;
        }
        if (c_crxd == 2 && nch && ch[0].state == CH_FULL && (!w_renum || w_fn0_set))   /* v4.28 verify frame (RAWV block, whole slot); v4.29: renumbered clips only after the first VIDF set the base */
        {
            int e = rt_x_part_check(slot_bytes);
            if (e) { w_err = e; break; }
            if (w_renum) { struct rt_vidf v; memcpy(&v, (void *)ch[0].base, sizeof(v)); v.frame -= w_fn0; v.ts -= w_ts0; memcpy((void *)ch[0].base, &v, sizeof(v)); }
            int r = FIO_WriteFile(w_file, (void *)ch[0].base, slot_bytes);
            if (r != (int)slot_bytes) { w_err = r ? r : -1; break; }
            w_fsize += slot_bytes; w_bytes += slot_bytes;
            ch[0].n = 0;
            RT_DMB();
            ch[0].state = CH_FREE;
            continue;
        }
        if (xsb[wi].state == SB_FULL)
        {
            uint32_t bytes = xsb[wi].len;
            int e = rt_x_part_check(bytes);
            if (e) { w_err = e; break; }
            if (w_renum) rt_x_renum(xsb[wi].base, bytes);   /* v4.26 */
            uint32_t t = rt_us();
            w_wr_cnt++; w_wr_in = 1;                /* v5.30 */
            int r = FIO_WriteFile(w_file, (void *)xsb[wi].base, bytes);
            w_wr_in = 0;
            t = rt_us() - t;
            if (w_n < RT_MAXW) { wl[w_n].t_ms = (rt_us() - rt_t0) / 1000; wl[w_n].us = t; wl[w_n].bytes = bytes; }
            w_n++;
            w_us_sum += t; if (t < w_us_min) w_us_min = t; if (t > w_us_max) w_us_max = t;
            if (r != (int)bytes) { w_err = r ? r : -1; break; }
            w_fsize += bytes; w_bytes += bytes;
            w_part_frames += xsb[wi].nfr;
            x_written += xsb[wi].nfr;
            RT_DMB();
            xsb[wi].state = SB_FREE;
            give_semaphore(rt_xsem);
            wi = (wi + 1) % nsb;
            continue;
        }
        if (w_stop && x_done) break;
        take_semaphore(rt_wsem, 50);
    }
    w_done = 1;
    give_semaphore(rt_xsem);
}

/* ---- capture ---- */
struct rt_frame { uint32_t t_us; uint16_t dma_us; uint8_t lat; uint8_t flags; };   /* lat: 0.1 ms, 255 = >= 25.5 ms */
struct rt_tl { uint16_t t_ms4; uint16_t frames; uint16_t drops; uint16_t used; uint32_t mb_written; };
static struct rt_frame *fl;
static struct rt_tl *tl;

static int c_mode, c_dur_s;
static uint32_t c_src, c_est;
static int nfr, frames, drops, dups, missed, late, tears, topchg, botchg, ntl, irq_timeouts;
static int cur, next_fill, first_drop_ms, c_abort;
static uint32_t next_tl, max_used, dmax, dsum, last_rec_bot, t_last_ev;   /* first_t: declared above (v19) */
static volatile int c_done;
static struct semaphore *rt_csem;

static void rt_timeline(uint32_t now)
{
    if (!first_t || now - first_t < next_tl || ntl >= RT_MAXTL) return;
    int used = 0;
    for (int i = 0; i < nch; i++) if (ch[i].state != CH_FREE) used += ch[i].n;
    tl[ntl].t_ms4 = (now - first_t) / 4000; tl[ntl].frames = frames; tl[ntl].drops = drops;
    tl[ntl].used = used; tl[ntl].mb_written = (uint32_t)(w_bytes >> 20); ntl++;
    next_tl += 250000;
}

/* ---- v20: LV silent pictures -> one DNG per kept frame ----
 * Slot = 4096-byte DNG header + frame (pack unit in ML order: 16-bit LE words, MSB-first bits). DNG wants the bits
 * MSB-first in byte order, so the writer swaps the bytes of every 16-bit word in place (cached reads after a line
 * invalidate, uncached writes: no dirty lines can land on later EDMAC data), then writes header + frame in one
 * 4 KiB-aligned write. 64 sampled words per frame are checked against the swap of their old value. */
#define SP_HDR       4096
#define SP_SWAP_BLK  16384
#define SP_NCHK      64
#define SP_MAXREC    400
#define SP_SLOW_US   40000              /* v3.10 survey limit; v3.11: mid-frame copies tolerate the 0x3Axxxxxx chunks (~31-39 ms), so only
                                         * pathological ones are dropped; v3.10 camera: 0x49-0x4D 23-26.5 ms, 0x7A-0x7E 30.7-38.9 ms */
static int sp_nfast;
static char sp_dir[16];
static uint8_t *sp_hdr;                 /* SP_HDR, malloc'd per session (cached; copied into the slot) */
static struct tm sp_tm;                 /* RTC at the press */
static volatile uint32_t sp_press_us;   /* rt_us() at the press (key handler) */
static int sp_run_mode, sp_ring_n, sp_ring_max, sp_trig_cap;
static volatile uint32_t sp_swap_us_sum, sp_swap_us_max, sp_wr_us_sum, sp_wr_us_max, sp_chk_bad, sp_torn;
struct sp_rec { uint32_t seq, t_us, swap_us, wr_us; int fl, chunk; };
static struct sp_rec *sp_recs;          /* per written DNG (main task logs them; the writer never calls rt_printf) */

static inline uint32_t sp_sw16(uint32_t v)
{
#ifndef RT_HOST
    uint32_t r;
    asm ("rev16 %0, %1" : "=r" (r) : "r" (v));
    return r;
#else
    return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
#endif
}
static int sp_pick_dir(void);

/* invalidate L1 D-cache lines of [p, p+n) (DCIMVAC; same as zebra.c lv_dcache_invalidate, camera-proven) */
static void sp_dcache_inval(uint32_t p, uint32_t n)
{
#ifndef RT_HOST
    uint32_t ctr;
    asm volatile ("mrc p15, 0, %0, c0, c0, 1" : "=r" (ctr));
    uint32_t line = 4 << ((ctr >> 16) & 0xF);
    if (line < 16) line = 16;
    asm volatile ("dsb sy");
    for (uint32_t a = p & ~(line - 1); a < p + n; a += line)
        asm volatile ("mcr p15, 0, %0, c7, c6, 1" : : "r" (a));
    asm volatile ("dsb sy");
#endif
}

/* swap the bytes of every 16-bit word of [unc, unc+n) in place; returns self-check mismatches */
static uint32_t sp_swap(uint32_t unc, uint32_t n)
{
    uint32_t step = (n / SP_NCHK) & ~3u, orig[SP_NCHK];
    for (int j = 0; j < SP_NCHK; j++) orig[j] = MEM(unc + j * step);
    uint32_t cac = unc & ~RT_UNC;
    for (uint32_t off = 0; off < n; off += SP_SWAP_BLK)
    {
        uint32_t len = MIN(SP_SWAP_BLK, n - off);
        sp_dcache_inval(cac + off, len);
        const uint32_t *s = (const uint32_t *)(cac + off);
        uint32_t *d = (uint32_t *)(unc + off);
        for (uint32_t i = 0; i < len / 4; i++) d[i] = sp_sw16(s[i]);
    }
    RT_DMB();
    uint32_t bad = 0;
    for (int j = 0; j < SP_NCHK; j++) if (MEM(unc + j * step) != sp_sw16(orig[j])) bad++;
    return bad;
}

/* ---- minimal DNG 1.4 header (little-endian TIFF, one raw CFA IFD, strip at SP_HDR) ---- */
struct sp_tag { uint16_t tag, type; uint32_t count; const void *data; uint32_t v; };
#define SP_MAXTAG 32
static struct sp_tag *sp_tags;          /* v5.119 (Canon heap): SP_MAXTAG entries malloc'd at the first DNG header, was 512 B bss */
static int sp_ntag;
static void sp_add(uint16_t tag, uint16_t type, uint32_t count, const void *data, uint32_t v)
{
    if (sp_ntag >= SP_MAXTAG) return;
    struct sp_tag *t = &sp_tags[sp_ntag++];
    t->tag = tag; t->type = type; t->count = count; t->data = data; t->v = v;
}
static int sp_type_size(int type) { return type == 3 ? 2 : type == 4 ? 4 : type == 5 || type == 10 ? 8 : 1; }

/* returns the header length (<= SP_HDR) or -1 */
static int sp_dng_header(uint8_t *h, const char *desc, const char *dt)
{
    static const int32_t cm[18] = { 6446, 10000, -366, 10000, -864, 10000, -4436, 10000, 12204, 10000, 2513, 10000,
                                    -952, 10000, 2496, 10000, 6348, 10000 };   /* Adobe EOS R D65 (as the MLV RAWI) */
    static const uint16_t cfa_dim[2] = { 2, 2 };
    static const uint8_t cfa[4] = { 0, 1, 1, 2 }, dngv[4] = { 1, 4, 0, 0 };
    uint32_t obl = 0, obt = 0;
    if (m1_w == 2304 && m1_h == 1290) { obl = RT_OB_LEFT; obt = RT_OB_TOP; }
    if (rt_m1_4k(m1_w, m1_h)) { obl = 144; obt = 46; }
    uint32_t ax = c_x0 < obl ? obl - c_x0 : 0, ay = c_y0 < obt ? obt - c_y0 : 0;
    uint32_t area[4] = { ay, ax, c_ch, c_cw }, corg[2] = { 0, 0 }, csz[2] = { c_cw - ax, c_ch - ay };
    int lsh = 14 - c_bpp;
    uint32_t black = (RT_BLACK14 + (lsh ? 1 << (lsh - 1) : 0)) >> lsh, white = RT_WHITE14 >> lsh;
    if (!sp_tags) sp_tags = malloc(SP_MAXTAG * sizeof(struct sp_tag));
    if (!sp_tags) return -1;
    sp_ntag = 0;
    sp_add(0x00FE, 4, 1, 0, 0);                          /* NewSubFileType: main image */
    sp_add(0x0100, 4, 1, 0, c_cw);
    sp_add(0x0101, 4, 1, 0, c_ch);
    sp_add(0x0102, 3, 1, 0, c_bpp);
    sp_add(0x0103, 3, 1, 0, 1);                          /* uncompressed */
    sp_add(0x0106, 3, 1, 0, 32803);                      /* CFA */
    sp_add(0x010E, 2, strlen(desc) + 1, desc, 0);
    sp_add(0x010F, 2, 6, "Canon", 0);
    sp_add(0x0110, 2, 12, "Canon EOS R", 0);
    sp_add(0x0111, 4, 1, 0, SP_HDR);                     /* StripOffsets */
    sp_add(0x0112, 3, 1, 0, 1);
    sp_add(0x0115, 3, 1, 0, 1);
    sp_add(0x0116, 4, 1, 0, c_ch);
    sp_add(0x0117, 4, 1, 0, frame_bytes);
    sp_add(0x011C, 3, 1, 0, 1);
    sp_add(0x0131, 2, 30, "Magic Lantern LV silent (riz)", 0);
    sp_add(0x0132, 2, 20, dt, 0);
    sp_add(0x828D, 3, 2, cfa_dim, 0);
    sp_add(0x828E, 1, 4, cfa, 0);                        /* RGGB */
    sp_add(0xC612, 1, 4, dngv, 0);
    sp_add(0xC614, 2, 12, "Canon EOS R", 0);
    sp_add(0xC61A, 4, 1, 0, black);
    sp_add(0xC61D, 4, 1, 0, white);
    sp_add(0xC61F, 4, 2, corg, 0);
    sp_add(0xC620, 4, 2, csz, 0);
    sp_add(0xC621, 10, 9, cm, 0);
    sp_add(0xC65A, 3, 1, 0, 21);                         /* D65 */
    sp_add(0xC68D, 4, 4, area, 0);                       /* ActiveArea: top, left, bottom, right */
    memset(h, 0, SP_HDR);
    h[0] = 'I'; h[1] = 'I'; h[2] = 42; h[4] = 8;
    uint32_t ifd = 8, x = ifd + 2 + sp_ntag * 12 + 4;    /* x: extra data */
    h[ifd] = sp_ntag; h[ifd + 1] = sp_ntag >> 8;
    for (int i = 0; i < sp_ntag; i++)
    {
        struct sp_tag *t = &sp_tags[i];
        uint8_t *e = h + ifd + 2 + i * 12;
        uint32_t sz = t->count * sp_type_size(t->type);
        memcpy(e, &t->tag, 2); memcpy(e + 2, &t->type, 2); memcpy(e + 4, &t->count, 4);
        if (!t->data) { if (t->type == 3) { uint16_t s = t->v; memcpy(e + 8, &s, 2); } else memcpy(e + 8, &t->v, 4); }
        else if (sz <= 4) memcpy(e + 8, t->data, sz);
        else
        {
            if (x + sz > SP_HDR) return -1;
            memcpy(h + x, t->data, sz); memcpy(e + 8, &x, 4);
            x = (x + sz + 1) & ~1u;
        }
    }
    return x;
}

/* writer: oldest kept frame first (chunks are a ring in pre-capture mode, so not in index order) */
static int sp_write_dng(int k)
{
    struct rt_chunk *c = &ch[k];
    char name[40], desc[96], dt[24];
    if (!sp_dir[0] && sp_pick_dir()) { sp_dir[0] = 0; return -5; }
    int32_t ms = (int32_t)(c->t_us - sp_press_us) / 1000;
    snprintf(name, sizeof(name), "%s/F%04d.DNG", sp_dir, sp_saved);
    snprintf(desc, sizeof(desc), "LV silent picture F%04d, %s%d ms from the press, %d-bit%s", sp_saved, ms < 0 ? "-" : "+",
             ms < 0 ? -ms : ms, c_bpp, (c->fl & F_TORN) ? ", may be torn" : "");
    snprintf(dt, sizeof(dt), "%04d:%02d:%02d %02d:%02d:%02d", sp_tm.tm_year + 1900, sp_tm.tm_mon + 1, sp_tm.tm_mday,
             sp_tm.tm_hour, sp_tm.tm_min, sp_tm.tm_sec);
    if (sp_dng_header(sp_hdr, desc, dt) < 0) return -4;
    memcpy((void *)c->base, sp_hdr, SP_HDR);
    uint32_t t0 = rt_us();
    uint32_t bad = sp_swap(c->base + SP_HDR, frame_bytes);
    uint32_t t1 = rt_us();
    FILE *f = FIO_CreateFile(name);
    if (!f) return -2;
    int r = FIO_WriteFile(f, (void *)c->base, SP_HDR + frame_bytes);
    FIO_CloseFile(f);
    uint32_t t2 = rt_us();
    if (r != (int)(SP_HDR + frame_bytes)) return r < 0 ? r : -1;
    sp_chk_bad += bad;
    if (c->fl & F_TORN) sp_torn++;
    sp_swap_us_sum += t1 - t0; if (t1 - t0 > sp_swap_us_max) sp_swap_us_max = t1 - t0;
    sp_wr_us_sum += t2 - t1; if (t2 - t1 > sp_wr_us_max) sp_wr_us_max = t2 - t1;
    if (sp_recs && sp_saved < SP_MAXREC)
    {
        struct sp_rec *q = &sp_recs[sp_saved];
        q->seq = c->seq; q->t_us = c->t_us; q->swap_us = t1 - t0; q->wr_us = t2 - t1; q->fl = c->fl | (bad ? 0x100 : 0); q->chunk = k;
    }
    w_bytes += SP_HDR + frame_bytes; w_n++; w_us_sum += t2 - t1;
    if (t2 - t1 < w_us_min) w_us_min = t2 - t1;
    if (t2 - t1 > w_us_max) w_us_max = t2 - t1;
    sp_saved++;
    return 0;
}

static void sp_writer(void *unused)
{
    for (;;)
    {
        int k = -1;
        uint32_t best = 0xFFFFFFFF;
        for (int i = 0; i < nch; i++) if (ch[i].state == CH_FULL && ch[i].seq < best) { best = ch[i].seq; k = i; }
        if (k >= 0 && sp_ready && !w_stop) k = -1;     /* v3.8: no swap/card writes while frames are copied: the
                                                         * 4K camera test showed copies 31 -> 43 ms with them */
        if (k >= 0)
        {
            int r = sp_write_dng(k);
            if (r) { w_err = r; break; }
            ch[k].state = CH_FREE;
            continue;
        }
        if (w_stop) break;
        take_semaphore(rt_wsem, 50);
    }
    w_done = 1;
}

/* burst folder S<day><hh><mm> at the card root, A..Z appended on a clash (8.3) */
static int sp_pick_dir(void)
{
    struct tm now;
    memset(&now, 0, sizeof(now));
    LoadCalendarFromRTC(&now);
    static const char sfx[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    for (int i = 0; sfx[i]; i++)
    {
        snprintf(sp_dir, sizeof(sp_dir), "S%02d%02d%02d ", now.tm_mday % 100, now.tm_hour % 100, now.tm_min % 100);
        sp_dir[7] = sfx[i];
        if (!i) sp_dir[7] = 0;
        if (!is_dir(sp_dir)) { FIO_CreateDirectory(sp_dir); return is_dir(sp_dir) ? 0 : -1; }
    }
    return -1;
}

/* same sampling as rt_probe, on a copied frame (full-frame copy: same pitch as MEM1) */
#define SP_NPROBE 64                    /* v3.9: camera tears were as narrow as 31 rows */
static uint32_t sp_midtear;
static uint32_t sp_rowhash(uint32_t base, uint32_t row)
{
    uint32_t h = 0x811C9DC5;
    for (int s = 1; s <= 3; s++)
    {
        const volatile uint32_t *p = (const volatile uint32_t *)(base + row * pitch + ((pitch * s / 4) & ~3));
        for (int i = 0; i < 4; i++) h = (h ^ p[i]) * 0x01000193;
    }
    return h;
}

/* one LV frame event in a silent-picture session (capture task) */
static int sp_frame(uint32_t td, uint32_t lat_us, int flags, uint32_t top_ref, uint32_t bot_ref)
{
    if (!first_t) { first_t = td; next_tl = 0; }
    uint32_t us = 0;
    sp_check_tick_end();
    int trig = sp_trig;
    if (trig && !sp_trig_cap)           /* press: the ring frames become kept frames */
    {
        sp_trig_cap = 1;
        r_refresh_hold = 1;             /* v3.9: no display refresh until capture ends */
        sp_ref0 = r_refresh_count;
        for (int i = 0; i < nch; i++) if (ch[i].state == CH_RING) { ch[i].state = CH_FULL; sp_pre_kept++; sp_kept++; }
        sp_ring_n = 0;
        give_semaphore(rt_wsem);
    }
    int want = trig || (sp_run_mode == 2 && !sp_trig_cap);
    if (!want) goto out;
    if (frames && bot_ref == last_rec_bot) { flags |= F_DUP; dups++; goto out; }
    int k = -1;
    for (int i = 0; i < nch; i++) if (ch[i].state == CH_FREE) { k = i; break; }
    if (!trig && (k < 0 || sp_ring_n >= sp_ring_max))     /* ring full: reuse the oldest ring frame */
    {
        int o = -1;
        uint32_t best = 0xFFFFFFFF;
        for (int i = 0; i < nch; i++) if (ch[i].state == CH_RING && ch[i].seq < best) { best = ch[i].seq; o = i; }
        if (o >= 0) { k = o; sp_ring_n--; }
    }
    if (k < 0)
    {
        flags |= F_DROP; drops++;
        if (first_drop_ms < 0) first_drop_ms = (td - first_t) / 1000;
        if (trig) sp_end = 1;           /* v3.8: memory full: stop and start writing (no writes during capture) */
        goto out;
    }
    ch[k].state = CH_FILL;
    uint32_t top0 = rt_probe(r_top);
    if (top0 != top_ref) { flags |= F_TEAR; tears++; }
    /* v20: 32 rows between the probes, hashed in MEM1 just before the copy and in the copy after it: a copy that fell
     * behind the next frame mid-way (only the top/bottom probes are checked otherwise) shows as a mismatch */
    uint32_t ph[SP_NPROBE], prow[SP_NPROBE], dst = ch[k].base + slot_pre;
    for (int j = 0; j < SP_NPROBE; j++)
    {
        prow[j] = r_top + 1 + (uint32_t)j * (r_bot - r_top - 2) / (SP_NPROBE - 1);
        ph[j] = rt_probe(prow[j]);
    }
    if (rt_copy(c_src, pitch, dst, c_rb, c_ch, &us))
    {
        rt_printf("!! EDMAC timeout at frame %d, stopping\n", nfr);
        ch[k].state = CH_FREE;
        rt_fail();
        return -1;
    }
    if (rt_probe(r_top) != top0) { flags |= F_TOPCHG; topchg++; }
    if (rt_probe(r_bot) != bot_ref) { flags |= F_BOTCHG; botchg++; }
    {
        int mb = 0;
        for (int j = 0; j < SP_NPROBE; j++) if (sp_rowhash(dst, prow[j]) != ph[j]) mb++;
        /* rows below the bottom probe may still be written at the frame event: compare them with MEM1 after the
         * copy instead (the next frame reaches them only ~30 ms after the event) */
        uint32_t h1 = c_ch - 1;
        for (int j = 0; j < 6 && r_bot + 1 < h1; j++)
        {
            uint32_t row = r_bot + 1 + (uint32_t)j * (h1 - r_bot - 1) / 5;
            if (sp_rowhash(dst, row) != rt_probe(row)) mb++;
        }
        if (mb) { flags |= F_MIDTEAR; sp_midtear++; }
    }
    frames++; dsum += us; if (us > dmax) dmax = us;
    last_rec_bot = bot_ref;
    ch[k].seq = nfr; ch[k].t_us = td; ch[k].fl = flags;
    if (trig) { sp_kept++; ch[k].state = CH_FULL; give_semaphore(rt_wsem); }
    else { ch[k].state = CH_RING; sp_ring_n++; }
out:
    if (sp_rel && sp_kept) { sp_trig = 0; sp_end = 1; }  /* released: done once something is kept */
    if (flags & F_LATE) late++;
    if (nfr < rt_maxfr)
    {
        fl[nfr].t_us = td - first_t; fl[nfr].dma_us = MIN(us, 65535);
        fl[nfr].lat = MIN(lat_us / 100, 255); fl[nfr].flags = flags;
    }
    nfr++;
    int used = 0;
    for (int i = 0; i < nch; i++) if (ch[i].state != CH_FREE && ch[i].state != CH_SKIP) used++;
    if ((uint32_t)used > max_used) max_used = used;
    return 0;
}

/* ---- v3.11: mid-frame copy ----
 * v3.8-v3.10 camera: copies started at the frame-end IRQ had ~1.8 ms head start on the next frame, and EDMAC stalls
 * of a few ms mid-copy let the sensor overtake it (tears in 40% of frames, 25-37 ms copies). Now the copy of frame
 * n+1 starts ~SP_MID_OFS after that frame begins: the sensor is then ~1250 rows ahead (a copy at full EDMAC speed,
 * ~8 us/row, can't catch it before the end) and the next frame starts writing only ~15 ms later (a 37 ms copy at
 * 16.7 us/row stays ahead of it). Check: SP_NIH rows hashed by the ISR at frame n+1's end vs the copy, plus the rows
 * below the bottom probe vs MEM1 after the copy. A copy that would start > 1 ms late is skipped (frame dropped). */
#define SP_MID_OFS   18000
#define F_UNVER      128                /* no IRQ hash set for this frame: unverified */
static struct semaphore *sp_tsem;
static uint32_t sp_mid_delay, sp_late, sp_unver, irq_t_of_n;
static int sp_mid_on;
static void sp_mid_wake(int last_expiry, void *p) { give_semaphore(sp_tsem); }

static int sp_frame_mid(uint32_t td_irq, uint32_t lat_us, uint32_t n)
{
    if (!first_t) { first_t = td_irq; next_tl = 0; }
    uint32_t us = 0;
    int flags = 0;
    sp_check_tick_end();
    int trig = sp_trig;
    if (trig && !sp_trig_cap)
    {
        sp_trig_cap = 1;
        r_refresh_hold = 1;
        sp_ref0 = r_refresh_count;
        for (int i = 0; i < nch; i++) if (ch[i].state == CH_RING) { ch[i].state = CH_FULL; sp_pre_kept++; sp_kept++; }
        sp_ring_n = 0;
        give_semaphore(rt_wsem);
    }
    int want = trig || (sp_run_mode == 2 && !sp_trig_cap);
    if (!want) goto out;
    /* too late for SP_MID_OFS into frame n+1 (the last copy ran long): skip it, before touching any chunk */
    uint32_t el = d20(RT_DMA_TIMER(), irq_t_of_n);
    int32_t wait = (int32_t)sp_mid_delay - (int32_t)el;
    if (wait < -1000) { sp_late++; flags |= F_LATE; goto out; }
    int k = -1;
    for (int i = 0; i < nch; i++) if (ch[i].state == CH_FREE) { k = i; break; }
    if (!trig && (k < 0 || sp_ring_n >= sp_ring_max))
    {
        int o = -1;
        uint32_t best = 0xFFFFFFFF;
        for (int i = 0; i < nch; i++) if (ch[i].state == CH_RING && ch[i].seq < best) { best = ch[i].seq; o = i; }
        if (o >= 0) { k = o; sp_ring_n--; }
    }
    if (k < 0)
    {
        flags |= F_DROP; drops++;
        if (first_drop_ms < 0) first_drop_ms = (td_irq - first_t) / 1000;
        if (trig) sp_end = 1;
        goto out;
    }
    /* wait until SP_MID_OFS into frame n+1 */
    if (wait > 300)
    {
        if (SetHPTimerAfterNow(wait, sp_mid_wake, sp_mid_wake, 0) & 1) msleep(MAX(wait / 1000, 1));
        else take_semaphore(sp_tsem, 100);
    }
    uint32_t td = rt_us();
    ch[k].state = CH_FILL;
    uint32_t dst = ch[k].base + slot_pre;
    if (rt_copy(c_src, pitch, dst, c_rb, c_ch, &us))
    {
        rt_printf("!! EDMAC timeout at frame %d, stopping\n", nfr);
        ch[k].state = CH_FREE;
        rt_fail();
        return -1;
    }
    /* verify against the ISR's hashes of frame n+1 (its IRQ comes ~13 ms into a 25 ms copy) */
    {
        for (int i = 0; i < 60 && irq_n < n + 1; i++) msleep(1);
        int mb = 0, set = (n + 1) & 1;
        if (sp_ih_n[set] != n + 1) { flags |= F_UNVER; sp_unver++; }
        else
        {
            uint32_t h[SP_NIH];
            for (int j = 0; j < SP_NIH; j++) h[j] = sp_ih[set][j];
            RT_DMB();
            if (sp_ih_n[set] != n + 1) { flags |= F_UNVER; sp_unver++; }
            else for (int j = 0; j < SP_NIH; j++) if (sp_rowhash(dst, sp_ih_row[j]) != h[j]) mb++;
        }
        uint32_t h1 = c_ch - 1;
        for (int j = 0; j < 6 && r_bot + 1 < h1; j++)
        {
            uint32_t row = r_bot + 1 + (uint32_t)j * (h1 - r_bot - 1) / 5;
            if (sp_rowhash(dst, row) != rt_probe(row)) mb++;
        }
        if (mb) { flags |= F_MIDTEAR; sp_midtear++; }
    }
    frames++; dsum += us; if (us > dmax) dmax = us;
    ch[k].seq = nfr; ch[k].t_us = td; ch[k].fl = flags;
    if (trig) { sp_kept++; ch[k].state = CH_FULL; give_semaphore(rt_wsem); }
    else { ch[k].state = CH_RING; sp_ring_n++; }
out:
    if (sp_rel && sp_kept) { sp_trig = 0; sp_end = 1; }
    if (nfr < rt_maxfr)
    {
        fl[nfr].t_us = td_irq - first_t; fl[nfr].dma_us = MIN(us, 65535);
        fl[nfr].lat = MIN(lat_us / 100, 255); fl[nfr].flags = flags;
    }
    nfr++;
    int used = 0;
    for (int i = 0; i < nch; i++) if (ch[i].state != CH_FREE && ch[i].state != CH_SKIP) used++;
    if ((uint32_t)used > max_used) max_used = used;
    return 0;
}

/* v4.8 pre-record, capture task (owns the chunk states while armed): a chunk was completed; keep at most
 * rr_pre_chunks full ones, freeing the oldest (the full chunks are the ones just before next_fill in ring order) */
static void rr_pre_recycle(void)
{
    int full = 0;
    for (int i = 0; i < nch; i++) full += ch[i].state == CH_FULL;
    for (int k = 0; k < nch && full > rr_pre_chunks; k++)
    {
        int i = (next_fill + k) % nch;
        if (ch[i].state != CH_FULL) continue;
        rr_pre_disc += ch[i].n;
        ch[i].n = 0; ch[i].state = CH_FREE;
        full--;
    }
}

/* v4.8 pre-record trigger (2nd REC press), capture task, before frame nfr (time td) is taken: hand the writer the
 * oldest kept chunk and the frame number / timestamp the clip starts at. No logging here (rt_printf isn't task-safe):
 * rt_task logs rr_pre_kept / rr_pre_kept_ms afterwards. */
static void rr_pre_go(uint32_t td)
{
    int start = cur >= 0 ? (cur + 1) % nch : next_fill, oldest = -1;
    for (int k = 0; k < nch && oldest < 0; k++) if (ch[(start + k) % nch].state == CH_FULL) oldest = (start + k) % nch;
    if (oldest < 0) oldest = cur >= 0 ? cur : next_fill;
    int kept = 0;
    for (int i = 0; i < nch; i++) if (ch[i].state == CH_FULL || i == cur) kept += ch[i].n;
    if (kept && ch[oldest].n)
    {
        struct rt_vidf v;
        memcpy(&v, (void *)ch[oldest].base, sizeof(v));
        w_fn0 = v.frame; w_ts0 = v.ts;
    }
    else { w_fn0 = nfr; w_ts0 = first_t ? td - first_t : 0; kept = 0; }
    rr_pre_kept = kept;
    rr_pre_kept_ms = first_t ? (int)((td - first_t - (uint32_t)w_ts0) / 1000) : 0;
    w_wi0 = oldest;
    w_renum = 1;
    RT_DMB();
    rr_pre = 0;                             /* the writer starts now (at w_wi0) */
    rr_t0_ms = get_ms_clock() - rr_pre_kept_ms;   /* on-screen clip time includes the kept part */
    give_semaphore(rt_wsem);
}

/* v4.26 lossless pre-record trigger (capture task): the compressor picks the start buffer (rt_x_go), the writer the
 * first frame number (rt_x_renum); frames numbered below x_trig_fn are the kept ones */
static void rr_pre_go_crx(uint32_t td)
{
    x_trig_fn = nfr;
    x_trig_ts = first_t ? td - first_t : 0;
    RT_DMB();
    rr_pre = 0;
    rr_t0_ms = get_ms_clock();
    give_semaphore(rt_xsem);
}

/* v4.28 direct source, capture task. v4.29: the encode of frame k+1 is started ~X_LEAD_US BEFORE its frame-end IRQ.
 * v4.28 started it at the IRQ: at 29.97p the crop's top row is overwritten ~2 ms after the IRQ, and Canon's encoder
 * sometimes began reading 2.5-5 ms after StartEncode, so ~1 frame in 6 had its top 40-400 rows from the next frame
 * (riz 2026-11-05, who_tore.py). The encoder reads a frame in 7-14 ms, the sensor writes it in 31.6 ms: started while
 * the sensor finishes the frame, it trails the sensor and still ends after it, so its effective start may fall
 * anywhere in [end - ~6 ms, end + blank]. The capture task plans the start at IRQ k (x_plan_t = IRQ k + period -
 * X_LEAD_US), wakes from an HPTimer or from the compressor freeing the encoder (both give rt_fsem), and starts if the
 * encoder is free before x_plan_dl (IRQ k+1 + top-row time - X_LAT_US); later = the frame is dropped. */

static void rt_direct_tick(void)
{
    if (!x_plan || x_dstate || w_err) return;   /* v4.48: no new start once the clip is stopping on an error */
    uint32_t now = rt_us();
    if ((int32_t)(now - x_plan_t) < 0) return;                 /* early wake-up */
    x_plan = 0;
    if ((int32_t)(now - x_plan_dl) > 0) { x_late++; return; }  /* too late for this frame: dropped at its IRQ */
    x_dfn = nfr;                        /* the frame the sensor is finishing gets this number at its IRQ */
    x_dts = first_t ? x_plan_t + x_lead - first_t : 0;   /* estimate (frame 0: its IRQ becomes the time base) */
    x_drel = 0x7FFF;
    x_dstate = 1;
    RT_DMB();
    x_cmd_t = rt_us();
    if (crx_rec_start(c_cw, c_ch, c_bpp, c_src, pitch * 8 / c_bpp))
    {
        x_dstate = 0; w_err = -14;      /* the capture loop stops on w_err */
        return;
    }
    x_started_fn = nfr + 1;             /* +1: 0 = none */
    give_semaphore(rt_xsem);
}

static int rt_frame_direct(uint32_t td, uint32_t lat_us, int flags, uint32_t top_ref, uint32_t bot_ref)
{
    uint32_t us = 0;
    if (!x_primed)                      /* first IRQ only plans the next frame: no frame number, no time base (so the */
    {                                   /* first recorded frame is #0 at ts 0, and audio is trimmed to it) */
        x_primed = 1;
        first_t = 0;
    }
    else if (frames && bot_ref == last_rec_bot) { flags |= F_DUP; dups++; }
    else
    {
        last_rec_bot = bot_ref;
        if (x_started_fn == (uint32_t)nfr + 1)    /* this frame's encode was started before its end: recorded */
        {
            x_dts = td - first_t;
            x_drel = (int32_t)(x_cmd_t - td);
            if (x_drel > 3000 || x_drel < -20000) x_rel_bad++;
            frames++;
            if (c_crxd == 2 && !rr_pre && nch && (uint32_t)nfr >= x_vnext && ch[0].state == CH_FREE)   /* verify copy */
            {
                uint32_t dst = ch[0].base;
                rt_mlv_slot(dst, nfr, td - first_t);
                memcpy((void *)dst, "RAWV", 4);     /* v5.29: was 'RAWC', which is MLV's raw capture info block */
                if (rt_copy(c_src, pitch, dst + slot_pre, c_rb, c_ch, &us))
                {
                    rt_printf("!! EDMAC timeout at frame %d, stopping\n", nfr);
                    rt_fail();
                    return -1;
                }
                ch[0].n = 1;
                RT_DMB();
                ch[0].state = CH_FULL;
                give_semaphore(rt_wsem);
                x_vn++; x_vnext = nfr + RT_XVERIFY_EVERY;
            }
            dsum += us; if (us > dmax) dmax = us;
        }
        else if (frames || x_plan || x_late)   /* not started (encoder busy until the deadline): lost */
        {
            flags |= F_DROP; drops++; x_dbusy++;
            if (first_drop_ms < 0) first_drop_ms = (td - first_t) / 1000;
        }
    }
    if (!(flags & F_DUP))               /* plan the next frame: start X_LEAD_US before its frame end */
    {
        uint32_t per = sv_irq_med ? sv_irq_med : (c_est ? c_est : 41708);
        uint32_t top = sv_irq_to_top > 300 && sv_irq_to_top < 40000 ? sv_irq_to_top : 1800;
        x_plan_t = td + per - x_lead;
        x_plan_dl = x_top_hfr ? td + per + (x_top_hfr > X_LAT_HFR_US ? x_top_hfr - X_LAT_HFR_US : 0)   /* v5.29 HFR */
                              : td + per + top - X_LAT_US;
        if ((int32_t)(x_plan_dl - x_plan_t) < 0) x_plan_dl = x_plan_t;
        RT_DMB();
        x_plan = 1;
        int32_t wait = (int32_t)(x_plan_t - rt_us());
        if (wait > 50 && wait < 0x70000) { if (SetHPTimerAfterNow(wait, rt_hpt_wake, rt_hpt_wake, 0) & 1) x_rel_bad++; }
        else give_semaphore(rt_fsem);
    }
    if (!x_counted) { x_counted = 1; return 0; }   /* the planning IRQ is not a frame */
    if (flags & F_LATE) late++;
    if (nfr < rt_maxfr)
    {
        fl[nfr].t_us = td - first_t; fl[nfr].dma_us = MIN(us, 65535);
        fl[nfr].lat = MIN(lat_us / 100, 255); fl[nfr].flags = flags;
    }
    nfr++;
    return 0;
}

/* one new frame: dedupe, take a slot, copy, check. td = frame time (rt_us);
 * lat_us = frame event -> now; top_ref/bot_ref = crop rows at the frame event */
static int rt_frame(uint32_t td, uint32_t lat_us, int flags, uint32_t top_ref, uint32_t bot_ref)
{
    if (c_dng) return sp_frame(td, lat_us, flags, top_ref, bot_ref);
    if (!first_t) { first_t = td; next_tl = 0; }
    if (rr_pre && rr_pre_trig) { if (c_crx) rr_pre_go_crx(td); else rr_pre_go(td); }  /* v4.8: 2nd REC press: the clip starts with the kept frames */
    if (c_crxd) return rt_frame_direct(td, lat_us, flags, top_ref, bot_ref);   /* v4.28 */
    uint32_t us = 0;
    if (frames && bot_ref == last_rec_bot)
    {
        flags |= F_DUP; dups++;
    }
    else
    {
        uint32_t dst = 0;
        if (cur < 0 && ch[next_fill].state == CH_FREE) { cur = next_fill; ch[cur].n = 0; ch[cur].state = CH_FILL; }
        if (cur >= 0) dst = ch[cur].base + ch[cur].n * slot_bytes;
        if (!dst)
        {
            flags |= F_DROP; drops++;
            if (first_drop_ms < 0) first_drop_ms = (td - first_t) / 1000;
        }
        else
        {
            uint32_t top0 = rt_probe(r_top);
            if (top0 != top_ref) { flags |= F_TEAR; tears++; }
            if (c_mlv) rt_mlv_slot(dst, nfr, td - first_t);
            if (rt_copy(c_src, pitch, dst + slot_pre, c_rb, c_ch, &us))
            {
                rt_printf("!! EDMAC timeout at frame %d, stopping\n", nfr);
                rt_fail();
                return -1;
            }
            if (rt_probe(r_top) != top0) { flags |= F_TOPCHG; topchg++; }
            if (rt_probe(r_bot) != bot_ref) { flags |= F_BOTCHG; botchg++; }
            frames++; dsum += us; if (us > dmax) dmax = us;
            last_rec_bot = bot_ref;
            if (++ch[cur].n == kslots)
            {
                ch[cur].state = CH_FULL;
                give_semaphore(c_crx ? rt_xsem : rt_wsem);   /* v4.25: lossless: compressor first */
                next_fill = (cur + 1) % nch;
                cur = -1;
                if (rr_pre && !c_crx) rr_pre_recycle();   /* v4.8: armed: keep only the newest rr_pre_chunks (v4.26: lossless keeps compressed frames instead) */
            }
        }
    }
    if (flags & F_LATE) late++;
    if (nfr < rt_maxfr)
    {
        fl[nfr].t_us = td - first_t; fl[nfr].dma_us = MIN(us, 65535);
        fl[nfr].lat = MIN(lat_us / 100, 255); fl[nfr].flags = flags;
    }
    nfr++;
    int used = 0;
    for (int i = 0; i < nch; i++) if (ch[i].state != CH_FREE) used += ch[i].n;
    if ((uint32_t)used > max_used) max_used = used;
    return 0;
}

static void rt_capture_irq(void)
{
    uint32_t n_last, n, t, top, bot;
    rt_drain(rt_fsem);
    rt_irq_snapshot(&n_last, &t, &top, &bot);
    irq_armed = 1;
    int first = 1, to = 0;
    const int tmo = c_hfr ? 20 : 200, tmax = c_hfr ? 50 : 5;   /* v5.29 HFR: look at Canon's state every 20 ms without IRQs */
    for (;;)
    {
        uint32_t now = rt_us();
        if (c_dur_s > 0 && first_t && now - first_t > (uint32_t)c_dur_s * 1000000) break;
        if (c_hfr && (rr_hfr_exit = rr_hfr_tick())) break;  /* v5.29: Canon stopped its HFR REC (rt_task logs it) */
        if (rr_stop) { rt_printf("stop requested (REC button)\n"); break; }
        if (rr_pre && gui_menu_shown()) { rr_pre_cancel = 1; break; }   /* v4.8: ML menu cancels an armed pre-record */
        if (sp_active && sp_end) break;                                     /* v20: silent session ends */
        if (w_err) { rt_printf("writer error %d, stopping\n", w_err); break; }
        if (rt_card_low()) { rt_printf("card nearly full (%d MB written), stopping\n", (uint32_t)(w_bytes >> 20)); rr_full = 1; break; }
        rt_timeline(now);
        if (take_semaphore(rt_fsem, tmo))
        {
            irq_timeouts++;
            if (++to >= tmax) { rt_printf("no frame IRQ for 1 s, stopping\n"); break; }
            continue;
        }
        to = 0;
        if (c_crxd) rt_direct_tick();               /* v4.29: planned encoder start due (timer / encoder freed) */
        if (rt_irq_snapshot(&n, &t, &top, &bot)) continue;
        if (n == n_last) continue;                  /* extra semaphore count for an IRQ already handled */
        if (!first) missed += n - n_last - 1;
        first = 0;
        n_last = n;
        uint32_t lat = d20(RT_DMA_TIMER(), t);
        uint32_t td = rt_us() - lat;
        t_last_ev = td;
        if (sp_mid_on)                  /* v3.11: silent pictures copy frame n+1 mid-frame */
        {
            irq_t_of_n = t;
            if (sp_frame_mid(td, lat, n)) { c_abort = 1; break; }
            continue;
        }
        if (rt_frame(td, lat, 0, top, bot)) { c_abort = 1; break; }
    }
    irq_armed = 0;
}

static void rt_capture_timer(uint32_t est)
{
    uint32_t prevb = rt_probe_stable(r_bot), top_same = rt_probe(r_top), t_prev = 0, t0 = rt_us();
    int after_wake = 0;
    for (;;)
    {
        uint32_t now = rt_us();
        if (c_dur_s > 0 && first_t && now - first_t > (uint32_t)c_dur_s * 1000000) break;
        if (rr_stop) { rt_printf("stop requested (REC button)\n"); break; }
        if (rr_pre && gui_menu_shown()) { rr_pre_cancel = 1; break; }   /* v4.8: ML menu cancels an armed pre-record */
        if (sp_active && sp_end) break;                                     /* v20: silent session ends */
        if (w_err) { rt_printf("writer error %d, stopping\n", w_err); break; }
        if (rt_card_low()) { rt_printf("card nearly full (%d MB written), stopping\n", (uint32_t)(w_bytes >> 20)); rr_full = 1; break; }
        if (now - (t_prev ? t_prev : t0) > 1000000) { rt_printf("no new frame for 1 s, stopping\n"); break; }
        rt_timeline(now);

        /* block until 3 ms before the next frame is due */
        if (t_prev && !after_wake)
        {
            int32_t rem = (int32_t)(t_prev + est - 3000 - now);
            if (rem > 200)
            {
                rt_drain(rt_fsem);
                if (SetHPTimerAfterNow(rem, rt_hpt_wake, rt_hpt_wake, 0) & 1) msleep(MAX(rem / 1000, 1));
                else take_semaphore(rt_fsem, 200);
                after_wake = 1;
                continue;
            }
        }
        /* poll, at most 8 ms at a time, so this high-priority task never spins for long */
        uint32_t spin0 = rt_us(), t_same = spin0;
        int changed = 0, first_poll = 1;
        while (rt_us() - spin0 < 8000)
        {
            uint32_t vb = rt_probe(r_bot), vt = rt_probe(r_top);
            if (vb != prevb) { changed = 1; break; }
            top_same = vt; first_poll = 0; t_same = rt_us();
        }
        if (!changed)
        {
            after_wake = 0;             /* frame not there yet: let others run for ~1 ms, look again */
            rt_drain(rt_fsem);
            if (SetHPTimerAfterNow(1000, rt_hpt_wake, rt_hpt_wake, 0) & 1) msleep(1);
            else take_semaphore(rt_fsem, 20);
            continue;
        }
        prevb = rt_probe_stable(r_bot);
        uint32_t td = rt_us();
        int flags = (after_wake && first_poll) ? F_LATE : 0;
        if (t_prev)
        {
            uint32_t d = td - t_prev, k = (d + est / 2) / est;
            if (k >= 1)
            {
                missed += k - 1;
                int32_t err = (int32_t)(d / k) - (int32_t)est;
                if (err > -(int32_t)est / 10 && err < (int32_t)est / 10) est += err / 8;
            }
        }
        t_prev = td;
        t_last_ev = td;
        after_wake = 0;
        /* latency: since the last poll that still saw the old frame (unknown, 25.5 ms, when late) */
        uint32_t lat = (flags & F_LATE) ? 25500 : td - t_same;
        if (rt_frame(td, lat, flags, (flags & F_LATE) ? rt_probe(r_top) : top_same, prevb)) { c_abort = 1; break; }
        top_same = rt_probe(r_top);
    }
    c_est = est;
}

static void rt_capture_task(void *unused)
{
    if (c_mode == SYNC_IRQ) rt_capture_irq();
    else rt_capture_timer(c_est);
    c_done = 1;
    give_semaphore(rt_csem);
}

static void rt_export(int run);
static void rt_copy_file(const char *src, const char *dst);

static void rt_task(void *unused)
{
    rt_logbuf = malloc(RT_LOGLEN);
    c_hfr = rr_active && rr_hfr_req;    /* v5.29: REC pressed in Canon's HFR standby (handle_rawrec_keys) */
    rt_maxfr = c_hfr ? RT_MAXFR_HFR : RT_MAXFR;
    fl_fio = c_hfr;                     /* v5.29: the bigger per-frame list off Canon's malloc heap */
    x_top_hfr = 0; x_sbmax = RT_XSB_MAX; c_hfr_slot = 0;
    rr_hfr_exit = 0; rr_hfr_rehooks = rr_hfr_reflex = rr_hfr_exit_t = rr_hfr_exit_w18 = rr_hfr_exit_f2 = rr_hfr_exit_m = 0;
    fl = fl_fio ? fio_malloc(sizeof(*fl) * rt_maxfr) : malloc(sizeof(*fl) * rt_maxfr);
    wl = malloc(sizeof(*wl) * RT_MAXW);
    tl = malloc(sizeof(*tl) * RT_MAXTL);
    smp = malloc(sizeof(*smp) * RT_NSMP);
    if (!irq_log) irq_log = malloc(sizeof(*irq_log) * RT_MAXIRQ);
    rt_loglen = 0;
    w_file = 0; w_done = 1; nch = 0; hook_on = 0;
    int lv_raw = 0, mode = -1;
    if (!rt_logbuf || !fl || !wl || !tl || !irq_log || !smp) { NotifyBox(6000, "Record test: out of memory"); goto out; }
    if (!rt_dsem) rt_dsem = create_named_semaphore("rt_dma", SEM_CREATE_LOCKED);
    if (!rt_wsem) rt_wsem = create_named_semaphore("rt_wr", SEM_CREATE_LOCKED);
    if (!rt_fsem) rt_fsem = create_named_semaphore("rt_frm", SEM_CREATE_LOCKED);
    if (!rt_csem) rt_csem = create_named_semaphore("rt_cap", SEM_CREATE_LOCKED);

    if (rt_crop_sel < 0 || rt_crop_sel >= COUNT(rt_crop_wh)) rt_crop_sel = 0;
    /* v5.118 (riz): a RAW video (R) clip records the nearest camera-tested setting for Canon's current size and rate
     * (rr_tested); the saved settings stay as picked */
    int csel = rt_crop_sel, e_chg = 0, e_k4 = -1, e_fc = -1;
    struct rr_set e_set = { rr_res_index(), rr_crx ? 1 : 0, rt_fmt_sel, rr_crx_src };
    if (rr_active && !c_hfr && !sp_active && !tall4k_active())
    {
        e_k4 = rr_cm_class(RR_SMODE(), RR_SLOT(), &e_fc);
        e_chg = rr_eff(e_k4, e_fc, &e_set);
        if (e_chg & 1) csel = rr_res_list[e_set.res];
    }
    int full = csel == RT_CROP_FULL || sp_active || c_hfr;   /* v20: silent pictures take the whole MEM1 frame; v5.29 HFR too */
    const int og = tall4k_active() && tall4k_open_gate() && !sp_active;   /* v5.70 (riz): 4K Open gate 3:2 */
    if (og) { rt_printf("v5.70 open gate: Tall frame, recording the 3840x2560 crop (Resolution %d ignored)\n", rt_crop_sel); full = 0; }
    else if (tall4k_active() && !full)
    {   /* v4.85: a taller 4K frame is always recorded whole (crops of it untested) */
        rt_printf("taller 4K held: Resolution %d ignored, full frame\n", rt_crop_sel);
        full = 1;
    }
    uint32_t crop_w = og ? 3840 : rt_crop_wh[csel][0], crop_h = og ? 2560 : rt_crop_wh[csel][1];   /* full: set from MEM1 below */
    int dur_s = (rr_active || sp_active) ? 0 : rt_dur_s[rt_dur_sel];   /* 0 = until stopped (REC button) */
    for (rt_run_id = 0; rt_run_id < 99; rt_run_id++)
    {
        char n[32], m[32], x[32];
        snprintf(n, sizeof(n), "ML/RT%02d.BIN", rt_run_id); snprintf(m, sizeof(m), "ML/RT%02d.MLV", rt_run_id);
        snprintf(x, sizeof(x), "ML/RT%02d.IDX", rt_run_id);   /* v18: clips write no RTnn.MLV; keep their .IDX apart */
        if (!is_file(n) && !is_file(m) && !is_file(x)) break;
    }
    if (rr_active && rt_fmt_sel == 0) rt_fmt_sel = 1;   /* v18: REC clips are always MLV (BIN = test format) */
    if (rr_active) rr_pick_name();
    rr_full = 0;
    c_free0 = (uint64_t)get_free_space_32k(get_shooting_card()) * 32768;
    c_dng = sp_active ? 1 : 0;          /* v20 */
    c_mlv = rt_fmt_sel != 0 && !c_dng;
    c_bpp = c_dng ? (sp_bits ? 12 : 10) : rt_fmt_bpp[rt_fmt_sel];
    c_fmt = rt_fmt_sel;
    c_crx = rr_crx && c_mlv;            /* v4.25 */
    c_crxd = c_crx ? rr_crx_src : 0;    /* v4.28 */
    if (e_chg && c_mlv)
    {   /* v5.118: nearest tested setting (riz: record it and say so on screen) */
        char t[64];
        c_fmt = e_set.fmt; c_bpp = rt_fmt_bpp[c_fmt]; c_crx = e_set.crx; c_crxd = c_crx ? e_set.src : 0;
        snprintf(t, sizeof(t), "%s%s%s%s%d-bit", (e_chg & 1) ? rr_res_names[e_set.res] : "", (e_chg & 1) ? " " : "",
                 (e_chg & 2) ? (c_crx ? "Lossless " : "uncompressed ") : "", (e_chg & 8) ? "Direct " : "", c_bpp);
        rt_printf("v5.118 tested setting at %s: %s (menu: Resolution %d, %d-bit, Compression %d, source %d; changed %x)\n",
                  rr_cm_name(e_k4, e_fc), t, rt_crop_sel, rt_fmt_bpp[rt_fmt_sel], rr_crx, rr_crx_src, e_chg);
        NotifyBox(4000, "RAW %s: tested setting\n%s", rr_cm_name(e_k4, e_fc), t);   /* <= ~40 chars per line */
    }
    if (c_hfr && c_mlv && (!c_crx || !c_crxd))
    {   /* v5.60: HFR clips are always lossless Direct (raw at 100-120 fps is 216-362 MiB/s): no more refusing the clip
         * ('need Lossless Direct') when the menu holds another choice */
        rt_printf("v5.60 HFR: lossless Direct used (menu: Compression %s, source %d)\n", rr_crx ? "Lossless" : "OFF", rr_crx_src);
        c_crx = 1; c_crxd = 1;
    }
    if (c_hfr && c_crxd == 2) c_crxd = 1;   /* v5.29: no verify frames at 100-120 fps (EDMAC copy in the capture task) */
    if (c_hfr && c_mlv && c_bpp == 14)
    {   /* v5.118: HFR raw (R) offers the tested 12 / 10-bit; a saved 14-bit records 12 */
        rt_printf("v5.118 HFR: 12-bit used (menu: 14-bit, not tested in HFR)\n");
        c_bpp = 12; c_fmt = 2;
    }
    if (tall4k_active() && c_mlv && !c_dng && (c_bpp != 10 || !c_crx || c_crxd != 1))
    {   /* v5.67: 4K tall/wide (R) is its own Movie entry: its clips are always 10-bit lossless Direct (the held frame is
         * 10-bit only; RAW video (R)'s Bit depth / Compression / source no longer apply to it) */
        rt_printf("v5.67 4K tall/wide: 10-bit lossless Direct used (menu: %d-bit, Compression %s, source %d)\n", c_bpp, rr_crx ? "Lossless" : "OFF", rr_crx_src);
        c_bpp = 10; c_crx = 1; c_crxd = 1; c_fmt = 3;
    }
    const int pre_on = rr_active && c_mlv && rr_pre_sel > 0 && rr_pre_sel < COUNT(rr_pre_ms) && !c_hfr;   /* v5.29: no pre-record in HFR */   /* v4.8; v4.26 also lossless */
    if (c_crx) rt_printf("v4.26 lossless (CRX) clip, source %s\n", c_crxd == 2 ? "direct + verify (v4.28)" : c_crxd ? "direct (v4.28)" : "copy");
    rr_pre = 0; rr_pre_trig = 0; rr_pre_cancel = 0; rr_pre_disc = rr_pre_kept = rr_pre_kept_ms = 0;
    w_renum = 0; w_wi0 = 0; w_fn0 = 0; w_ts0 = 0;
    pk_applied = 0;
    if (!rr_active) rr_t0_ms = 0;
    if (RECORDING) rt_printf("!! Canon reports movie recording active at start (H.264 shares the card)\n");
    rt_printf("start v17 record test run %d: crop %dx%d%s, %d s%s%s, sync %s, format %s, t=%d lv=%d shooting_mode=%d movie=%d, card free %d MB, rec " RT_VER "\n", rt_run_id,
              crop_w, crop_h, full ? " (full frame)" : "", dur_s, rr_active ? " (REC button, until stopped)" : "", rt_osd_run ? " (status shown)" : "", rt_sync_name[rt_sync_sel],
              c_dng ? (c_bpp == 10 ? "DNG 10-bit" : "DNG 12-bit") : rt_fmt_name[c_fmt & 3], get_ms_clock(), lv ? 1 : 0, shooting_mode, is_movie_mode() ? 1 : 0,
              get_free_space_32k(get_shooting_card()) / 32);
    if (rr_active) rt_printf("v18 clip %s.MLV, diagnostics %s, recorder " RT_VER "\n", rr_base, rr_diag ? "on" : "off");
    rr_tall_miss = 0;
    if (c_hfr)                          /* v5.29: a line only this build prints */
    {
        rt_printf("v5.29 HFR: %s; armed in standby: mode %d slot %d HD %d, Mem1Path +1c %d alt %dx%d +28 %d; "
                  "%s, source %d, %d-bit%s%s; v5.42 rows %s%s\n", rr_solo_clip ? "RAW ONLY (Canon does not record, ML switches the readout)" : "REC went to Canon",
                  RR_SMODE(), RR_SLOT(), RR_HD(), MEM(RT_PATH + 0x1c), MEM(RT_PATH + 0x20),
                  MEM(RT_PATH + 0x24), MEM(RT_PATH + 0x28), c_crx ? "lossless" : "uncompressed", c_crxd, c_bpp,
                  rr_crx_src == 2 ? " (verify off in HFR)" : "", rr_audio ? ", no audio (Canon HFR has no sound)" : "",
                  rr_rows_sel() >= 19 ? "3x3 3:2" : rr_rows_sel() >= 13 ? "1:1 rows, taller" : rr_rows_sel() == 12 ? "1:1 rows test C" : rr_rows_sel() == 11 ? "1:1 rows test B" : rr_rows_sel() == 10 ? "1:1 rows test A" : rr_rows_sel() == 9 ? "3x3 slow control" : rr_rows_sel() == 8 ? "+40 sensor+records" : rr_rows_sel() == 7 ? "+40 sensor+engine" : rr_rows_sel() == 6 ? "3x3 +40 rows test" : rr_rows_sel() == 5 ? "3x5 timing test" : rr_rows_sel() == 4 ? "3x3 full 1290" : rr_rows_sel() == 3 ? "3x3 1080p" : rr_rows_sel() == 2 ? "3x3 centred" : rr_rows_sel() ? "3x3 top" : "Canon 3 of 5",
                  rr_h33_res < 0 ? " REFUSED (Canon's words not as expected): Canon's 3x5" : rr_h33_on ? " (words patched)" :
                  hfrtall_applied() ? " (taller set applied in standby)" : rr_rows_sel() >= 3 ? " (taller set NOT applied: Canon's 786)" : "");
        c_h33 = rr_h33_on ? rr_h33_on : hfrtall_33();   /* v5.42 HFR rows 3x3 (RAWC); v5.43: or a taller 3x3 set */
        rr_hfr_bc("t=%d " RT_VER " HFR armed: mode %d slot %d HD %d +1c %d +28 %d, %d-bit, source %d, rows %d/%d/%d, tall %d (%d rows, VD %d)\n", get_ms_clock(),
                  RR_SMODE(), RR_SLOT(), RR_HD(), MEM(RT_PATH + 0x1c), MEM(RT_PATH + 0x28), c_bpp, c_crxd, rr_rows_sel(), rr_h33_on, rr_h33_res,
                  hfrtall_applied(), hfrtall_rows(), hfrtall_vd());
        if (!c_crx || !c_crxd)
        {
            rt_printf("v5.29 HFR: needs Compression = Lossless and Lossless source = Direct (raw at 100-120 fps is 216-362 MiB/s)\n");
            snprintf(rt_last, sizeof(rt_last), "need Lossless Direct");
            goto done;
        }
    }
    if (c_dng)
    {
        sp_run_mode = sp_mode == 2 ? 2 : 1;
        sp_ready = 0; sp_kept = sp_saved = sp_pre_kept = 0; sp_ring_n = 0; sp_trig_cap = 0;
        sp_swap_us_sum = sp_swap_us_max = sp_wr_us_sum = sp_wr_us_max = sp_chk_bad = sp_torn = sp_midtear = 0;
        sp_dir[0] = 0;
        rt_printf("v20 silent session (v3.8 keys): %s, %d-bit, arm %s, keep %d before the press%s, lv_movie_select %d\n",
                  sp_run_mode == 2 ? "pre-capture" : "burst", c_bpp, sp_arm_sel ? "always" : "half-press",
                  sp_pre_n[sp_pre_sel & 3], sp_sim ? ", timed test" : "", lv_movie_select);
        if (!sp_hdr) sp_hdr = malloc(SP_HDR);
        if (!sp_recs) sp_recs = malloc(sizeof(*sp_recs) * SP_MAXREC);
        if (!sp_hdr || !sp_recs) { snprintf(rt_last, sizeof(rt_last), "no memory"); goto done; }
    }

    /* HPTimer self-check: one 2 ms timer */
    {
        rt_drain(rt_fsem);
        hpt_fired = 0;
        uint32_t t0 = RT_DMA_TIMER();
        int r = SetHPTimerAfterNow(2000, rt_hpt_chk, rt_hpt_chk, 0);
        int w = (r & 1) ? -1 : take_semaphore(rt_fsem, 100);
        uint32_t d = hpt_fired ? d20(hpt_fired, t0) : 0;
        hpt_ok = !(r & 1) && !w && d >= 1500 && d < 20000;
        rt_printf("HPTimer check: returned %d, %s after %d us -> %s\n", r, w ? "did NOT fire" : "fired", d,
                  hpt_ok ? "ok" : "unusable");
    }

    /* v5.29 HFR: no m2m EDMAC at all (no resource lock, self-test, first copy or raw slot): the Direct source never uses it
     * without verify frames, and Canon records alongside (its own pipeline may want that engine) */
    int st = c_hfr ? 0 : rt_lock();
    if (c_hfr) rt_printf("v5.29 HFR: m2m EDMAC not used (no lock, self-test or raw slot)\n");
    else rt_printf("resource lock: %d (%s)\n", st, st == 0 ? "locked" : st == 0x1F ? "BUSY" : "error");
    if (st) { NotifyBox(6000, "Record test: DMA busy (%d)", st); goto done; }

    call("lv_save_raw", 1);
    lv_raw = 1;
    msleep(500);
    if (c_hfr)                          /* v5.29: the tap is on in standby (as in the v5.28 probe); wait for Canon's REC */
    {
        rr_hfr_wait = 1;
        ra_probe("HFR standby");            /* v5.149 */
        rr_tall_miss = ((rr_rows_sel() >= 3 && rr_rows_sel() <= 4) || rr_rows_sel() >= 13) && !hfrtall_applied();   /* v5.106: end box says so */
        if (rr_solo_clip)               /* v5.103 Raw only: ML does Canon's REC-start mode change itself */
        {
            const char *why = 0;
            hfrsolo_set_log(rr_hfr_bc);     /* v5.104: switch state log in HFRREC.TXT */
            int r = hfrsolo_enter(&why);
            rt_printf("HFR raw only: mode change %s%s (mode %d slot %d HD %d)\n", r ? "REFUSED: " : "posted", r ? why : "",
                      RR_SMODE(), RR_SLOT(), RR_HD());
            rr_hfr_bc("t=%d HFR raw only: switch %s%s\n", get_ms_clock(), r ? "refused: " : "posted", r ? why : "");
            if (r) { snprintf(rt_last, sizeof(rt_last), "HFR: %s", why); goto done; }
        }
        uint32_t t0 = get_ms_clock(), t_in = 0, t_st = t0, lst[6] = { 0xFFFFFFFF, 0, 0, 0, 0, 0 };
        int seen = 0, ok = 0, nlog = 0, why = 0;
        rt_printf("v5.29 HFR: waiting for Canon's REC (mode 9, slot 10/11, +0x1c %d); state changes:\n", RR_HFR_ROWS());
        while (!ok)
        {
            uint32_t now = get_ms_clock();
            if (rr_stop) { why = 1; break; }                    /* REC pressed again (Canon got it too; v5.103 Raw only: ML's) */
            if (gui_menu_shown()) { why = 2; break; }
            if (now - t0 > RR_HFR_WAIT_MS) { why = 3; break; }
            uint32_t v[6] = { RR_SMODE(), RR_SLOT(), MEM(RT_PATH + 0x1c), MEM(RT_PATH + 0x14), MEM(RT_PATH + 0x18),
                              MEM(EDMAC_CBR_TABLE + M1_PORT * 8) };
            int chg = memcmp(v, lst, sizeof(v)) != 0;
            if (chg)
            {
                if (nlog++ < 24)
                    rt_printf("  +%d ms: mode %d slot %d HD %d, +10 %d +14 %d +18 %d +1c %d +20 %d +24 %d +28 %d, port-3 CBR %08x\n",
                              now - t0, v[0], v[1], RR_HD(), MEM(RT_PATH + 0x10), v[3], v[4], v[2], MEM(RT_PATH + 0x20),
                              MEM(RT_PATH + 0x24), MEM(RT_PATH + 0x28), v[5]);
                memcpy(lst, v, sizeof(v));
                t_st = now;
            }
            if (rr_hfr_rec_now())
            {
                if (!seen) { seen = 1; t_in = now; rr_hfr_bc("t=%d HFR switch seen: slot %d +14 %d +18 %d\n", now, v[1], v[3], v[4]); }
                /* settled: unchanged for RR_HFR_SETTLE_MS, and the tap's +0x14 caught up (it lagged 64-221 ms in v5.28) */
                if ((v[3] == RR_HFR_ROWS() || now - t_in > 1000) && now - t_st >= RR_HFR_SETTLE_MS) ok = 1;
            }
            if (!ok) msleep(10);
        }
        rr_hfr_wait = 0;
        c_hfr_slot = RR_SLOT();
        if (!ok)
        {
            rt_printf("v5.29 HFR: %s after %d ms (Canon REC %s)\n", why == 1 ? "REC pressed again" : why == 2 ? "ML menu opened" :
                      "timeout", get_ms_clock() - t0, seen ? "seen, not stable" : "not seen");
            rr_hfr_bc("t=%d HFR not started: why %d seen %d\n", get_ms_clock(), why, seen);
            snprintf(rt_last, sizeof(rt_last), "%s", why == 1 || why == 2 ? "HFR cancelled" : seen ? "Canon HFR unstable" : rr_solo_clip ? "HFR switch not taken" : "no Canon HFR REC");
            goto done;
        }
        rt_printf("v5.29 HFR: Canon REC at slot %d (%s fps), settled %d ms after the switch (%d ms after arming), +0x14 %d%s\n",
                  c_hfr_slot, c_hfr_slot == 10 ? "119.88" : "100", get_ms_clock() - t_in, get_ms_clock() - t0, MEM(RT_PATH + 0x14),
                  MEM(RT_PATH + 0x14) == RR_HFR_ROWS() ? "" : " (still lagging: height from +0x1c)");
        rr_hfr_bc("t=%d HFR settled: slot %d, %d ms after the switch\n", get_ms_clock(), c_hfr_slot, get_ms_clock() - t_in);
        hfrtall_rec_settled();          /* v5.50: taller-HFR screen view, clears the rows under a short cut */
        rt_flush();
    }
    m1_w = MEM(RT_PATH + 0x10); m1_h = MEM(RT_PATH + 0x14);
    if (tall4k_active() && m1_w == (uint32_t)tall4k_wfield() && MEM(RT_PATH + 0x18) == m1_w && MEM(RT_PATH + 0x64 + 8) == 0)
    {
        /* v4.76: with the taller frame held at 10-bit, +0x10 holds the narrowed width field (3040 = 5320 bytes/line
         * at 10-bit), not pixels: v4.75 took 3040 as the width (pitch 3800), the sync survey saw no frame edge and
         * every frame was dropped. The frame is 4256 px. */
        rt_printf("taller 4K held: width field %d -> frame width %d px\n", m1_w, tall4k_width());
        m1_w = tall4k_width();                                   /* v5.03: 4480 when Wide is held */
    }
    /* v17: Mem1Path layout fields, logged before any pack change (4K-mode survey: rt_pack_apply only runs
     * with mode < 0x14 and width source == width, as tested in FHD) */
    rt_printf("M1 path: mode %d, alt %d, width src %dx%d, w/h %dx%d, pack cfg {%d,%d,%d,%d,%d}\n", MEM(RT_PATH),
              MEM(RT_PATH + 0x28), MEM(RT_PATH + 0x18), MEM(RT_PATH + 0x1c), m1_w, m1_h, MEM(RT_PATH + 0x64),
              MEM(RT_PATH + 0x68), MEM(RT_PATH + 0x6C), MEM(RT_PATH + 0x70), MEM(RT_PATH + 0x74));
    if (c_hfr)                          /* v5.29: size from +0x1c (current at once; +0x10/+0x14 lag a switch) */
    {
        m1_h = MEM(RT_PATH + 0x1c);
        rt_printf("v5.29 HFR: slot %d, MEM1 %dx%d (+0x14 %d), at %08x, Canon 14-bit frame %d B (%d B at the 922-row standby), buffer %d B\n",
                  RR_SLOT(), m1_w, m1_h, MEM(RT_PATH + 0x14), MEM(RT_PATH + 0x58), RR_HFR_W * 14 / 8 * RR_HFR_ROWS(),
                  RR_HFR_W * 14 / 8 * RR_HFR_HSTBY, RT_BUFLEN);
        if (m1_w != RR_HFR_W || m1_h != RR_HFR_ROWS() || RR_HFR_W * 14 / 8 * RR_HFR_ROWS() > RT_BUFLEN)
        {
            rt_printf("v5.29 HFR: MEM1 %dx%d is not the 2304x%d HFR frame: not recording\n", m1_w, m1_h, RR_HFR_ROWS());
            snprintf(rt_last, sizeof(rt_last), "HFR: not 2304x%d", (int)RR_HFR_ROWS());
            goto done;
        }
    }
    if ((c_mlv || c_dng) && m1_w && m1_h)
    {
        if (rt_pack_apply(c_bpp, c_crx ? 0 : 1))   /* v4.25: the CRX encoder reads Canon's LSB-first order */
        {
            if (c_hfr) { snprintf(rt_last, sizeof(rt_last), "HFR: pack cfg refused"); goto done; }   /* v5.29: <= 40 chars with "RAW: NOT recorded: " */
            snprintf(rt_last, sizeof(rt_last), "RT%02d: pack cfg unexpected", rt_run_id); NotifyBox(6000, "Record test: %s", rt_last); goto done;
        }
        if (c_hfr) rr_hfr_bc("t=%d HFR pack applied: +18 %d f2 %d f3 %d, mode %d slot %d\n", get_ms_clock(), MEM(RT_PATH + 0x18),
                             MEM(RT_PATH + 0x6C), MEM(RT_PATH + 0x70), RR_SMODE(), RR_SLOT());
    }
    uint32_t a = MEM(RT_PATH + 0x58);
    pitch = m1_w * c_bpp / 8;
    ubuf = RT_BUF | RT_UNC;
    rt_printf("M1 w=%d h=%d addr=%08x pitch=%d (%d-bit)\n", m1_w, m1_h, a, pitch, c_bpp);
    if (!m1_w || !m1_h || pitch * m1_h > RT_BUFLEN || (a & ~RT_UNC) != RT_BUF || m1_h < 64)
    { rt_printf("MEM1 not active or size unexpected, abort\n"); NotifyBox(6000, "Record test: no LV raw"); goto done; }

    if (full) { crop_w = m1_w; crop_h = m1_h & ~1; }   /* v17: the whole width (v16.6 capped it at 4096: 4K mode is 4256) */
    else { crop_w = MIN(crop_w, m1_w) & ~63; crop_h = MIN(crop_h, m1_h) & ~1; }
    uint32_t x0, y0;
    rt_crop_origin(m1_w, m1_h, crop_w, crop_h, &x0, &y0);
    if (og && m1_w == 4256 && m1_h == 2694 && crop_w == 3840 && crop_h == 2560)
    {   /* v5.70: centre on the Tall active area (MEM1 144..4247 x 46..2693 = 4104x2648), not on MEM1 (that centre is
         * 84 px left, in the OB columns' favour): MEM1 (256, 90) = active (112, 44); x on 64 px, y even (Bayer RGGB) */
        x0 = 256; y0 = 90;
    }
    else if (og) rt_printf("v5.70 open gate: MEM1 %dx%d is not the 4256x2694 Tall frame: %dx%d centred on MEM1\n", m1_w, m1_h, crop_w, crop_h);
    if (c_hfr && rr_cut_sel())
    {   /* v5.141: picture only: columns 48..2287 (or 64..2271, width a multiple of 32 like 4K's 4256), rows from the first
         * one below the optical black */
        x0 = rr_cut_sel() == 1 ? RT_OB_LEFT : 64;
        crop_w = rr_cut_sel() == 1 ? RR_HFR_W - RR_HFR_PADR - RT_OB_LEFT : 2208;
        y0 = rr_hfr_obt();
        crop_h = (m1_h - y0) & ~1;
    }
    c_rb = crop_w * c_bpp / 8;
    c_ch = crop_h; c_cw = crop_w; c_x0 = x0; c_y0 = y0;
    c_src = ubuf + y0 * pitch + x0 * c_bpp / 8;
    r_top = y0; r_bot = y0 + crop_h - 1;
    /* v16.6: the frame-end IRQ comes ~1 ms after the 1080 crop's bottom row (1183 of 1290); a probe on the
     * frame's last rows changes too close to (or after) the IRQ for the 1 ms survey and the per-frame checks.
     * Keep the bottom probe >= 106 rows above the frame end (= the proven 1080 crop row); the offline tear
     * check (mlv_check) still covers every row. v17: margin scaled with the frame height (4K mode: 183 rows),
     * since the row time there is unmeasured. */
    uint32_t pm = MAX(107, m1_h * 107 / 1290);
    if (c_hfr) pm = MAX(pm, m1_h / 4);  /* v5.29: 107 rows are only ~0.97 ms at HFR's 9.07 us/row, under the survey's 1 ms sample
                                         * step: ~1 in 7 bottom-row samples came after the IRQ (host) and IRQ sync was refused */
    if (m1_h > pm && r_bot > m1_h - pm) r_bot = MAX(r_top, m1_h - pm);
    if (r_bot != y0 + crop_h - 1) rt_printf("probe rows: top %d, bottom %d (crop bottom %d too close to the frame end)\n",
                                            r_top, r_bot, y0 + crop_h - 1);
    frame_bytes = c_rb * crop_h;
    slot_pre = c_dng ? SP_HDR : c_mlv ? RT_VIDF_PRE : 0;
    slot_bytes = (frame_bytes + slot_pre + 4095) & ~4095;
    slot_null = c_mlv ? slot_bytes - slot_pre - frame_bytes : 0;   /* 0 or >= 16 (frame_bytes is a multiple of 16) */
    kslots = c_dng || c_hfr ? 1 : MAX(1, RT_CHUNK_TGT / slot_bytes);   /* v20: one frame per chunk (ring, DNG per slot); v5.29 HFR: the
                                                                    * direct source needs no raw ring (self-test slot only) */
    rt_printf("crop %dx%d at (%d,%d), %d bytes/frame, slot %d, %d slots/chunk (%d bytes per write)\n",
              crop_w, crop_h, x0, y0, frame_bytes, slot_bytes, kslots, kslots * slot_bytes);
    if (c_mlv) rt_printf("MLV: VIDF %d + frameSpace %d before each frame, NULL block %d after\n", (int)sizeof(struct rt_vidf),
                         RT_VIDF_PRE - (int)sizeof(struct rt_vidf), slot_null);

    /* frame-end IRQ hook + survey */
    rt_hook();
    rt_survey();
    {   /* v5.107 (card t_6215ae9b stage A, read-only): sensor readout of this clip, ROM model vs the survey. Row time =
         * SensorDrive HD x 10 ns (one HD = 2 output rows in 20 ns units; ghidra notes readout-desk.md). The survey times
         * the probe rows r_top..r_bot (1 ms samples, so ~1 ms quantised), scaled here to the crop and to MEM1. */
        uint32_t hd = RR_HD(), span = r_bot > r_top ? r_bot - r_top : 0;
        uint32_t s100 = span ? sv_readout * 100 / span : 0;   /* survey us per row x 100 */
        rt_printf("readout: HD %d = %d.%02d us/row (mode %d slot %d%s); model: crop %d rows %d us, MEM1 %d rows %d us; "
                  "survey: rows %d..%d in %d us = %d.%02d us/row -> crop %d us, MEM1 %d us\n",
                  hd, hd / 100, hd % 100, RR_SMODE(), RR_SLOT(), fro_held() ? ", fast readout" : "", c_ch, (int)((uint64_t)c_ch * hd / 100),
                  m1_h, (int)((uint64_t)m1_h * hd / 100), r_top, r_bot, sv_readout, s100 / 100, s100 % 100,
                  (int)((uint64_t)c_ch * s100 / 100), (int)((uint64_t)m1_h * s100 / 100));
    }
    rt_flush();
    /* IRQ sync needs: one IRQ per frame, a new bottom row each time, and (if the
     * HPTimer samples exist) the frame already complete when the IRQ comes */
    int irq_ok = hook_on && sv_irq_n >= 10 && sv_irq_new >= (sv_irq_n - 1) * 9 / 10 &&
                 (!sv_est || (sv_irq_med > sv_est * 95 / 100 && sv_irq_med < sv_est * 105 / 100)) &&
                 (!sv_irq_chk || sv_irq_settled >= sv_irq_chk * 9 / 10);
    if (irq_ok && !sv_irq_chk) rt_printf("sync: IRQ position not verified (no HPTimer samples)\n");
    int timer_ok = hpt_ok && sv_est >= 12000 && sv_est <= 200000;   /* v5.29: was 8000; the timer loop polls up to 8 ms (a whole
                                                                     * HFR period): HFR needs the IRQ */
    mode = rt_sync_sel;
    if (mode == SYNC_AUTO) mode = irq_ok ? SYNC_IRQ : timer_ok ? SYNC_TIMER : -1;
    else if ((mode == SYNC_IRQ && !irq_ok) || (mode == SYNC_TIMER && !timer_ok)) mode = -1;
    rt_printf("sync: IRQ %s, timer %s -> using %s\n", irq_ok ? "usable" : "NOT usable", timer_ok ? "usable" : "NOT usable",
              mode < 0 ? "nothing (abort)" : rt_sync_name[mode]);
    if (mode < 0) { snprintf(rt_last, sizeof(rt_last), "RT%02d: no frame sync", rt_run_id); goto done; }
    if (mode == SYNC_TIMER) rt_unhook();

    if (pre_on && rr_audio) rt_printf("v4.8 pre-record: no audio in this clip\n");
    if (rr_audio && c_mlv && !ra_buf && !pre_on && !c_hfr)   /* v19: audio blocks before the video chunks take the memory; v5.29: none in HFR */
    {
        ra_buf = fio_malloc(RA_NBUF * RA_BLK);
        if (!ra_buf) rt_printf("audio: no memory for the audio blocks, no audio\n");
    }
    /* v3.14: SRM "Extra memory" removed: Canon's 1st-job buffer is carved from the same shoot memory (no gain), and an
     * unanswered request in LV blocks all later allocations until a power cycle (lv-survey.md "SRM static RE"). */
    if (!c_hfr) rt_alloc_chunks(c_dng ? RT_MAXCH : c_crxd ? 1 : c_crx ? RT_XRAW : RT_MAXCH_VIDEO);   /* v4.28 direct: 1 = verify slot */
    (void)sp_srm_carve; (void)sp_srm_alloc; (void)sp_srm_sel;
    rt_printf("buffer: %d chunks = %d frames (%d MB)\n", nch, nch * kslots, nch * kslots * slot_bytes >> 20);
    rt_flush();
    if (nch < (c_hfr ? 0 : c_crxd ? 1 : 2)) { if (c_hfr) snprintf(rt_last, sizeof(rt_last), "HFR: no memory"); else snprintf(rt_last, sizeof(rt_last), "not enough memory (%d)", nch); goto done; }
    if (c_crx)                          /* v4.25 staging buffers; v4.26: after the RT_XRAW raw chunks, all the rest */
    {
        if (!rt_xsem) rt_xsem = create_named_semaphore("rt_crx", SEM_CREATE_LOCKED);
        x_sbmax = c_hfr ? RT_XSB_HFR : RT_XSB_MAX;   /* v5.29: leave Canon (recording too) some shoot memory */
        rt_alloc_staging();
        if (c_hfr)
        {
            rt_printf("v5.29 HFR memory while Canon records: %d of %d staging buffers (%d MB of shoot memory)\n", nsb, x_sbmax,
                      nsb * ((RT_XSB_BYTES + 4096) >> 20));
            rr_hfr_bc("t=%d HFR memory: %d staging\n", get_ms_clock(), nsb);
        }
        if (nsb < 2) { rt_printf("lossless: only %d staging buffers\n", nsb); snprintf(rt_last, sizeof(rt_last), "%s", c_hfr ? "HFR: no memory" : "not enough memory (staging)"); goto done; }
        if (crx_rec_begin()) { snprintf(rt_last, sizeof(rt_last), "%s", c_hfr ? "HFR: no CRX encoder" : "CRX encoder not found"); goto done; }
        x_stop = 0; x_done = 0; x_frames = x_enc_max = x_cp_max = x_free_max = x_wait_ms = x_big = x_max_used = 0;
        x_bytes = x_enc_sum = x_cp_sum = 0;
        x_dstate = 0; x_dbusy = x_vn = x_vnext = 0; x_hfr_disc = 0;   /* v4.28; v5.29 */
        x_plan = 0; x_started_fn = 0; x_late = x_rel_bad = 0; x_logn = 0; x_primed = x_counted = 0;   /* v4.29 */
        x_lead = c_hfr ? X_LEAD_HFR_US : m1_h < 2000 ? X_LEAD_FHD_US : X_LEAD_US;   /* v4.46; v5.29 HFR */
        x_top_hfr = c_hfr ? (c_hfr_slot == 11 ? 2860 : 1210) : 0;   /* v5.29: vertical blank of SensorDrive slot 10/11 [ROM] */
        if (c_hfr && c_hfr_slot == 10 && hfrtall_applied())       /* v5.43: (VD - ROD) x 18 us, ROD = (rows + 6) / 2 */
            x_top_hfr = (uint32_t)(hfrtall_vd() - (hfrtall_rows() + 6) / 2) * 18;
        if (c_hfr) rt_printf("v5.29 HFR timing: lead %d us, deadline IRQ + %d us (blank %d [ROM], survey IRQ->top %d, period %d / %d)\n",
                             x_lead, x_top_hfr > X_LAT_HFR_US ? x_top_hfr - X_LAT_HFR_US : 0, x_top_hfr, sv_irq_to_top, sv_irq_med, sv_est);
        c_xch = crx_rec_hpc_channels(); c_xpar = c_xch >= 3 && c_xch <= 32 ? 2 : 1; x_cp_lost = 0;    /* v4.30 */
        rt_printf("v4.30 HPCopy: %d XDMAC channels, %d copies in flight\n", c_xch, c_xpar);
        if (rr_xsplit > 1 && !x_pipe_ok) rr_xsplit = 1;   /* v4.50: an old magic.cfg may still say Pipelined */
        c_xpipe = c_crxd && ((x_pipe_ok && rr_xsplit == 2 && !c_hfr) || (c_hfr && rr_hfr_tune >= 3));   /* v4.48; v5.29: never in HFR; v5.33: HFR tuning 3 */
        x_pipe_frees = x_pipe_fmax = x_pipe_addr_moves = x_pipe_a0 = 0;
        x_ring_bytes = x_drains = x_ring_full = x_ring_disc = x_ring_max = 0; x_ring_cap = X_RING_CAP_KB; x_last_fr = x_last_cp = 0;   /* v4.49 */
        c_xsplit = c_crxd == 1 && x_split_ok && rr_xsplit == 1; xe_f64 = 27; xe_fail = xe_frames = xe_sum_e = xe_sum_h = 0;   /* v4.31: 272 vs 364 MiB/s */
        /* v4.34: the split froze the camera twice at 12-bit 29.97p (sensor writes ~424 MB/s into MEM1) and never at
         * 10-bit 29.97p (~353) or 12-bit 23.98p (~339): with both copy engines on top, Canon's LV pipeline likely
         * starves. Above 390 MB/s of sensor data the copy-out stays on HPCopy alone. */
        uint32_t s_per = sv_irq_med ? sv_irq_med : sv_est, s_mbs = s_per ? (uint32_t)((uint64_t)pitch * m1_h / s_per) : 999;
        if (c_xsplit && ((s_per && s_per < 12000) || c_hfr)) { c_xsplit = 0;   /* v5.43: never in HFR (m2m not set up; taller HFR 12.9 ms) */ rt_printf("v5.29 copy-out: HPCopy only, period %d us < 12 ms (no split at HFR rates)\n", s_per); }
        else if (c_xsplit && s_mbs > 390) { c_xsplit = 0; rt_printf("v4.34 copy-out: HPCopy only, sensor writes %d MB/s (> 390: the split froze 12-bit 29.97p)\n", s_mbs); }
        else if (c_crxd == 1) rt_printf("v4.34 sensor writes %d MB/s\n", s_mbs);
        if (c_xpipe) rt_printf("v4.48 copy-out: pipelined (frame N copied on HPCopy while N+1 encodes; no EDMAC split)\n");
        else if (c_xsplit) rt_printf("v4.31 copy-out split HPCopy + EDMAC, EDMAC share starts at %d/64\n", xe_f64);
        else if (c_crxd == 1 && !(s_per && s_per < 12000) && !c_hfr) rt_printf("v4.32 copy-out: HPCopy only (menu)\n");
        x_bc = 0;                                                         /* v4.32 */
        FIO_RemoveFile("ML/LOGS/CRXBC.TXT");
        rt_bc("t=%d clip start: %d-bit, source %d, split %d, pipelined %d\n", get_ms_clock(), c_bpp, c_crxd, c_xsplit, c_xpipe);
        x_logmax = c_hfr ? X_LOGMAX_HFR : X_LOGMAX;   /* v5.29: rate-aware per-frame log (CRXREC.TSV) */
        if (c_crxd && x_log && x_logcap < x_logmax) { fio_free(x_log); x_log = 0; x_logcap = 0; x_tsv = 0; }   /* compressor not running */
        if (c_crxd && !x_log) { x_log = fio_malloc(x_logmax * sizeof(struct x_flog) + RT_TSVBUF); x_logcap = x_log ? x_logmax : 0; }
        if (c_crxd && !x_log && x_logmax > X_LOGMAX) { x_logmax = X_LOGMAX; x_log = fio_malloc(x_logmax * sizeof(struct x_flog) + RT_TSVBUF); x_logcap = x_log ? x_logmax : 0; }
        if (x_log) x_tsv = (char *)&x_log[x_logcap];   /* v5.121: TSV text buffer, RT_TSVBUF bytes after the log */
        if (x_logmax > x_logcap) x_logmax = x_logcap;
        x_dgn = 0; x_dgmax = 0;                 /* v5.30: HFR copy diagnostics (one row per recorded frame) */
        if (RT_HFR_DIAG && c_hfr && c_crxd)
        {
            if (!x_dg) { x_dg = fio_malloc(X_LOGMAX_HFR * sizeof(struct x_dg) + RT_TSVBUF); x_dg_tsv = x_dg ? (char *)&x_dg[X_LOGMAX_HFR] : 0; }
            if (x_dg) x_dgmax = X_LOGMAX_HFR;
        }
        x_go = 0; w_xs0 = 0; w_fn0_set = 0; x_trig_fn = x_trig_ts = x_written = x_kb = w_pre_cnt = 0; memset(x_hdr0, 0, sizeof(x_hdr0));
    }
    if (pre_on && c_crx)                /* v4.26: kept compressed, in staging buffers (rt_x_pre_trim) */
    {
        uint32_t per = mode == SYNC_IRQ ? sv_irq_med : sv_est;
        rr_pre_want = per ? (int)((uint64_t)rr_pre_ms[rr_pre_sel] * 1000 / per) : 30;
        if (nsb >= 3) rr_pre = 1;
        rt_printf("v4.26 lossless pre-record %d ms: %d frames wanted, kept in up to %d of %d staging buffers%s\n",
                  rr_pre_ms[rr_pre_sel], rr_pre_want, nsb - (c_crxd ? 2 : 1), nsb, rr_pre ? "" : ": too little memory, recording at once");
    }
    else if (pre_on)                    /* v4.8: ring size; 2 chunks stay free so the writer has headroom after the trigger */
    {
        uint32_t per = mode == SYNC_IRQ ? sv_irq_med : sv_est;
        int want = per ? (int)((uint64_t)rr_pre_ms[rr_pre_sel] * 1000 / per) : 30;
        rr_pre_chunks = MAX(1, MIN((want + kslots - 1) / kslots, nch - 2));
        if (nch >= 3) rr_pre = 1;
        rt_printf("v4.8 pre-record %d ms: %d frames wanted, ring %d chunks (%d-%d frames, %d per chunk) of %d%s\n",
                  rr_pre_ms[rr_pre_sel], want, rr_pre_chunks, rr_pre_chunks * kslots, (rr_pre_chunks + 1) * kslots - 1, kslots, nch,
                  rr_pre ? "" : ": too little memory, recording at once");
    }
    w_bytes = 0; w_part = 0;
    if (rt_card_low())                  /* v18 */
    {
        rt_printf("card free %d MB: less than the buffer + 64 MB, not starting\n", (uint32_t)(c_free0 >> 20));
        snprintf(rt_last, sizeof(rt_last), "card full");
        rr_full = 1;
        goto done;
    }

    if (c_hfr && !rr_hfr_rec_now())     /* v5.29: Canon stopped during the survey / allocation */
    {
        rt_printf("v5.29 HFR: Canon left HFR REC before the capture started (mode %d slot %d +1c %d)\n", RR_SMODE(), RR_SLOT(), MEM(RT_PATH + 0x1c));
        snprintf(rt_last, sizeof(rt_last), "Canon REC ended early");
        goto done;
    }
    if (!c_hfr) rt_begin();             /* v5.29 HFR: no m2m (see the lock above) */
    if (!c_hfr)
    {
        int s = rt_copy_selftest(c_x0 * c_bpp / 8, kslots * slot_bytes, nch > 1 ? ch[1].base : xsb[0].base);   /* v4.28: staging 0 is idle here */
        if (s == -2) { rt_fail(); snprintf(rt_last, sizeof(rt_last), "DMA timeout (self-test)"); goto done; }
        if (s) { snprintf(rt_last, sizeof(rt_last), "RT%02d: copy self-test failed", rt_run_id); NotifyBox(6000, "Record test: %s", rt_last); goto done; }
    }
    if (!c_hfr)
    {
        uint32_t us;
        if (rt_copy(c_src, pitch, ch[0].base + slot_pre, c_rb, c_ch, &us))
        { rt_printf("!! first EDMAC copy timed out\n"); rt_fail(); snprintf(rt_last, sizeof(rt_last), "DMA timeout"); goto done; }
        rt_printf("first copy: dma %d us\n", us);
    }
    if (c_dng)                          /* v3.10: copy time into every chunk (v3.8/v3.9 camera: frames in chunks 6+ copied in
                                         * 30-37 ms and tore, chunks 0-5 in ~25 ms); chunks over SP_SLOW_US aren't used */
    {
        int nfast = 0;
        for (int i = 0; i < nch; i++)
        {
            uint32_t mx = 0;
            for (int pass = 0; pass < 2; pass++)
            {
                uint32_t us;
                if (rt_copy(c_src, pitch, ch[i].base + slot_pre, c_rb, c_ch, &us))
                { rt_printf("!! survey copy timed out\n"); rt_fail(); snprintf(rt_last, sizeof(rt_last), "DMA timeout"); goto done; }
                if (us > mx) mx = us;
            }
            ch[i].cp_us = mx;
            if (mx <= SP_SLOW_US) nfast++;
        }
        for (int i = 0; i < nch; i++)
            rt_printf("chunk %d at %08x: copy %d us%s\n", i, ch[i].base, ch[i].cp_us,
                      ch[i].cp_us > SP_SLOW_US ? (nfast >= 3 ? " -> too slow, not used" : " -> slow (kept: fewer than 3 others)") : "");
        if (nfast >= 3) for (int i = 0; i < nch; i++) if (ch[i].cp_us > SP_SLOW_US) ch[i].state = CH_SKIP;
        sp_nfast = nfast >= 3 ? nfast : nch;
        /* v3.11: fastest chunks first (a burst fills them in index order) */
        for (int i = 1; i < nch; i++)
            for (int j = i; j > 0 && ch[j - 1].cp_us > ch[j].cp_us; j--) { struct rt_chunk t = ch[j]; ch[j] = ch[j - 1]; ch[j - 1] = t; }
    }

    if (c_dng)                          /* v20: a folder per session, the writer makes one DNG per kept frame */
    {
        w_file = 0;
        sp_dir[0] = 0;                  /* folder made by the writer at the first DNG: no empty folders */
        sp_ring_max = MAX(1, MIN(sp_pre_n[sp_pre_sel & 3], sp_nfast - 2));
        rt_printf("v20: %d frames fit in memory (%d usable), pre-capture ring %d\n", nch, sp_nfast, sp_ring_max);
    }
    else
    {
        rt_part_name(w_name, rt_run_id, 0);
        w_file = FIO_CreateFile(w_name);
        if (!w_file) { rt_printf("cannot create %s\n", w_name); goto done; }
    }
    w_part = 0; w_fsize = 0; w_bytes = 0; w_n = 0; w_us_sum = 0; w_us_min = 0xFFFFFFFF; w_us_max = 0; w_stop = 0; w_err = 0; w_done = 0; w_part_frames = 0;
    ra_bytes_written = 0;               /* v19: also when this clip has no audio */
    if (c_mlv && !mlv_hdr) mlv_hdr = malloc(RT_HDR_BYTES);
    if (c_mlv && !mlv_hdr) { rt_printf("no memory for the MLV header\n"); FIO_CloseFile(w_file); w_file = 0; goto done; }
    if (c_mlv)
    {
        rt_fps_of(mode == SYNC_IRQ ? sv_irq_med : sv_est, &mlv_fps_nom, &mlv_fps_den);
        if (c_hfr) { mlv_fps_nom = c_hfr_slot == 11 ? 100000 : 120000; mlv_fps_den = c_hfr_slot == 11 ? 1000 : 1001; }   /* v5.29: from the slot */
        if (c_hfr && hfrtall_applied() && c_hfr_slot == 10) { mlv_fps_nom = 50000000; mlv_fps_den = hfrtall_vd() * 900; }   /* v5.43: VD x HD x 20 ns, FA28 0 */
        if (c_hfr && hfrtall_applied() && c_hfr_slot == 10 && hfrtall_fa28())       /* v5.149: 25/1 and 24000/1001 come out exactly */
        {
            uint32_t a = 150000000, b = hfrtall_vd() * 2700 + hfrtall_fa28(), n = a, d = b;
            while (b) { uint32_t t = a % b; a = b; b = t; }
            mlv_fps_nom = n / a; mlv_fps_den = d / a;
        }
        mlv_guid = ((uint64_t)rt_us() << 32) ^ (uint64_t)get_ms_clock() * 2654435761u ^ rt_run_id;
        if (!c_hfr) ra_probe("normal raw clip (reference)");   /* v5.149 */
        if (rr_audio && ra_buf && !pre_on && !c_hfr) ra_start();     /* v19: sets ra_on, so the header gets WAVI */
        rt_mlv_build_hdr(0, 0);
        if (FIO_WriteFile(w_file, mlv_hdr, RT_HDR_BYTES) != RT_HDR_BYTES)
        { rt_printf("cannot write MLV header\n"); FIO_CloseFile(w_file); w_file = 0; goto done; }
        w_fsize = RT_HDR_BYTES;
        rt_printf("MLV: %d/%d fps, guid %08x%08x\n", mlv_fps_nom, mlv_fps_den, (uint32_t)(mlv_guid >> 32), (uint32_t)mlv_guid);
    }
    rt_t0 = rt_us();
    if (c_dng) task_create("sp_writer", 0x1c, 0x2000, sp_writer, 0);
    else if (c_crx)                     /* v4.25: compressor above the writer, below capture (0x12) */
    {
        x_go = !rr_pre; w_renum = rr_pre;   /* v4.26 */
        RT_DMB();
        task_create("rt_writer", 0x1c, 0x1000, rt_writer_crx, 0);
        if (c_xsplit)                   /* v4.31: above the compressor that waits for it */
        {
            if (!xe_go) { xe_go = create_named_semaphore("rt_xgo", 0); xe_done = create_named_semaphore("rt_xdone", 0); }
            while (!take_semaphore(xe_go, 1)) ;
            while (!take_semaphore(xe_done, 1)) ;
            xe_quit = 0; xe_alive = 1;
            task_create("rt_xcp", 0x1a, 0x1000, rt_xcp_task, 0);
        }
        int cprio = 0x1b;                       /* v5.31 */
        if (c_hfr) cprio = rr_hfr_tune == 1 ? 0x16 : rr_hfr_tune >= 2 ? 0x14 : 0x1b;
        if (c_hfr) rt_printf("v5.31 HFR tuning %d: compressor task priority 0x%x%s\n", rr_hfr_tune, cprio, rr_hfr_tune >= 3 ? ", pipelined copy-out" : "");
        task_create("rt_crx", cprio, 0x1000, rt_crx_task, 0);
    }
    else task_create("rt_writer", 0x1c, 0x1000, rt_writer, 0);
    rt_flush();

    /* capture in a high-priority task that blocks between frames */
    nfr = frames = drops = dups = missed = late = tears = topchg = botchg = ntl = irq_timeouts = 0;
    cur = -1; next_fill = 0; first_drop_ms = -1; c_abort = 0;
    first_t = next_tl = max_used = dmax = dsum = last_rec_bot = t_last_ev = 0;
    c_mode = mode; c_dur_s = dur_s; c_est = sv_est; c_done = 0;
    uint32_t irq0 = irq_n;
    rt_drain(rt_csem);
    if (!rr_pre) rr_t0_ms = get_ms_clock();   /* v4.8: armed pre-record: set at the trigger (rr_pre_go) */
    sp_mid_on = 0;
    if (c_dng && mode == SYNC_IRQ)      /* v3.11: mid-frame copies (see sp_frame_mid) */
    {
        if (!sp_tsem) sp_tsem = create_named_semaphore("sp_tim", SEM_CREATE_LOCKED);
        rt_drain(sp_tsem);
        sp_late = sp_unver = 0;
        for (int j = 0; j < SP_NIH; j++) sp_ih_row[j] = r_top + 1 + (uint32_t)j * (r_bot - r_top - 2) / (SP_NIH - 1);
        sp_ih_n[0] = sp_ih_n[1] = 0;
        sp_mid_delay = (sv_irq_to_top > 500 && sv_irq_to_top < 5000 ? sv_irq_to_top : 1850) + SP_MID_OFS;
        RT_DMB();
        sp_ih_on = 1;
        sp_mid_on = 1;
        rt_printf("v3.11 mid-frame copy: start %d us after the frame-end IRQ (frame start + %d us)\n", sp_mid_delay, SP_MID_OFS);
        rt_flush();
    }
    if (c_hfr) ra_probe("REC start");    /* v5.149 */
    if (c_hfr) rr_hfr_bc("t=%d HFR capture starts: %d/%d fps, hook %d\n", get_ms_clock(), mlv_fps_nom, mlv_fps_den, hook_on);
    task_create("rt_capture", RT_CAP_PRIO, 0x1000, rt_capture_task, 0);   /* (rr_t0_ms: on-screen timer) */
    if (c_dng) sp_ready = 1;            /* v20: armed (status shows READY) */
    if (dur_s > 0)
    {
        take_semaphore(rt_csem, (dur_s + 10) * 1000);
        if (!c_done) { rt_printf("capture task did not finish in time\n"); for (int i = 0; i < 500 && !c_done; i++) msleep(10); }
    }
    else while (!c_done) take_semaphore(rt_csem, 1000);       /* REC run: until stopped or an error */
    uint32_t irq_rec = irq_n - irq0;
    uint32_t dur_us = t_last_ev - first_t;
    if (c_hfr) ra_probe("REC end");      /* v5.149 */
    if (c_hfr)                          /* v5.29: Canon's 14-bit back right away (Canon leaving mode 9 rebuilds the path) */
    {
        uint32_t te = rt_us();
        for (int i = 0; i < 100 && c_crxd && x_dstate == 1; i++) msleep(2);   /* the encode in flight reads MEM1 */
        uint32_t w18 = MEM(RT_PATH + 0x18), f2 = MEM(RT_PATH + 0x6C), m = RR_SMODE(), sl = RR_SLOT(), h1c = MEM(RT_PATH + 0x1c);
        static const char *exn[] = { "REC press / error / card", "Canon left mode 9", "slot left 10/11", "Canon rewrote the width (path rebuild)", "+0x1c changed" };
        if (rr_hfr_exit)
            rt_printf("v5.29 HFR: at the exit (+%d us): mode %d slot %d +1c %d +18 %d f2 %d\n", (int)(te - rr_hfr_exit_t),
                      rr_hfr_exit_m & 0xff, (rr_hfr_exit_m >> 8) & 0xff, rr_hfr_exit_m >> 16, rr_hfr_exit_w18, rr_hfr_exit_f2);
        rt_printf("v5.29 HFR: capture ended: %s; now mode %d slot %d +1c %d +18 %d f2 %d; %d CBR re-hooks, %d depth reflexes\n",
                  exn[rr_hfr_exit < 0 || rr_hfr_exit > 4 ? 0 : rr_hfr_exit], m, sl, h1c, w18, f2, rr_hfr_rehooks, rr_hfr_reflex);
        if (pk_applied == 1 && f2 != pk_orig[2] && w18 != pk_wset)
            rt_printf("v5.29 HFR: 10-bit depth with a %d width field (Canon's) for a %d-row frame: %d B per frame, buffer %d B (no overrun)\n",
                      w18, h1c, (w18 * 14 >> 3) * h1c, RT_BUFLEN);
        rt_pack_restore();
        rt_printf("v5.29 HFR: pack restored %d ms after the capture ended\n", (rt_us() - te) / 1000);
        rr_hfr_bc("t=%d HFR capture ended: exit %d, re-hooks %d, reflex %d, frames %d\n", get_ms_clock(), rr_hfr_exit, rr_hfr_rehooks,
                  rr_hfr_reflex, frames);
    }
    const int pre_armed_end = rr_pre;   /* v4.8: still armed = cancelled or stopped before the trigger */
    if (pre_on && !c_crx) rt_printf("v4.8 pre-record: %s; %d frames kept from before the trigger (%d ms), %d discarded while armed\n",
                          !pre_armed_end ? "triggered" : rr_pre_cancel ? "cancelled (ML menu)" : "not triggered",
                          rr_pre_kept, rr_pre_kept_ms, rr_pre_disc);

    /* hand over the partial chunk, stop the writer */
    if (cur >= 0) { if (ch[cur].n) ch[cur].state = CH_FULL; else ch[cur].state = CH_FREE; }
    if (c_dng)                              /* v20: drop unused ring frames; free the DMA engine before the slow DNG writes */
    {
        sp_ref_cap = sp_trig_cap ? r_refresh_count - sp_ref0 : 0;
        r_refresh_hold = 0;
        sp_ih_on = 0;
        if (sp_mid_on) rt_printf("v3.11: %d copies skipped (would start late), %d unverified\n", sp_late, sp_unver);
        sp_mid_on = 0;
        sp_ready = 0;
        for (int i = 0; i < nch; i++) if (ch[i].state == CH_RING || ch[i].state == CH_FILL) ch[i].state = CH_FREE;
        if (!c_abort) rt_end();
        rt_unhook();
        rt_pack_restore();
        if (lv_raw && !tall4k_active()) { call("lv_save_raw", 0); lv_raw = 0; }
        rt_unlock();
        rt_printf("v20 capture ended: %d kept (%d before the press), writing DNGs\n", sp_kept, sp_pre_kept);
        rt_flush();
    }
    if (ra_started)                         /* v19: last audio chunks, written before the writer stops */
    {
        ra_stop();
        give_semaphore(rt_wsem);
        for (int i = 0; i < 500; i++)
        {
            int pending = 0;
            for (int k = 0; k < RA_NBUF; k++) pending += ra_ready[k] != 0;
            if (!pending || w_done) break;
            msleep(10);
        }
    }
    uint32_t ts = rt_us();
    if (c_crx)                          /* v4.25: compress what's left, then let the writer finish */
    {
        x_stop = 1;
        give_semaphore(rt_xsem);
        for (int i = 0; i < 3000 && !x_done; i++) msleep(10);
        if (!x_done) rt_printf("!! compressor still busy after 30 s\n");
        if (xe_alive) { xe_quit = 1; give_semaphore(xe_go); for (int i = 0; i < 200 && xe_alive; i++) msleep(10); }   /* v4.31 */
        if (xe_alive) rt_printf("!! EDMAC copy task still busy after 2 s\n");
    }
    w_stop = 1;
    give_semaphore(rt_wsem);
    for (int i = 0; i < (c_dng ? 60000 : 3000) && !w_done; i++) msleep(10);   /* v20: DNGs take ~1-2 s each */
    uint32_t drain_ms = (rt_us() - ts) / 1000;
    if (pre_on && c_crx)                    /* v4.26: kept frames are counted by the writer */
    {
        rr_pre_kept = w_pre_cnt;
        rt_printf("v4.26 pre-record: %s; %d frames kept from before the trigger (%d ms), %d discarded while armed\n",
                  !pre_armed_end ? "triggered" : rr_pre_cancel ? "cancelled (ML menu)" : "not triggered",
                  rr_pre_kept, rr_pre_kept_ms, rr_pre_disc);
    }
    if (w_done && !c_dng)
    {
        if (c_mlv) rt_mlv_close(w_file, w_part, w_part_frames);
        else FIO_CloseFile(w_file);
        w_file = 0;
        if (!w_bytes && !w_part) { FIO_RemoveFile(w_name); rt_printf("no frames written: %s removed\n", w_name); }
    }
    else if (!w_done) rt_printf("writer still busy after %d s; file left open, buffers kept\n", c_dng ? 600 : 30);
    if (RT_HFR_DIAG && c_hfr && c_crxd && w_done && !w_err)    /* v5.30 */
    {
        rt_hfr_cp_base("Canon just stopped");
        msleep(1500);
        rt_hfr_cp_base("1.5 s later");
    }
    if (!c_abort) rt_end();
    rt_unhook();

    /* summary */
    uint64_t wus = w_us_sum;
    uint32_t wmax = w_us_max, wmin = w_n ? w_us_min : 0;
    uint64_t wb = w_bytes - ra_bytes_written;   /* v19: video only (audio writes are not timed, nor frames) */
    uint32_t est = mode == SYNC_IRQ ? sv_irq_med : c_est;
    /* v17.1: data rate from the nominal frame rate when the measured period is near one (timer mode's adaptive
     * estimate drifted on 4K runs: "needed 111.6" for 1080 14-bit at 29.97p, really 103.7) */
    {
        uint32_t fn, fd;
        rt_fps_of(mode == SYNC_IRQ ? sv_irq_med : sv_est, &fn, &fd);
        if (fd != 1000 || fn % 1000 == 0) est = (uint32_t)(1000000ULL * fd / fn);
    }
    uint32_t need10 = est ? (uint32_t)((uint64_t)frame_bytes * 10000000ULL / est / (1024 * 1024)) : 0;
    uint32_t card10 = wus ? (uint32_t)(wb * 10000000ULL / wus / (1024 * 1024)) : 0;
    uint32_t wall10 = dur_us ? (uint32_t)(wb * 10000000ULL / ((uint64_t)dur_us + drain_ms * 1000) / (1024 * 1024)) : 0;
    /* start-latency percentiles from a histogram of the 8-bit .IDX values (no 12 KB sort buffer in bss) */
    uint16_t hist[256];
    memset(hist, 0, sizeof(hist));
    int nl = 0;
    for (int i = 0; i < MIN(nfr, rt_maxfr); i++) if (!(fl[i].flags & (F_DROP | F_DUP))) { hist[fl[i].lat]++; nl++; }
    uint32_t l50 = 0, l90 = 0, lmax = 0;
    for (int v = 0, c = 0; v < 256; v++)
    {
        if (!hist[v]) continue;
        if (c <= nl / 2 && c + hist[v] > nl / 2) l50 = v;
        if (c <= nl * 9 / 10 && c + hist[v] > nl * 9 / 10) l90 = v;
        c += hist[v]; lmax = v;
    }
    rt_printf("RESULT run %d: sync %s, %dx%d, %d.%03d s, %d frame events, %d recorded, %d dropped (first drop at %d ms), "
              "%d missed, %d duplicates skipped, %d written to card\n", rt_run_id, rt_sync_name[mode], crop_w, crop_h,
              dur_us / 1000000, dur_us / 1000 % 1000, nfr, frames, drops, first_drop_ms, missed, dups,
              c_crx ? x_frames : (uint32_t)(wb / slot_bytes));
    rt_printf("RESULT data rate needed %d.%d MiB/s; card %d.%d MiB/s while writing, %d.%d MiB/s overall; "
              "%d writes, min %d max %d us; buffer peak %d of %d frames; drain %d ms\n",
              need10 / 10, need10 % 10, card10 / 10, card10 % 10, wall10 / 10, wall10 % 10,
              w_n, wmin, wmax, max_used, nch * kslots, drain_ms);
    rt_printf("RESULT copy dma avg %d max %d us; start latency p50 %d.%d p90 %d.%d max %d.%d ms; late %d, tear %d, "
              "topchg %d, botchg(torn) %d; IRQs during capture %d, IRQ timeouts %d; writer err %d\n",
              frames ? dsum / frames : 0, dmax, l50 / 10, l50 % 10, l90 / 10, l90 % 10, lmax / 10, lmax % 10,
              late, tears, topchg, botchg, irq_rec, irq_timeouts, w_err);
    if (!c_dng) rt_printf("files: %s (last part %d), %d MB total, format %s%s; Canon recording now: %d\n", w_name, w_part, (uint32_t)(wb >> 20),
              rt_fmt_name[c_fmt & 3], c_crx ? " lossless" : "", RECORDING ? 1 : 0);
    uint32_t x_bpp100 = 0;
    if (c_crx)                          /* v4.25 */
    {
        x_bpp100 = x_frames ? (uint32_t)(x_bytes * 800 / ((uint64_t)x_frames * c_cw * c_ch)) : 0;
        uint32_t xneed10 = est && x_frames ? (uint32_t)(x_bytes / x_frames * 10000000ULL / est / (1024 * 1024)) : 0;
        /* v4.26: no "%%" in camera format strings: the R's vsnprintf consumes an argument for it, which shifted
         * every later value of this line by one on the v4.25 camera run */
        rt_printf("RESULT lossless: %d frames compressed, %d.%02d bits/px (%d pct of raw), needs %d.%d MiB/s; encode avg %d max %d us, "
                  "HPCopy avg %d max %d us, free max %d us; compressor waited %d ms for staging, raw buffer peak %d of %d frames; "
                  "%d staging buffers; %d frames written; CMP1 %08x %08x %08x %08x; err %d\n", x_frames, x_bpp100 / 100, x_bpp100 % 100,
                  frame_bytes && x_frames ? (uint32_t)(x_bytes * 100 / x_frames / frame_bytes) : 0, xneed10 / 10, xneed10 % 10,
                  x_frames ? (uint32_t)(x_enc_sum / x_frames) : 0, x_enc_max, x_frames ? (uint32_t)(x_cp_sum / x_frames) : 0, x_cp_max,
                  x_free_max, x_wait_ms, x_max_used, nch * kslots, nsb, x_written, x_hdr0[0], x_hdr0[1], x_hdr0[2], x_hdr0[3], w_err);
        if (c_crxd) rt_printf("v4.29 direct source: MEM1 crop at %08x, line %d px; start %d us before the frame end, deadline %d us after it "
                              "(top row %d us); %d frames dropped (encoder busy past the deadline: %d), %d verify frames (RAWV); timer/rel errors %d\n",
                              c_src, pitch * 8 / c_bpp, x_lead, (sv_irq_to_top > 300 && sv_irq_to_top < 40000 ? sv_irq_to_top : 1800) - X_LAT_US,
                              sv_irq_to_top, x_dbusy, x_late, x_vn, x_rel_bad);
        if (c_crx) rt_printf("v4.30 HPCopy: %d channels, %d in flight, %d lost completions\n", c_xch, c_xpar, x_cp_lost);
        if (c_crxd == 1) rt_printf("v4.31 split copy-out: %d frames, EDMAC avg %d us, HPCopy avg %d us, EDMAC share at the end %d/64, %d failures%s\n",
                                   xe_frames, xe_frames ? xe_sum_e / xe_frames : 0, xe_frames ? xe_sum_h / xe_frames : 0, xe_f64, xe_fail,
                                   xe_fail ? " (split turned off, rest of the clip HPCopy only)" : "");
        if (c_xpipe) rt_printf("v4.48 pipelined copy-out: %d delayed frees, slowest %d us, output address moved %d times (0 = no ring use), last chunk at %x\n",
                               x_pipe_frees, x_pipe_fmax, x_pipe_addr_moves, x_pipe_a0);
        if (c_xpipe) rt_printf("v4.49 ring: %d drains, %d ring-full stalls (%d late frames discarded), most used %d KB, limit at the end %d KB\n",
                               x_drains, x_ring_full, x_ring_disc, x_ring_max >> 10, x_ring_cap);
        if (c_crxd && x_log && x_logn && x_tsv)    /* v4.29: per-frame timing, appended per clip */
        {
            FILE *f = FIO_CreateFileOrAppend("ML/LOGS/CRXREC.TSV");
            char *tb = f ? x_tsv : 0;   /* v5.121: no allocation at clip end */
            if (tb)
            {
                int len = snprintf(tb, 256, "# %s.MLV %dx%d %d-bit, period %d us, lead %d us, " RT_VER "\nframe\tstart_rel_ms\tencode_ms\thpcopy_ms\tfree_ms\tcycle_ms\tstaging_wait_ms\tring_kb\n",
                                   rr_base, c_cw, c_ch, c_bpp, sv_irq_med, x_lead);
                for (uint32_t i = 0; i < x_logn; i++)
                {
                    struct x_flog *L = &x_log[i];
                    int rel = L->rel, ar = rel < 0 ? -rel : rel;
                    char rs[16];                    /* v4.30: own column string (a shorter NA format with the same args garbled the row) */
                    if (rel == 0x7FFF) snprintf(rs, sizeof(rs), "NA");
                    else snprintf(rs, sizeof(rs), "%s%d.%d", rel < 0 ? "-" : "", ar / 10, ar % 10);
                    len += snprintf(tb + len, 90, "%d\t%s\t%d.%d\t%d.%d\t%d.%d\t%d.%d\t%d.%d\t%d\n",
                                    L->fn, rs, L->enc / 10, L->enc % 10, L->cp / 10, L->cp % 10,
                                    L->fr / 10, L->fr % 10, L->cyc / 10, L->cyc % 10, L->wt / 10, L->wt % 10, L->ring);
                    if (len > RT_TSVBUF - 100) { FIO_WriteFile(f, tb, len); len = 0; }
                }
                if (len) FIO_WriteFile(f, tb, len);
            }
            if (f) FIO_CloseFile(f);
        }
        if (c_hfr && x_dg && x_dgn && x_dg_tsv)    /* v5.30: ML/LOGS/HFRCP.TSV, appended per clip */
        {
            FILE *f = FIO_CreateFileOrAppend("ML/LOGS/HFRCP.TSV");
            char *tb = f ? x_dg_tsv : 0;   /* v5.121: no allocation at clip end */
            if (tb)
            {
                int len = snprintf(tb, 256, "# %s.MLV slot %d period %d us tune %d " RT_VER "\nframe\tt_ms\twd_ms\tcopy_ms\tslowest_call_ms\tcalls\tretries\tasleep_ms\tkb\tpool_free\twriter(1 in,2 end,4 started)\n",
                                   rr_base, c_hfr_slot, sv_irq_med, rr_hfr_tune);
                for (uint32_t i = 0; i < x_dgn; i++)
                {
                    struct x_dg *G = &x_dg[i];
                    len += snprintf(tb + len, 100, "%d\t%d.%d\t%d.%d\t%d.%d\t%d.%d\t%d\t%d\t%d.%d\t%d\t%d\t%d\n",
                                    G->fn, G->t_us / 1000, (G->t_us / 100) % 10, G->wd / 10, G->wd % 10, G->cp / 10, G->cp % 10,
                                    G->slow / 10, G->slow % 10, G->calls, G->retry, G->slp / 10, G->slp % 10, G->kb, G->ch0, G->wr);
                    if (len > RT_TSVBUF - 120) { FIO_WriteFile(f, tb, len); len = 0; }
                }
                len += snprintf(tb + len, 60, "# writes (start_ms, duration_ms, KB)\n");
                for (int i = 0; i < (int)w_n && i < RT_MAXW; i++)
                {
                    uint32_t en = wl[i].t_ms, du = wl[i].us / 1000;
                    len += snprintf(tb + len, 60, "# w\t%d\t%d\t%d\n", en > du ? en - du : 0, du, wl[i].bytes >> 10);
                    if (len > RT_TSVBUF - 120) { FIO_WriteFile(f, tb, len); len = 0; }
                }
                if (len) FIO_WriteFile(f, tb, len);
            }
            if (f) FIO_CloseFile(f);
        }
    }
    snprintf(rt_last, sizeof(rt_last), "RT%02d %s%s: %d rec, %d miss", rt_run_id, c_mlv ? (c_bpp == 10 ? "MLV10 " : c_bpp == 12 ? "MLV12 " : "MLV14 ") : "",
             rt_sync_name[mode], frames, missed + drops);
    if (c_hfr)                          /* v5.29 */
        rt_printf("RESULT v5.29 HFR: slot %d, %d/%d fps, IRQ period %d us, MEM1 %dx%d %d-bit, %d frame events, %d recorded, %d written, "
                  "%d dropped (%d past the deadline), %d missed, exit %d, %d CBR re-hooks, %d reflexes, lead %d us, %d unfinished last "
                  "encode(s) discarded\n", c_hfr_slot, mlv_fps_nom, mlv_fps_den, sv_irq_med, m1_w, m1_h, c_bpp, nfr, frames, x_written,
                  drops, x_late, missed, rr_hfr_exit, rr_hfr_rehooks, rr_hfr_reflex, x_lead, x_hfr_disc);
    if (c_hfr && rr_active && !rr_solo_clip) hfrtall_clip_done(!w_err && x_written > 0);   /* v5.105: Raw only: no Canon MP4 */   /* v5.65: Canon MP4 cleanup (if chosen) */
    if (rr_active)                      /* v18: clip summary for the user */
    {
        snprintf(rt_last, sizeof(rt_last), "%s.MLV %dx%d %d-bit%s, %d frames%s", rr_base, crop_w, crop_h, c_bpp,
                 c_crx ? " lossless" : "", c_crx ? (int)x_written : pre_on ? (int)(wb / slot_bytes) : frames,   /* v4.8: frames dropped from the pre-record ring aren't in the clip */
                 w_err <= -10 && w_err >= -15 ? ", ENCODER ERROR" : w_err ? ", WRITE ERROR" :   /* v4.25 */
                 missed + drops + x_ring_disc ? ", FRAMES LOST" : rr_full ? ", card full" : "");
        if (missed + drops + x_ring_disc) rt_printf("!! clip lost %d frames (%d dropped: buffer full, %d missed, %d discarded: late after a ring-full stall)\n",
                                                  missed + drops + x_ring_disc, drops, missed, x_ring_disc);   /* v4.49 */
        if (pre_on && pre_armed_end) snprintf(rt_last, sizeof(rt_last), "pre-record %s", rr_pre_cancel ? "cancelled" : "stopped");
        if (c_hfr)                      /* v5.29: short (NotifyBox "RAW: " + this <= 40 chars) */
        {
            int lost = missed + drops + x_ring_disc;
            const char *err = w_err <= -10 && w_err >= -15 ? "ENC ERROR" : w_err ? "WRITE ERROR" : rr_full ? "card full" : "";
            if (err[0]) snprintf(rt_last, sizeof(rt_last), "%s HFR: %s, %d fr", rr_base, err, (int)x_written);
            else if (lost) snprintf(rt_last, sizeof(rt_last), "%s HFR: %d fr, %d lost", rr_base, (int)x_written, lost);
            else snprintf(rt_last, sizeof(rt_last), "%s HFR: %d frames", rr_base, (int)x_written);
        }
        if (w_n >= 20 && !w_err && card10 > 300) rr_card10 = card10;   /* menu's card speed */
    }
    if (c_dng)                          /* v20: silent session summary, per-frame list, INFO.TXT in the folder */
    {
        int n = sp_saved, nr = MIN(n, SP_MAXREC);
        rt_printf("SP RESULT: %s %dx%d %d-bit, %d kept (%d before the press), %d DNGs written, %d dropped (memory full), "
                  "torn %d (mid-copy %d), display refreshes during capture %d, swap check bad %d; swap avg %d max %d ms, card write avg %d max %d ms per DNG; writer err %d\n",
                  sp_dir[0] ? sp_dir : "(no folder)", crop_w, crop_h, c_bpp, sp_kept, sp_pre_kept, n, drops, sp_torn,
                  sp_midtear, sp_ref_cap, sp_chk_bad, n ? sp_swap_us_sum / n / 1000 : 0, sp_swap_us_max / 1000, n ? sp_wr_us_sum / n / 1000 : 0,
                  sp_wr_us_max / 1000, w_err);
        const int cap = 200 + nr * 112;
        char *b = malloc(cap);
        if (b && sp_dir[0])
        {
            int len = snprintf(b, cap, "LV silent pictures %s: %dx%d %d-bit, %s, %d DNGs (%d before the press), %d dropped\n"
                               "name     ms from press  dma us  swap ms  write ms  chunk  start ms  flags\n", sp_dir, crop_w, crop_h, c_bpp,
                               sp_run_mode == 2 ? "pre-capture" : "burst", n, sp_pre_kept, drops);
            for (int i = 0; i < nr && len < cap - 112; i++)
            {
                struct sp_rec *q = &sp_recs[i];
                int32_t ms = (int32_t)(q->t_us - sp_press_us) / 1000;
                int lat = q->seq < (uint32_t)rt_maxfr ? fl[q->seq].lat : 0;     /* frame event -> copy start, 0.1 ms */
                int w = snprintf(b + len, cap - len, "F%04d.DNG %s%5d  %6d  %7d  %8d  %5d  %4d.%d  %s%s%s\n", i, ms < 0 ? "-" : "+",
                                 ms < 0 ? -ms : ms, q->seq < (uint32_t)rt_maxfr ? fl[q->seq].dma_us : 0, q->swap_us / 1000,
                                 q->wr_us / 1000, q->chunk, lat / 10, lat % 10, (q->fl & F_TORN) ? "TORN? " : "",
                                 (q->fl & F_LATE) ? "late " : "", (q->fl & 0x100) ? "SWAP-CHECK-BAD" : "");
                if (w > 0) len += MIN(w, cap - len - 1);
            }
            char nm[32];
            snprintf(nm, sizeof(nm), "%s/INFO.TXT", sp_dir);
            FILE *f = FIO_CreateFile(nm);
            if (f) { FIO_WriteFile(f, b, len); FIO_CloseFile(f); }
            rt_printf("%s", b);
        }
        if (b) free(b);
        if (n || sp_kept || w_err)
            snprintf(rt_last, sizeof(rt_last), "%s: %d DNG (%d before press)%s%s", sp_dir[0] ? sp_dir : "-", n, sp_pre_kept,
                     drops ? ", some frames dropped" : "", w_err ? ", WRITE ERROR" : "");
        else rt_last[0] = 0;
    }
    rt_flush();
    if (rt_diag())
    {
        for (int i = 0; i < ntl; i++)
            rt_printf("TL %6d ms frames %5d drops %5d buffered %3d written %5d MB\n", tl[i].t_ms4 * 4, tl[i].frames,
                      tl[i].drops, tl[i].used, tl[i].mb_written);
        rt_flush();
        for (int i = 0; i < MIN(w_n, RT_MAXW); i++)
            rt_printf("W %6d ms %7d us %9d bytes\n", wl[i].t_ms, wl[i].us, wl[i].bytes);
        rt_flush();
        char n[32]; snprintf(n, sizeof(n), "ML/RT%02d.IDX", rt_run_id);
        FILE *f = FIO_CreateFile(n);
        if (f) { FIO_WriteFile(f, fl, sizeof(*fl) * MIN(nfr, rt_maxfr)); FIO_CloseFile(f); }
    }

done:
    rr_hfr_wait = 0;                        /* v5.29 */
    sp_ih_on = 0; sp_mid_on = 0;            /* v3.11 */
    if (w_done) rr_pre = 0;                 /* v4.8 (never under a live writer) */
    if (ra_started) ra_stop();              /* v19: error paths */
    if (ra_on) rt_printf("audio: %d blocks written (%d KB)\n", (int)ra_count, (int)(ra_bytes_written >> 10));
    ra_on = 0;
    if (ra_buf && w_done && !ra_task_alive) { fio_free(ra_buf); ra_buf = 0; }   /* never under a live ra_task */
    rt_unhook();
    rt_pack_restore();
    if (hfrsolo_held())                     /* v5.103 Raw only: back to HFR standby (Canon's RecStop mode change), tap still on */
    {
        caf_wait_idle();                    /* v5.146 */
        int ms = 0, r = hfrsolo_leave(&ms);
        rt_printf("HFR raw only: switched back %s in %d ms: mode %d slot %d HD %d\n", r == 0 ? "OK" : r == 1 ? "by Canon HFR off/on" : "FAILED",
                  ms, RR_SMODE(), RR_SLOT(), RR_HD());
        rr_hfr_bc("t=%d HFR raw only: back %d in %d ms, mode %d slot %d\n", get_ms_clock(), r, ms, RR_SMODE(), RR_SLOT());
        ra_probe("back in standby");        /* v5.149 */
        rr_solo_notback = r < 0;            /* v5.104: own box line; v5.103 overwrote rt_last ("NOT recorded" on a saved clip) */
    }
    if (lv_raw && !tall4k_active()) call("lv_save_raw", 0);   /* v4.75: the taller test owns the tap */
    if (rt_begun) rt_end();
    if (c_crx && (w_done || !nch)) { crx_rec_end(); rt_free_staging(); c_crx = 0; }   /* v4.25: encoder back to Canon */
    if (w_done) rt_free_chunks();
    if (w_done) sp_srm_free();              /* v3.13: after the writer is done with its slots */
    rt_unlock();
    rt_printf("done t=%d\n", get_ms_clock());
    rt_flush();
    if (rt_diag()) rt_export(rt_run_id);
    rt_runs++;
    if (c_dng) { if (rt_last[0]) NotifyBox(4000, "Silent: %s", rt_last); }   /* v20: nothing for a cancelled session */
    else if (rr_active && rr_solo_notback)
        NotifyBox(10000, "RAW: %s%s\nHFR did not switch back: wait, else power off/on%s", strncmp(rt_last, rr_base, strlen(rr_base)) ? "NOT recorded: " : "", rt_last, rr_tall_note());
    else if (rr_active) NotifyBox(8000, "RAW: %s%s%s", strncmp(rt_last, rr_base, strlen(rr_base)) ? "NOT recorded: " : "", rt_last, rr_tall_note());
    else NotifyBox(8000, "Record test: DONE %s", rt_last);
out:
    if (rt_logbuf) free(rt_logbuf);
    if (fl) { if (fl_fio) fio_free(fl); else free(fl); }
    if (wl) free(wl);
    if (tl) free(tl);
    if (smp) free(smp);
    rt_logbuf = 0; fl = 0; wl = 0; tl = 0; smp = 0;
    if (!c_dng || rt_last[0]) info_led_blink(3, 100, 100);
    rt_busy = 0;
}

/* ---- v16: REC button starts/stops raw recording ----
 * RECORD button events on the R (platform/R.180/gui.h note): 0x21 press, 0x22 release.
 * Called from handle_common_events_by_feature (gui-common.c) before the module keys.
 * Only when the menu switch is on, in movie-mode live view, with the ML menu closed; the
 * press and release are swallowed so Canon doesn't start H.264 recording. */
/* v16.2/v16.3 camera key logs: each REC press gives 0x20 at once (with 0x85), then 0x21 ~1-1.3 s later.
 * Passing 0x20 let Canon record H.264 alongside (MP4s in DCIM matching both REC runs; card shared, 88-93
 * MiB/s, dropped frames). So 0x20 is the press; 0x21 looks like Canon's record start/stop notification. */
#define RR_KEY_REC_PRESS   0x20
#define RR_KEY_REC_NOTIFY  0x21
#define RR_KEY_REC_UNPRESS 0x22
static void rr_task(void *unused)
{
    rr_t0_ms = 0;
    rr_active = 1; rr_stop = 0;
    rt_last[0] = 0;
    rr_solo_notback = 0;
    rt_task(0);                         /* synchronous; clears rt_busy */
    rr_active = 0; rr_stop = 0;
    if (rr_h33_on && rr_h33_restore()) rr_hfr_bc("t=%d HFR rows: Canon's 3x5 words restored at the clip end\n", get_ms_clock());
    if (hfrsolo_held())                 /* v5.103: never leave ML's HFR entry behind (rt_task's done: path normally did it) */
    {
        int ms = 0, r = hfrsolo_leave(&ms);
        rr_hfr_bc("t=%d HFR raw only: switched back late (rr_task): %d in %d ms, mode %d slot %d\n", get_ms_clock(), r, ms, RR_SMODE(), RR_SLOT());
    }
    rr_solo_clip = 0;
    rr_hfr_req = 0;                     /* v5.29 */
}

static void rr_key_flush(void);

#define RR_STATUS_Y 8                   /* v19.3: meters sit to the right of it (RA_M_X) */
#define RR_STATUS_CLEAR_W (RA_M_X - 12)   /* clearing the status never touches the meters */
#define RR_STATUS_BG (RR_STATUS_Y < hfrtall_band_bottom() ? COLOR_BLACK : COLOR_EMPTY)   /* v5.65: inside the band cover */
static uint32_t x_ms_last, x_kb_last, x_rate;   /* v4.26 status line rate (status task only) */
extern void tall4k_tick(void);
static void rr_status_task(void *unused)
{
    /* on-screen status while a REC-button run is active. v16 redrew every 250 ms and that run wrote
     * 93 MiB/s against 110 for a run without it (DMA copies slower too): redraw only when the text
     * changes, at most once a second. */
    int shown = 0, tick = 0, t4_gone = 0;
    char last[40] = "";
#ifndef RT_HOST
    /* v5.149: the saved settings are read after the INIT_FUNCs; done at init, the mode that was ON came back greyed out */
    extern int config_loaded(void);
    while (!config_loaded()) msleep(50);
    if (rt_crop_sel >= 4 && rt_crop_sel <= 6) rt_crop_sel = RT_CROP_FULL;   /* v5.69: 2560/2880 left the RAW video menu */
    rr_mode_init();                    /* v5.142: one raw mode; before the switches are read below */
#endif
    for (;;)
    {
        msleep(250);
        tall4k_tick();                     /* v4.81: Taller 4K mode watcher (no task of its own: DryOS task limit) */
        fro_tick();                        /* v5.119: Fast readout watcher in normal 4K (same rule) */
        if (rr_mode == RR_M_4K && rr_t4_of() && !t4_pmode)
        {   /* v5.142: tall4k_r.c turned its size off (froze at the last switch): the mode goes OFF too, not back on at the next start */
            if (++t4_gone >= 2) { rr_mode = RR_M_OFF; rr_mode_sync(); t4_gone = 0; }
        }
        else t4_gone = 0;
        hfrtall_auto_force = rr_mode == RR_M_UNCROP;
        hfrtall_tick(rr_hfr_on ? rr_rows_sel() : 0, rr_hfr_on,   /* v5.67: HFR raw is its own switch; v5.142: 0 while off: turning it on counts as picking the set */
                      !rr_active && !rr_hfr_req && !rt_busy,   /* v5.60: HFR = lossless Direct always */
                     lv && lv_movie_select == LVMS_ENABLE_MOVIE);   /* v5.44: set in FHD movie (mode 7) or HFR standby, checks inside */
        hfrtall_canon_size(rr_canon_size_want(), rr_size_pick, !rr_active && !rr_hfr_req && !rt_busy && !RECORDING && lv && lv_movie_select == LVMS_ENABLE_MOVIE);
        hfrtall_canon_want(rr_canon_hfr_want(), rr_size_pick, !rr_active && !rr_hfr_req && !rt_busy && lv && lv_movie_select == LVMS_ENABLE_MOVIE);
        hfrtall_overlay_tick(gui_menu_shown(), tick);   /* v5.65: black bar over the light-blue band (HFR REC, centred) */
        caf_tick(rr_mode == RR_M_UNCROP && rr_caf_on, !rr_active && !rr_hfr_req && !rt_busy && lv && lv_movie_select == LVMS_ENABLE_MOVIE, gui_menu_shown(), tick);   /* v5.148 */
        if (rr_h33_on && !rr_active && !rr_hfr_req && rr_h33_restore())   /* v5.42: Canon was still in mode 9 at the clip end */
            rr_hfr_bc("t=%d HFR rows: Canon's 3x5 words restored after Canon left mode 9\n", get_ms_clock());
        if (++tick % 4 == 0 && !rr_active && !rt_osd_run && !rt_busy && (rr_diag || sp_mode)) rr_key_flush();   /* no card writes of ours during a recording; v18: key log only with REC diagnostics; v20: or silent pictures on */
        int on = rr_active || rt_osd_run || sp_active;
        if (!on) { x_ms_last = 0; x_rate = 0; }       /* v4.26 */
        if (!on) { if (shown) { rr_meter_layout(); bmp_fill(RR_STATUS_BG, 8, RR_STATUS_Y, RR_STATUS_CLEAR_W, 30); shown = 0; last[0] = 0; } continue; }
        if (tick % 4 == 0 && c_crxd == 1 && rr_active && rr_t0_ms && !rr_stop)   /* v4.32b: 1 line/s while recording Direct (freeze hunt) */
            rt_bc("t=%d fr %d busy %d late %d stg %d xe %d share %d fail %d lost %d cp %d/%d enc %d free %d wait %d kb %d werr %d\n",
                  get_ms_clock(), x_frames, x_dbusy, x_late, x_stage, xe_busy, xe_f64, xe_fail, x_cp_lost, x_last_cp, x_cp_max,
                  x_enc_max, x_last_fr, x_wait_ms, x_kb, w_err);
        if (gui_menu_shown() || (tick % 4 && !sp_active)) continue;   /* v20: silent status every 250 ms */
        char t[40];
        if (c_crx && !sp_active)        /* v4.26: compressed data rate over the last ~1 s (also while pre-record is armed) */
        {
            uint32_t now = get_ms_clock(), kb = x_kb;
            if (!x_ms_last || kb < x_kb_last) { x_ms_last = now; x_kb_last = kb; }
            else if (now - x_ms_last >= 900) { x_rate = (kb - x_kb_last) * 1000 / (now - x_ms_last) / 1024; x_ms_last = now; x_kb_last = kb; }
        }
        uint32_t s_rec = !rr_t0_ms ? 0 : (get_ms_clock() - rr_t0_ms) / 1000;
        int red = rr_t0_ms && !rr_stop;
        if (sp_active)
        {
            red = sp_ready && sp_trig;
            if (sp_ready && sp_trig) snprintf(t, sizeof(t), " SILENT %d ", sp_kept);
            else if (sp_ready) snprintf(t, sizeof(t), " SILENT ready %db ", c_bpp);
            else if (sp_kept) snprintf(t, sizeof(t), " saving %d/%d ", sp_saved, sp_kept);
            else snprintf(t, sizeof(t), " SILENT arming ");
        }
        else if (rr_stop) snprintf(t, sizeof(t), " stopping... ");
        else if (rr_pre) snprintf(t, sizeof(t), " PRE-REC %d.%ds ", rr_pre_ms[rr_pre_sel & 3] / 1000, rr_pre_ms[rr_pre_sel & 3] / 100 % 10);   /* v4.8 */
        else if (rr_hfr_wait) snprintf(t, sizeof(t), rr_solo_clip ? " HFR: switching " : " HFR: waiting for Canon ");   /* v5.29; v5.103 */
        else if (!rr_t0_ms) snprintf(t, sizeof(t), " raw: starting ");
        else if (c_hfr && rr_hfr_req) snprintf(t, sizeof(t), " HFR %02d:%02d %dfr -%d %dMB/s ", s_rec / 60, s_rec % 60, x_frames,
                                               drops + missed, x_rate);   /* v5.29: frames compressed, lost */
        else if (c_crx) snprintf(t, sizeof(t), " REC %02d:%02d LL%d %dMB/s ", s_rec / 60, s_rec % 60, c_bpp, x_rate);   /* v4.26: lossless: compressed rate instead of the size */
        else snprintf(t, sizeof(t), " REC %02d:%02d %dx%d %db ", s_rec / 60, s_rec % 60, c_cw, c_ch, c_bpp);   /* v18: + size */
        if (shown && !strcmp(t, last)) continue;
        if (shown && strlen(t) != strlen(last)) { rr_meter_layout(); bmp_fill(RR_STATUS_BG, 8, RR_STATUS_Y, RR_STATUS_CLEAR_W, 30); }
        bmp_printf(FONT(FONT_MED, COLOR_WHITE, red ? COLOR_RED : COLOR_BLACK), 8, RR_STATUS_Y, "%s", t);
        snprintf(last, sizeof(last), "%s", t);
        shown = 1;
    }
}

/* v16.1 key log: v16 on the camera let REC through to Canon. is_movie_mode() looks wrong on the R
 * (shooting_mode == 0x14; v10 logged movie=0 in movie mode), so the movie check is gone; and every
 * button event (not Canon's 0x9D info events) is logged with the state, flushed to ML/RRKEYS.TXT. */
struct rr_key { uint32_t t_ms; int16_t param; uint8_t lv, menu, movie, taken; uint16_t smode; uint8_t rec, sp; };   /* v20: sp = silent session bits */
#define RR_NKEY 128
static struct rr_key *rr_keys;          /* v5.117: RR_NKEY entries, malloc'd at the first key (was 2 KB of bss = Canon's heap) */
static volatile uint32_t rr_nkey;       /* total logged; ring index = n % RR_NKEY */
static uint32_t rr_nkey_flushed;

static int rr_key_log(int param, int taken)
{
    static uint32_t t85;                /* v3.8: a held full press sends 0x85 every ~100 ms: log 2 per second */
    if (param == 0x85)
    {
        uint32_t t = get_ms_clock();
        if (t - t85 < 500) return taken ? 0 : 1;
        t85 = t;
    }
    if (!rr_keys) rr_keys = malloc(RR_NKEY * sizeof(*rr_keys));
    if (!rr_keys) return taken ? 0 : 1;
    uint32_t n = rr_nkey;
    struct rr_key *k = &rr_keys[n % RR_NKEY];
    k->t_ms = get_ms_clock(); k->param = param; k->lv = lv ? 1 : 0; k->menu = gui_menu_shown() ? 1 : 0;
    k->movie = is_movie_mode() ? 1 : 0; k->taken = taken; k->smode = shooting_mode; k->rec = RECORDING ? 1 : 0;
    k->sp = (sp_active ? 1 : 0) | (sp_ready ? 2 : 0) | (sp_trig ? 4 : 0) | (lv_movie_select == LVMS_ENABLE_MOVIE ? 8 : 0) | (sp_half ? 0x10 : 0);
    rr_nkey = n + 1;
    return taken ? 0 : 1;
}

static void rr_key_flush(void)
{
    uint32_t n = rr_nkey;
    if (n == rr_nkey_flushed || !rr_keys) return;
    if (n - rr_nkey_flushed > RR_NKEY) rr_nkey_flushed = n - RR_NKEY;
    const int cap = RR_NKEY * 128;
    char *b = malloc(cap);
    if (!b) return;
    int len = 0;
    for (; rr_nkey_flushed < n && len < cap - 128; rr_nkey_flushed++)
    {
        struct rr_key *k = &rr_keys[rr_nkey_flushed % RR_NKEY];
        int w = snprintf(b + len, cap - len, "t=%d ev=%02x lv=%d menu=%d movie=%d shooting_mode=%d canon_rec=%d rec_switch=%d silent=%d sp=%x -> %s\n",
                         k->t_ms, k->param & 0xFFFF, k->lv, k->menu, k->movie, k->smode, k->rec, rr_on, sp_mode, k->sp, k->taken ? "TAKEN" : "passed");
        if (w > 0) len += MIN(w, cap - len - 1);
    }
    FILE *f = FIO_CreateFileOrAppend("ML/RRKEYS.TXT");
    if (f) { FIO_WriteFile(f, b, len); FIO_CloseFile(f); }
    free(b);
}

/* ---- v20: LV silent pictures: keys, session start, watcher, timed test ----
 * Shutter on the R (camera key log, v3.7 test 2026-10-30): half-press = 0x85 0x85 0x81 0x7D, half release = 0x82 0x7E.
 * The full press has NO code of its own: while it is held Canon sends a lone 0x85 about every 100 ms (0x85 also comes
 * right before every other key's code, so a lone 0x85 is one not followed by another code). Full press = 2 lone 0x85
 * within 250 ms while the half-press is held; its end = 0x7E, or no 0x85 for 250 ms (sp_frame / sp_watch_task).
 * 0x81/0x82 come with every half-press, so AF-ON can't be a separate trigger.
 * Half-press arms a session (~2 s: LV raw on, survey, memory), the full press held = frames kept, its release ends the
 * session (then the DNGs are written); a half release without a full press cancels. All shutter events still go to
 * Canon (AF; the full press does nothing in movie mode). REC is taken during a session. */
#define SP_KEY_HALF     0x7D
#define SP_KEY_UNHALF   0x7E
#define SP_KEY_TICK     0x85
#define SP_PND          "ML/SETTINGS/SPARM.PND"   /* Arm = Always session running (see sp_watch_task) */

static int sp_movie_lv(void) { return lv && lv_movie_select == LVMS_ENABLE_MOVIE && !gui_menu_shown(); }

static void sp_task(void *unused)
{
    rt_task(0);                         /* synchronous; clears rt_busy */
    r_refresh_hold = 0;                 /* any exit path */
    if (is_file(SP_PND)) FIO_RemoveFile(SP_PND);     /* session finished normally */
    if (sp_half && get_ms_clock() - sp_t85 < SP_TICK_GAP_MS) sp_wait_rel = 1;   /* memory full while held */
    sp_active = 0; sp_ready = 0; sp_trig = 0; sp_end = 0; sp_rel = 0;   /* key log: rr_status_task flushes it once idle */
}

static void sp_mark_press(void) { sp_press_us = rt_us(); LoadCalendarFromRTC(&sp_tm); }

/* claim the engine and start a session; trig = the trigger is already held */
static int sp_try_start(int trig)
{
    uint32_t old = cli();
    int ok = !rt_busy && !sp_active;    /* sp_active: the last session's task is still finishing */
    if (ok) rt_busy = 1;
    sei(old);
    if (!ok) return 0;
    sp_end = 0; sp_rel = 0; sp_ready = 0; sp_trig = 0; sp_kept = sp_saved = sp_pre_kept = 0;   /* status: no stale counts */
    if (trig) { sp_mark_press(); sp_trig = 1; }
    sp_active = 1;
    rt_last[0] = 0;
    task_create("sp_task", 0x1e, 0x2000, sp_task, 0);
    return 1;
}

/* -1: not a silent-picture key; else 0 = taken, 1 = passed to Canon */
static int sp_keys(int p)
{
    uint32_t now = get_ms_clock();
    if (p == SP_KEY_TICK)
    {
        if (sp_half)
        {
            sp_n85 = (sp_n85 && now - sp_t85 < SP_TICK_GAP_MS) ? sp_n85 + 1 : 1;
            sp_t85 = now;
            if (sp_n85 >= 2)            /* full press held */
            {
                if (sp_active) { if (!sp_end && !sp_trig) { sp_mark_press(); sp_trig = 1; } }
                else if (sp_mode && !rt_busy && !sp_wait_rel && sp_movie_lv()) sp_try_start(1);
            }
        }
        return 1;
    }
    sp_n85 = 0;                         /* the 0x85 before this one belonged to this key */
    if (p == SP_KEY_HALF)
    {
        sp_half = 1;
        if (sp_mode && sp_arm_sel == 0 && !sp_active && !rt_busy && sp_movie_lv()) sp_try_start(0);
        return 1;
    }
    if (p == SP_KEY_UNHALF)
    {
        sp_half = 0; sp_wait_rel = 0;
        if (sp_active && sp_trig && !sp_sim) sp_rel = 1;                       /* sp_frame ends it after >= 1 kept frame */
        else if (sp_active && !sp_trig && !sp_sim && sp_arm_sel == 0) sp_end = 1;   /* released without a picture */
        return 1;
    }
    if (sp_active && p == RR_KEY_REC_PRESS)
    {
        if (!sp_trig) sp_end = 1;
        return 0;
    }
    return -1;
}

/* every 200 ms: cancel an armed session when live view / movie mode / the closed ML menu is gone; Arm = Always
 * starts a session after 1 s of movie LV with nothing else running. Always-armed sessions leave a marker file while
 * they run: if one is still there at boot, the last one never finished (freeze?), so Arm goes back to Half-press. */
static void sp_watch_task(void *unused)
{
    extern int ml_started;
    int ok_ms = 0;
    while (!ml_started) msleep(100);
    msleep(3000);                       /* config loaded by now */
    if (is_file(SP_PND))
    {
        FIO_RemoveFile(SP_PND);
        if (sp_arm_sel) { sp_arm_sel = 0; NotifyBox(6000, "LV silent: last armed session did not finish; Arm = Half-press"); }
    }
    for (;;)
    {
        msleep(200);
        int mlv = sp_movie_lv() && DISPLAY_IS_ON;
        sp_check_tick_end();
        if (!mlv) sp_half = 0;          /* a release may have gone to the ML menu or Canon's */
        if (sp_wait_rel && (!sp_half || get_ms_clock() - sp_t85 > SP_TICK_GAP_MS)) sp_wait_rel = 0;
        if (sp_active && !sp_trig && !sp_end && (!mlv || (!sp_mode && !sp_sim))) sp_end = 1;
        if (sp_mode && sp_arm_sel == 1 && mlv && !rt_busy && !sp_active && !sp_sim) ok_ms += 200; else ok_ms = 0;
        if (ok_ms >= 1000)
        {
            ok_ms = 0;
            FILE *f = FIO_CreateFile(SP_PND);
            if (f) FIO_CloseFile(f);
            if (!sp_try_start(0)) FIO_RemoveFile(SP_PND);
        }
    }
}

/* Debug: timed test without any key (arm, ~1-2 s, trigger held 1 s, release). Opening the ML menu cancels it. */
static void sp_sim_task(void *unused)
{
    for (int i = 0; i < 300 && gui_menu_shown(); i++) msleep(100);
    msleep(1000);
    if (!sp_movie_lv() || !sp_try_start(0)) { NotifyBox(4000, "Silent test: needs movie-mode live view, ML menu closed"); sp_sim = 0; return; }
    for (int i = 0; i < 150 && sp_active && !sp_ready && !sp_end; i++) msleep(100);
    if (sp_active && sp_ready && !sp_end)
    {
        msleep(sp_mode == 2 ? 2000 : 1000);
        if (sp_active && !sp_end) { sp_mark_press(); sp_trig = 1; }
        msleep(1000);
        sp_trig = 0; sp_end = 1;
    }
    else sp_end = 1;
    while (sp_active) msleep(100);
    sp_sim = 0;
}

static void sp_sim_select(void *priv, int delta)
{
    if (sp_sim || rt_busy) return;
    if (!sp_mode) { NotifyBox(3000, "Set LV silent pictures to Burst or Pre-capture first"); return; }
    sp_sim = 1;
    task_create("sp_sim", 0x1e, 0x1000, sp_sim_task, 0);
}

extern int tall4k_keys(int k);          /* v4.79 tall4k_r.c: Taller 4K mode key guard */
extern int t4_pmode;                     /* v4.85 tall4k_r.c: 4K frame height (CONFIG_INT t4.mode); v5.67: Movie > 4K tall/wide (R) */
int rawrec_on(void) { return rr_on || t4_pmode; }   /* v5.67: tall4k_r.c's "raw recorder on": 4K tall/wide (R) is its own switch */
int rawvideo_on(void) { return rr_on && rr_mode != RR_M_1080; }   /* v5.119: fastro_r.c (Fast readout in normal 4K); v5.144: 1080p raw ends the hold, Canon goes to FHD */
/* v5.29: REC events in Canon's HFR mode: 1 = HFR standby (the press arms an HFR clip), 2 = Canon's HFR REC runs or an HFR
 * clip is going (the press stops it), 0 = not HFR (REC as before). In HFR every REC event goes to Canon. */
static int rr_hfr_keys(void)
{
    if (!rr_hfr_on) return 0;
    if (rr_active || rr_hfr_req) return rr_hfr_req ? 2 : 0;   /* rr_hfr_req: from the press until rr_task ends */
    if (rr_hfr_standby_now()) return 1;
    if (RR_SMODE() == 9 && rr_hfr_slot_ok(RR_SLOT())) return 2;
    return 0;
}
static void rr_rows_box(void)
{
    const char *st = hfrtall_state();
    NotifyBox(4000, "%s not ready:\n%s", rr_mode == RR_M_UNCROP ? "4K uncropped" : "HFR rows", st[0] ? st : "turn it off and on");
}
int handle_rawrec_keys(struct event *event)
{
    int p0 = event->param;
    if (p0 != 0x9D && (!fro_keys(p0) || !tall4k_keys(p0))) return 0;   /* v5.119: Fast readout switch / hold first */
    if ((sp_mode || sp_active) && p0 != 0x9D)  /* v20: silent-picture keys first; every key is logged while it's on */
    {
        int r = sp_keys(p0);
        if (r >= 0) return rr_key_log(p0, !r);
        if (!rr_on && !rr_hfr_on && !t4_pmode) return rr_key_log(p0, 0);
    }
    if (!rr_on && !rr_hfr_on && !t4_pmode) return 1;   /* v5.67: RAW video (R), HFR raw (R), 4K tall/wide (R): one at a time */
    int p = event->param;
    if (caf_key(p)) return rr_key_log(p, 1);    /* v5.146: half-press / AF-ON in an uncropped clip = ML's contrast AF */
    if (p == 0x9D) return 1;            /* GMT_OLC_INFO_CHANGED: Canon-internal, frequent */
    if (p != RR_KEY_REC_PRESS && p != RR_KEY_REC_NOTIFY && p != RR_KEY_REC_UNPRESS) return rr_key_log(p, 0);
    if (!lv || gui_menu_shown()) return rr_key_log(p, 0);
    int hfr = lv_movie_select == LVMS_ENABLE_MOVIE ? rr_hfr_keys() : 0;
    if (rr_mode > 0 && lv_movie_select == LVMS_ENABLE_MOVIE && !hfr && !rr_active && !rt_busy && !RECORDING && !tall4k_active())
    {   /* v5.142 (riz): Canon set for another mode: say what to change, record nothing (neither raw nor Canon's MP4) */
        int fc, k4 = rr_cm_class(RR_SMODE(), RR_SLOT(), &fc);
        const char *need = rr_canon_need(rr_mode, k4, fc, RR_SMODE() == 8);
        if (hfrtall_size_busy()) need = "Setting Canon's movie size, wait";   /* v5.144 */
        if (!need && rr_hfr_on) need = "Not ready, wait";
        if (need)
        {
            if (p == RR_KEY_REC_PRESS) NotifyBox(4000, "%s:\n%s", rr_mode_name(rr_mode), need);
            return rr_key_log(p, 1);
        }
    }
    if (hfr && (rr_solo_clip || (hfr == 1 && rr_solo_sel() && !rr_active && !rt_busy)))
    {
        /* v5.103 Raw only: every REC event stays with ML (Canon never records); ML switches to the HFR readout */
        if (p != RR_KEY_REC_PRESS) return rr_key_log(p, RECORDING ? 0 : 1);
        if (rr_active || rr_solo_clip) { rr_stop = 1; return rr_key_log(p, 1); }
        if (!hfrtall_alt_ok())          /* v5.105: every HFR rows setting in Raw only; standby must match it (as Canon REC) */
        {
            NotifyBox(4000, hfrtall_auto_busy() ? "HFR rows: ML is restarting HFR, wait" : "HFR rows: Canon HFR off, then on");
            return rr_key_log(p, 1);
        }
        if (rr_rows_sel() >= 13 && !hfrtall_applied())
        {   /* v5.133: not re-applied after a power-on: v5.132 recorded Canon's 786 rows here without a word */
            rr_rows_box();
            return rr_key_log(p, 1);
        }
        const char *why = hfrsolo_gates();
        if (why) { NotifyBox(4000, "HFR: %s", why); return rr_key_log(p, 1); }
        rt_busy = 1; rr_hfr_req = 1; rr_solo_clip = 1;
        hfrtall_hb_start();             /* v5.105: taller set: 'finished a REC' bookkeeping (boot resume), as Canon REC */
        /* v5.105: 3x3 top / centred words go in before ML's mode change, as before Canon's (its 8 -> 9 rebuild sends k2);
         * rr_task puts Canon's back once the camera is out of mode 9. Taller sets are already applied in standby. */
        rr_h33_res = RR_H33_WORDS(rr_rows_sel()) ? rr_h33_apply(rr_rows_sel()) : 0;
        task_create("rr_task", 0x1e, 0x2000, rr_task, 0);
        return rr_key_log(p, 1);
    }
    if (hfr)                            /* v5.29: Canon HFR: REC is Canon's; the press also arms / stops the raw clip */
    {
        if (p == RR_KEY_REC_PRESS)
        {
            if (rr_active) rr_stop = 1;     /* Canon stops too; the clip also ends when Canon leaves mode 9 */
            else if (hfr == 1 && !rt_busy && !hfrtall_alt_ok())
            {
                /* v5.44: standby was built for another height than Canon would switch to (v5.43 froze this way);
                 * v5.60: say so plainly, and that ML is on it when Auto Canon HFR is still switching */
                NotifyBox(4000, hfrtall_auto_busy() ? "HFR rows: ML is restarting HFR, wait" : "HFR rows: Canon HFR off, then on");
                return rr_key_log(p, 1);
            }
            else if (hfr == 1 && !rt_busy && rr_rows_sel() >= 13 && !hfrtall_applied())
            {   /* v5.133: as in Raw only */
                rr_rows_box();
                return rr_key_log(p, 1);
            }
            else if (hfr == 1 && !rt_busy)
            {
                rt_busy = 1; rr_hfr_req = 1;
                hfrtall_hb_start();             /* v5.46: heartbeat log + LED from the press (taller set applied only) */
                rr_h33_res = RR_H33_WORDS(rr_rows_sel()) ? rr_h33_apply(rr_rows_sel()) : 0;   /* v5.42: before Canon sees the press (its 8 -> 9 rebuild sends k2); v5.43: 3-5 applied in standby (hfrtall) */
                task_create("rr_task", 0x1e, 0x2000, rr_task, 0);
            }
        }
        return rr_key_log(p, 0);
    }
    if (!rr_on && !t4_pmode) return rr_key_log(p, 0);   /* v5.67: HFR raw only: outside Canon HFR the REC button is Canon's */
    if (!rr_on && !tall4k_active() && !rr_active && p == RR_KEY_REC_PRESS)
    {   /* v5.67: 4K tall/wide (R) ON but the taller frame isn't held: no normal-4K raw clip, no Canon clip either */
        NotifyBox(3000, "4K raw cropped: size not ready,\nsee the ML menu");
        return rr_key_log(p, 1);
    }
    if (p != RR_KEY_REC_PRESS) return rr_key_log(p, RECORDING ? 0 : 1);  /* if Canon records anyway, let its notices through */
    if (rr_active) { if (rr_pre) rr_pre_trig = 1; else rr_stop = 1; return rr_key_log(p, 1); }   /* v4.8: armed: 2nd press records */
    if (rt_busy) return rr_key_log(p, 1);   /* a test run is going: ignore, but don't start Canon recording either */
    rt_busy = 1;
    task_create("rr_task", 0x1e, 0x2000, rr_task, 0);
    return rr_key_log(p, 1);
}

/* ---- v14 pack test (v14.1 settings) ----
 * Static RE (notes lv-survey.md, "Pixel packing control"): port 3 (MEM1) has pack
 * unit 2 (mmio 0xD0422200); its config word at +0x24 is composed by 0xE0537416
 * from 5 fields in the Mem1Path struct at +0x64 (Canon default {0, 1, 2, 1, 0}):
 * reg = f1<<20 | f4<<16 | f0<<8 | f2<<4 | f3. Canon re-applies the struct to the
 * register every frame (FUN_e0638b7a, confirmed on camera by v14).
 * v14 result: f1 and f4 don't change the bit order. v14.1 tries:
 *   f3 = 0 (bit 0, cleared by Canon's lv_set_mm), still 14-bit;
 *   f2 = 1 / 0 (hypothesis: 12 / 10-bit). The port-3 line length comes from the
 *   same struct: xsize = (width * 14) >> 3 with width = +0x18 in this mode, so the
 *   width field is set to a value giving exactly w*12/8 (w*10/8) bytes. Canon
 *   applies both from the struct in the same per-frame call, so they stay
 *   consistent; the two words are written with interrupts off.
 * Each setting: wait, check the band still changes (DMA not stalled), copy 16
 * lines (at the setting's line length), log. Struct restored at the end.
 * Output: ML/PACKTEST.BIN ("PKT2" header + band per setting). */
#define PK_CFG      (RT_PATH + 0x64)    /* 5 words */
#define PK_WSRC     (RT_PATH + 0x18)    /* width used for port-3 xsize in this mode */
#define PK_REG      0xD0422224u         /* pack unit 2 config */
#define PK_MASK     0x00130131u
#define PK_ROWS     16
#define PK_FILE     "ML/PACKTEST.BIN"

static uint32_t pk_compose(const uint32_t *f)
{
    return (f[1] & 1) << 20 | (f[4] & 3) << 16 | (f[0] & 1) << 8 | (f[2] & 3) << 4 | (f[3] & 1);
}

struct pk_hdr
{
    char magic[4];                      /* "PKT2" */
    uint32_t idx, f1, f4, reg_before, reg_set, reg_after, w, h, pitch, row0, rows, t_ms;
    uint32_t f2, f3, bpp, wsrc, changing;
};

static uint32_t pk_hash(const uint8_t *p, int n)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i += 4) h = (h ^ *(const uint32_t *)(p + i)) * 16777619u;
    return h;
}

#if defined(R_TESTS) || defined(RT_HOST)   /* v4.88 cleanup: Debug test tool, not built in the camera build */
static void rt_pack_task(void *unused)
{
    static const struct { uint8_t f2, f3, bpp; } combos[] = {   /* first = Canon's default */
        { 2, 1, 14 }, { 2, 0, 14 }, { 1, 1, 12 }, { 0, 1, 10 },
    };
    rt_logbuf = malloc(RT_LOGLEN);
    rt_loglen = 0;
    uint8_t *band = 0;
    FILE *f = 0;
    int lv_raw = 0, changed = 0, nb = 0;
    uint32_t orig[5], reg0 = 0, w0 = 0;
    if (!rt_logbuf) { NotifyBox(6000, "Pack test: out of memory"); goto out; }
    rt_printf("start v14.1 pack test: t=%d lv=%d\n", get_ms_clock(), lv ? 1 : 0);
    if (!lv) { rt_printf("no live view, abort\n"); snprintf(rt_last, sizeof(rt_last), "pack: no LV"); goto done; }

    call("lv_save_raw", 1);
    lv_raw = 1;
    msleep(500);
    m1_w = MEM(RT_PATH + 0x10); m1_h = MEM(RT_PATH + 0x14);
    uint32_t a = MEM(RT_PATH + 0x58);
    pitch = m1_w * 14 / 8;
    ubuf = RT_BUF | RT_UNC;
    rt_printf("M1 w=%d h=%d addr=%08x pitch=%d; mode %d, flag+0x28 %d, w/h sources +0x18 %d/%d +0x20 %d/%d +0x2c %d/%d +0x34 %d/%d\n",
              m1_w, m1_h, a, pitch, MEM(RT_PATH), MEM(RT_PATH + 0x28), MEM(RT_PATH + 0x18), MEM(RT_PATH + 0x1c),
              MEM(RT_PATH + 0x20), MEM(RT_PATH + 0x24), MEM(RT_PATH + 0x2c), MEM(RT_PATH + 0x30), MEM(RT_PATH + 0x34),
              MEM(RT_PATH + 0x38));
    if (!m1_w || !m1_h || pitch * m1_h > RT_BUFLEN || (a & ~RT_UNC) != RT_BUF || m1_h < 64)
    { rt_printf("MEM1 not active or size unexpected, abort\n"); snprintf(rt_last, sizeof(rt_last), "pack: no LV raw"); goto done; }

    for (int i = 0; i < 5; i++) orig[i] = MEM(PK_CFG + 4 * i);
    reg0 = MEM(PK_REG);
    w0 = MEM(PK_WSRC);
    rt_printf("pack cfg {%d,%d,%d,%d,%d} -> composed %08x; unit reg %08x (masked %08x)\n", orig[0], orig[1], orig[2],
              orig[3], orig[4], pk_compose(orig), reg0, reg0 & PK_MASK);
    if (orig[0] != 0 || orig[1] != 1 || orig[2] != 2 || orig[3] != 1 || orig[4] != 0)
    { rt_printf("cfg is not Canon's default {0,1,2,1,0}: not touching it, abort\n"); snprintf(rt_last, sizeof(rt_last), "pack: cfg unexpected"); goto done; }
    /* the width trick needs: this mode takes w/h from +0x18/+0x1c (FUN_e0638b7a: mode < 0x14 and not the
     * alternate source), and that equals the active width */
    uint32_t md = MEM(RT_PATH);
    int wsrc_ok = md < 0x14 && (MEM(RT_PATH + 0x28) == 0 || (md != 0xb && md != 0xf && md != 9)) && w0 == m1_w;
    rt_printf("width source +0x18 = %d: %s\n", w0, wsrc_ok ? "usable for 12/10-bit line length" : "NOT usable, 14-bit settings only");

    band = malloc(PK_ROWS * pitch);
    f = FIO_CreateFile(PK_FILE);
    if (!band || !f) { rt_printf("no buffer/file, abort\n"); snprintf(rt_last, sizeof(rt_last), "pack: no buffer"); goto done; }
    uint32_t row0 = (m1_h / 2) & ~1;
    rt_flush();

    for (int c = 0; c <= COUNT(combos); c++)
    {
        int restore = c == COUNT(combos);
        int bpp = restore ? 14 : combos[c].bpp;
        uint32_t f2 = restore ? orig[2] : combos[c].f2, f3 = restore ? orig[3] : combos[c].f3;
        uint32_t lb = m1_w * bpp / 8, wset = w0;
        if (bpp != 14)
        {
            if (!wsrc_ok) { rt_printf("setting %d (%d-bit): skipped\n", c, bpp); continue; }
            wset = (lb * 8 + 13) / 14;
            if (((wset * 14) >> 3) != lb || (m1_w * bpp) % 8)
            { rt_printf("setting %d (%d-bit): no width gives %d bytes, skipped\n", c, bpp, lb); continue; }
        }
        uint32_t rb = MEM(PK_REG);
        uint32_t old = cli();
        MEM(PK_WSRC) = wset;
        MEM(PK_CFG + 8) = f2;
        MEM(PK_CFG + 12) = f3;
        sei(old);
        changed = 1;
        uint32_t cfg[5] = { orig[0], orig[1], f2, f3, orig[4] };
        msleep(250);                    /* ~7 frames at 29.97p */
        uint32_t ra = MEM(PK_REG);
        uint32_t src = ubuf + row0 * lb;
        uint32_t h1 = pk_hash((uint8_t *)src, PK_ROWS * lb);
        msleep(120);
        uint32_t h2 = pk_hash((uint8_t *)src, PK_ROWS * lb);
        memcpy(band, (void *)src, PK_ROWS * lb);
        struct pk_hdr h = { { 'P', 'K', 'T', '2' }, c, cfg[1], cfg[4], rb, (rb & ~PK_MASK) | pk_compose(cfg), ra, m1_w,
                            m1_h, lb, row0, PK_ROWS, get_ms_clock(), f2, f3, bpp, wset, h1 != h2 };
        FIO_WriteFile(f, &h, sizeof(h));
        FIO_WriteFile(f, band, PK_ROWS * lb);
        nb++;
        rt_printf("band %d: f2=%d f3=%d (%d-bit test%s), width field %d -> line %d bytes; reg before %08x after 250 ms %08x "
                  "(expected %08x); M1 w now %d; frames %s\n", c, f2, f3, bpp, restore ? ", restored" : "", wset, lb, rb,
                  ra, h.reg_set, MEM(RT_PATH + 0x10), h1 != h2 ? "updating" : "NOT updating (stalled?)");
        rt_flush();
        if (restore) changed = 0;
    }
    snprintf(rt_last, sizeof(rt_last), "pack: %d bands", nb);

done:
    if (changed)                        /* aborted mid-way: put Canon's values back */
    {
        uint32_t old = cli();
        MEM(PK_WSRC) = w0; MEM(PK_CFG + 8) = orig[2]; MEM(PK_CFG + 12) = orig[3];
        sei(old);
        rt_printf("restored cfg after an abort\n");
    }
    if (reg0) rt_printf("final: unit reg %08x (start %08x), width field %d (start %d), M1 w %d\n", MEM(PK_REG), reg0,
                        MEM(PK_WSRC), w0, MEM(RT_PATH + 0x10));
    if (f) FIO_CloseFile(f);
    if (band) free(band);
    if (lv_raw) call("lv_save_raw", 0);
    rt_printf("pack test done t=%d: %s\n", get_ms_clock(), rt_last);
    rt_flush();
    rt_copy_file(PK_FILE, "DCIM/100EOS_R/RTPK0998.JPG");
    rt_copy_file("ML/RECTEST.TXT", "DCIM/100EOS_R/RTLG0997.JPG");
    NotifyBox(8000, "Pack test: DONE %s", rt_last);
out:
    if (rt_logbuf) free(rt_logbuf);
    rt_logbuf = 0;
    info_led_blink(3, 100, 100);
    rt_busy = 0;
}

static MENU_SELECT_FUNC(rt_pack_select)
{
    if (rt_busy) return;
    rt_busy = 1;
    rt_last[0] = 0;
    task_create("rt_pack", 0x1e, 0x2000, rt_pack_task, 0);
}

#endif
static MENU_SELECT_FUNC(rt_select)
{
    if (rt_busy) return;
    rt_busy = 1;
    rt_last[0] = 0;
    task_create("rt_task", 0x1e, 0x2000, rt_task, 0);
}

static MENU_UPDATE_FUNC(rt_update)
{
    if (rt_busy) MENU_SET_VALUE("running...");
    else if (rt_last[0]) MENU_SET_VALUE("%s", rt_last);
    else MENU_SET_VALUE("%d runs", rt_runs);
}

/* ---- v18: Movie > RAW video (R): the user front end for REC-button clips ---- */
static int rr_ctx;                       /* v5.142: raw mode whose submenu is drawn / edited (RR_CTX), 0 = the live mode */
/* data rate in MiB/s x10 at 23.976p (fps30 = 0) or 29.97p; full frame = the FHD frame (4K full can't be recorded) */
static uint32_t rr_rate10(int sel, int bpp, int ll, int fps30)   /* v5.118: ll = the compression REC uses */
{
    uint32_t w = rt_crop_wh[sel][0], h = rt_crop_wh[sel][1];
    if (!w) { w = rr_ctx == RR_M_4K ? 4256 : 2304; h = rr_ctx == RR_M_4K ? 2214 : 1290; }
    uint64_t b = (uint64_t)w * h * bpp / 8;
    if (ll) b = (uint64_t)w * h * (bpp == 10 ? 449 : bpp == 12 ? 645 : 844) / 800;   /* v4.25: lossless, typical scene */
    return (uint32_t)(b * 10 * (fps30 ? 30000 : 24000) / 1001 / (1024 * 1024));
}

extern int romremap_probe_op;            /* v5.68 romremap_r.c: cpu1 probe cache op (research A/B) */
extern int t4_guide;                     /* v5.09 tall4k_r.c: frame guide position (CONFIG_INT t4.guide) */
extern MENU_UPDATE_FUNC(tall4k_height_update);
extern int t4_view;                      /* v5.14 tall4k_r.c: screen view (CONFIG_INT t4.view) */
extern MENU_UPDATE_FUNC(tall4k_view_update);
#ifdef RT_RESEARCH
extern int t4_ogv;                       /* v5.72 tall4k_r.c: Open gate view test (plain int, research) */
extern MENU_UPDATE_FUNC(tall4k_ogv_update);
extern int t4_ogbar;                     /* v5.73 tall4k_r.c: Fit side bar width choice (plain int, research) */
extern int t4_ogs;                       /* v5.74 tall4k_r.c: 3:2 screen test stage (plain int, research) */
extern int t4_evft;                      /* v5.93 tall4k_r.c: EVF 3:2 test (plain int, research) */
extern MENU_UPDATE_FUNC(tall4k_ogs_update);
extern int t4_wlt;                       /* v5.79 tall4k_r.c: Wide view test (plain int, research) */
extern MENU_UPDATE_FUNC(tall4k_wlt_update);
#endif
/* v5.29: Canon's HFR movie mode is set (menu lines): the Mem1Path alt-size words of the HFR path build. Not m_SensorMode:
 * Canon may change live engine state while the ML menu is open (skill rule), the path's config words stay. */
static int rr_hfr_menu_mode(void)
{
    return MEM(RT_PATH + 0x28) == 1 && MEM(RT_PATH + 0x20) == RR_HFR_W && MEM(RT_PATH + 0x24) >= RR_HFR_H && MEM(RT_PATH + 0x24) <= RR_HFR_HMAX;
}
/* v5.142 (riz): Movie > 1080p raw / 4K raw cropped / 4K raw uncropped / HFR: turning one on turns the others off */
static int rr_mode_locked(void)
{
    if (!rr_active && !rr_hfr_req && !rt_busy) return 0;
    NotifyBox(2000, "Stop recording first");
    return 1;
}
static void rr_mode_toggle(int m)
{
    if (rr_mode_locked()) return;
    rr_mode = rr_mode == m ? RR_M_OFF : m;
    rr_size_pick++;
    rr_mode_sync();
}
static MENU_SELECT_FUNC(rr_1080_select)   { rr_mode_toggle(RR_M_1080); }
static MENU_SELECT_FUNC(rr_4k_select)     { rr_mode_toggle(RR_M_4K); }
static MENU_SELECT_FUNC(rr_uncrop_select) { rr_mode_toggle(RR_M_UNCROP); }
static MENU_SELECT_FUNC(rr_hfr_select)    { rr_mode_toggle(RR_M_HFR); }
static int rr_wrap(int v, int delta, int max) { v += delta < 0 ? -1 : 1; return v < 0 ? max : v > max ? 0 : v; }
static MENU_SELECT_FUNC(rr_res1080_select) { if (!rr_mode_locked()) { rr_res1080 = rr_wrap(rr_res1080, delta, 3); rr_mode_sync(); } }
static MENU_SELECT_FUNC(rr_res4k_select)   { if (!rr_mode_locked()) { rr_res4k = rr_wrap(rr_res4k, delta, COUNT(rr_res4k_crop) - 1); rr_mode_sync(); } }
static int rr_cm_k4 = -1, rr_cm_fc = -1;   /* Canon movie size / rate, last read in movie LiveView with the ML menu closed */
static int rr_need_warn(struct menu_entry *entry, struct menu_display_info *info, int m)   /* Canon set for another mode: say so on the mode's line */
{
    const char *need = rr_canon_need(m, rr_cm_k4, rr_cm_fc, rr_hfr_menu_mode());
    if (need && m == rr_mode && hfrtall_size_busy()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Close the menu: ML sets Canon for this mode.");   /* v5.144 */
    else if (need) MENU_SET_WARNING(MENU_WARN_ADVICE, "%s.", need);
    return need != 0;
}
/* Classic menu style: a value that does not fit is drawn over the name, so the entry that is ON uses its short name */
static void rr_short_name(struct menu_display_info *info, int m)
{
#ifndef RT_HOST
    extern int menu_style;
    if (menu_style == 0) MENU_SET_NAME("%s", rr_mode_name(m));
#endif
}
static MENU_UPDATE_FUNC(rr_uncrop_update)
{
    if (rr_mode != RR_M_UNCROP) return;
    rr_short_name(info, RR_M_UNCROP);
    MENU_SET_VALUE("2240x3780, %d-bit", rt_fmt_bpp[rr_hfr_fmt()]);
    if (rr_active || rr_hfr_req) { MENU_SET_RINFO("REC"); return; }
    if (rr_need_warn(entry, info, RR_M_UNCROP)) return;
    const char *st = hfrtall_state();
    if (hfrtall_applied() == rr_rows_sel() && hfrtall_alt_ok())
        MENU_SET_WARNING(MENU_WARN_INFO, "Ready. %s, no audio. Stretch 3x sideways (MLV App does).", rr_unc_rate == 1 ? "25p" : "23.976p");
    else MENU_SET_WARNING(MENU_WARN_ADVICE, "Not ready: %s.", st[0] ? st : "close the menu and wait 5 s");
}
static MENU_UPDATE_FUNC(rr_hfr_update)
{
    if (rr_mode != RR_M_HFR) return;
    int bpp = rt_fmt_bpp[rr_hfr_fmt()];   /* v5.118: 14-bit is recorded as 12 */
    int cut = rr_cut_sel();                 /* v5.141 */
    MENU_SET_VALUE("%dx%d, %d-bit", cut == 1 ? 2240 : cut ? 2208 : 2304, (int)RR_HFR_ROWS() - (cut ? (int)rr_hfr_obt() : 0), bpp);
    if (rr_active || rr_hfr_req) { MENU_SET_RINFO("REC"); return; }
    if (rr_need_warn(entry, info, RR_M_HFR)) return;
    MENU_SET_WARNING(MENU_WARN_INFO, rr_solo_sel() ? "HFR: REC records raw only, no Canon MP4 (lossless, Direct)." :
                                                      "HFR: REC starts Canon 720p + raw (always lossless, Direct).");   /* v5.60; v5.103 */
}
/* v5.142: the 1080p raw and 4K raw cropped submenus share these entries; rr_ctx = whose submenu is drawn / edited (0: the
 * live mode). Rules and sizes follow that mode; the frame rate is Canon's current one when Canon is on that size, else 23.98p. */
static int rr_vk4(void) { return rr_ctx == RR_M_1080 ? 0 : rr_ctx == RR_M_4K ? 1 : rr_cm_k4; }
static int rr_vfc(void) { return !rr_ctx || (rr_cm_k4 == rr_vk4() && rr_cm_fc >= 0 && rr_cm_fc != RR_F60) ? rr_cm_fc : RR_F24; }
static int rr_vcrop(void) { return rr_ctx == RR_M_1080 ? rr_res1080 : rr_ctx == RR_M_4K ? rr_res4k_crop[rr_res4k] : rt_crop_sel; }
static int rr_vt4(void) { return rr_ctx == RR_M_4K ? rr_t4_of() : 0; }
/* v5.69 (riz): RAW video Resolution offers 1920x1080 / 1920x960 / 1920x800 / Full frame / 3840x2160 only; the 2560 and
 * 2880 crops (rt_crop_wh 4-6) stay for the research LV record test. Same config key, stepped over here.
 * v5.71: the menu entry edits its own index (camera v5.70: editing rt_crop_sel directly with no .choices made ML's
 * pickbox list the raw numbers 0-7); the select keeps rt_crop_sel (saved, read by the recorder) in step at once.
 * v5.118: Resolution, Compression and Bit depth list only the tested choices (rr_tested above) for the Canon size and
 * rate read in movie LiveView: each entry edits an index into its own list (struct rr_dyn, rebuilt by the update
 * function every time the entry is drawn), the select writes the saved setting. One choice left = an action entry:
 * SET says why. */
struct rr_dyn { int ui, n; int8_t val[5]; const char *name[5]; };
static struct rr_dyn rr_dcrx, rr_dfmt, rr_dhfmt;
static const char *rr_crx_names[] = { "OFF", "Lossless" };
static const char *rr_fmt_names[] = { "14-bit", "14-bit", "12-bit", "10-bit" };   /* by rt_fmt_sel */
static const char *rr_src_names[] = { "Copy", "Direct", "Direct+verify" };
static void rr_dyn_add(struct rr_dyn *d, int v, const char *name) { if (d->n < 5) { d->val[d->n] = v; d->name[d->n++] = name; } }
static void rr_dyn_apply(struct menu_entry *e, struct rr_dyn *d, int cur, int icon)
{
    d->ui = 0;
    for (int i = 0; i < d->n; i++) if (d->val[i] == cur) d->ui = i;
    e->choices = d->name;
    e->min = 0;
    e->max = MAX(d->n - 1, 0);
    e->icon_type = d->n <= 1 ? IT_ACTION : icon;    /* a single choice: SET runs the select (no empty pickbox) */
}
static int rr_dyn_step(struct rr_dyn *d, int delta)  /* next value in the list (wraps), -1 with one choice */
{
    if (d->n <= 1) return -1;
    int i = d->ui + (delta < 0 ? -1 : 1);
    d->ui = i < 0 ? d->n - 1 : i >= d->n ? 0 : i;
    return d->val[d->ui];
}
static struct rr_set rr_menu_eff(int *chg)
{
    struct rr_set s = { rr_res_index_of(rr_vcrop()), rr_crx ? 1 : 0, rt_fmt_sel, rr_crx_src };
    int c = rr_eff(rr_vk4(), rr_vfc(), &s);
    if (chg) *chg = c;
    return s;
}
static int rr_menu_crop(void)   /* rt_crop_wh index REC would use */
{
    int chg; struct rr_set s = rr_menu_eff(&chg);
    return (chg & 1) ? rr_res_list[s.res] : rr_vcrop();
}
static int rr_menu_bpp(void) { struct rr_set s = rr_menu_eff(0); return rt_fmt_bpp[s.fmt]; }
static void rr_one_box(struct rr_dyn *d) { NotifyBox(3000, "Only %s is tested at %s", d->name[0], rr_cm_name(rr_vk4(), rr_vfc())); }
static MENU_UPDATE_FUNC(rr_res1080_update)
{
    int chg; struct rr_set s = rr_menu_eff(&chg);
    if (chg & 1) MENU_SET_WARNING(MENU_WARN_ADVICE, "Not tested at %s: %s used.", rr_cm_name(rr_vk4(), rr_vfc()), rr_res_names[s.res]);
}
static MENU_UPDATE_FUNC(rr_res4k_update)
{
    int chg, t4 = rr_t4_of(), fc = rr_vfc(); struct rr_set s = rr_menu_eff(&chg);
    if (t4 && fc != RR_F24) MENU_SET_WARNING(MENU_WARN_ADVICE, "This size needs Canon 4K 23.98p (now %s).", rr_cm_name(rr_vk4(), fc));
    else if (t4 && rr_mode == RR_M_4K) tall4k_height_update(entry, info);
    else if (t4) MENU_SET_WARNING(MENU_WARN_INFO, "4K 23.98p, AF 1-point, 10-bit lossless.");
    else if (chg & 1) MENU_SET_WARNING(MENU_WARN_ADVICE, "Not tested at %s: %s used.", rr_cm_name(rr_vk4(), fc), rr_res_names[s.res]);
}
static MENU_SELECT_FUNC(rr_crx_select)
{
    if (!rr_dcrx.n) { rr_crx = !rr_crx; return; }
    int v = rr_dyn_step(&rr_dcrx, delta);
    if (v < 0) rr_one_box(&rr_dcrx);
    else rr_crx = v;
}
static int rr_t4_fixed(struct menu_entry *entry, struct menu_display_info *info, struct rr_dyn *d, int v, const char *name)
{   /* tall / wide sizes: one bit depth and compression */
    if (!rr_vt4()) return 0;
    d->n = 0;
    rr_dyn_add(d, v, name);
    rr_dyn_apply(entry, d, v, IT_DICE);
    MENU_SET_VALUE("%s", name);
    MENU_SET_WARNING(MENU_WARN_INFO, "Tall / wide sizes are always 10-bit lossless.");
    return 1;
}
static MENU_UPDATE_FUNC(rr_crx_update)
{
    struct menu_entry *e = (struct menu_entry *)entry;
    if (rr_t4_fixed(e, info, &rr_dcrx, 1, rr_crx_names[1])) return;
    int chg, on = rr_rules_on(rr_vk4(), rr_vfc());
    struct rr_set s = rr_menu_eff(&chg);
    rr_dcrx.n = 0;
    for (int ll = 0; ll < 2; ll++) if (!on || rr_crx_ok(rr_vk4(), rr_vfc(), s.res, ll)) rr_dyn_add(&rr_dcrx, ll, rr_crx_names[ll]);
    rr_dyn_apply(e, &rr_dcrx, s.crx, IT_BOOL);
    MENU_SET_VALUE("%s", rr_dcrx.name[rr_dcrx.ui]);   /* ML filled the value from the old index */
    if (chg & 2)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "%s not tested with %s at %s.", rr_crx ? "Lossless" : "OFF", rr_res_names[s.res], rr_cm_name(rr_vk4(), rr_vfc()));
    else if (on && rr_dcrx.n == 1)
        MENU_SET_WARNING(MENU_WARN_INFO, "%s at %s: tested %s only.", rr_res_names[s.res], rr_cm_name(rr_vk4(), rr_vfc()), rr_crx_names[s.crx]);
}
static MENU_SELECT_FUNC(rr_fmt_select)
{
    if (!rr_dfmt.n) { int v = rt_fmt_sel + (delta < 0 ? -1 : 1); rt_fmt_sel = v < 1 ? 3 : v > 3 ? 1 : v; return; }
    int v = rr_dyn_step(&rr_dfmt, delta);
    if (v < 0) rr_one_box(&rr_dfmt);
    else rt_fmt_sel = v;
}
static MENU_UPDATE_FUNC(rr_fmt_update)
{
    struct menu_entry *e = (struct menu_entry *)entry;
    if (rr_t4_fixed(e, info, &rr_dfmt, 3, rr_fmt_names[3])) return;
    int chg, on = rr_rules_on(rr_vk4(), rr_vfc());
    struct rr_set s = rr_menu_eff(&chg);
    rr_dfmt.n = 0;
    for (int f = 1; f <= 3; f++)
        if (!on || rr_combo_ok(rr_vk4(), rr_vfc(), rr_res_rank[s.res], s.crx, rt_fmt_bpp[f])) rr_dyn_add(&rr_dfmt, f, rr_fmt_names[f]);
    rr_dyn_apply(e, &rr_dfmt, s.fmt, IT_DICE);
    MENU_SET_VALUE("%s", rr_dfmt.name[rr_dfmt.ui]);   /* ML filled the value from the old index */
    if (chg & 4)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "%s not tested here (%s): %s used.", rr_fmt_names[rt_fmt_sel & 3], rr_cm_name(rr_vk4(), rr_vfc()), rr_fmt_names[s.fmt]);
    else if (on && rr_dfmt.n < 3)
        MENU_SET_WARNING(MENU_WARN_INFO, "Shows the bit depths tested at %s with %s.", rr_cm_name(rr_vk4(), rr_vfc()), s.crx ? "Lossless" : "OFF");
}
static MENU_SELECT_FUNC(rr_hfmt_select)   /* HFR raw (R) > Bit depth: 12 / 10-bit (14-bit never tested at 100-120 fps) */
{
    (void)delta;
    rt_fmt_sel = rr_hfr_fmt() == 2 ? 3 : 2;
}
static MENU_UPDATE_FUNC(rr_hfmt_update)
{
    struct menu_entry *e = (struct menu_entry *)entry;
    rr_dhfmt.n = 0;
    rr_dyn_add(&rr_dhfmt, 2, rr_fmt_names[2]);
    rr_dyn_add(&rr_dhfmt, 3, rr_fmt_names[3]);
    rr_dyn_apply(e, &rr_dhfmt, rr_hfr_fmt(), IT_DICE);
    MENU_SET_VALUE("%s", rr_dhfmt.name[rr_dhfmt.ui]);   /* ML filled the value from the old index */
    if (rt_fmt_sel < 2) MENU_SET_WARNING(MENU_WARN_ADVICE, "14-bit not tested in HFR: 12-bit used.");
}
static MENU_SELECT_FUNC(rr_src_select)    /* Lossless source: Copy only where it was tested (4K 23.98p) */
{
    int on = rr_rules_on(rr_vk4(), rr_vfc()), v = rr_crx_src;
    for (int i = 0; i < 3; i++)
    {
        v += delta < 0 ? -1 : 1;
        v = v < 0 ? 2 : v > 2 ? 0 : v;
        if (!on || rr_src_ok(rr_vk4(), rr_vfc(), v)) break;
    }
    rr_crx_src = v;
}
static MENU_UPDATE_FUNC(rr_src_update)
{
    struct menu_entry *e = (struct menu_entry *)entry;
    int hide = rr_rules_on(rr_vk4(), rr_vfc()) && !rr_src_ok(rr_vk4(), rr_vfc(), 0);
    e->min = hide && rr_crx_src > 0 ? 1 : 0;   /* the list starts at Direct (a saved Copy keeps the full list) */
    e->choices = rr_src_names + e->min;
    if (hide && rr_crx_src == 0)
    {
        MENU_SET_VALUE("Direct");
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Copy tested in 4K 23.98p only: Direct used at %s.", rr_cm_name(rr_vk4(), rr_vfc()));
    }
}
static MENU_UPDATE_FUNC(rr_audio_update)
{
    if (rr_audio && rr_pre_sel) MENU_SET_WARNING(MENU_WARN_ADVICE, "Pre-record is ON: pre-recorded clips have no audio.");
}
static MENU_UPDATE_FUNC(rr_meter_update)
{
    if (rr_meter && !rr_audio) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Audio is OFF: no meters.");
}
static MENU_UPDATE_FUNC(rr_h33_update)
{
    if (rr_mode >= 0 && rr_mode != RR_M_HFR) { MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "HFR is OFF."); return; }
    if (rr_rows_sel() >= 3 && !RR_H33_11(rr_rows_sel())) { const char *st = hfrtall_state(); MENU_SET_WARNING(MENU_WARN_INFO, "Taller HFR: %s", st[0] ? st : "enters in HFR standby"); }
    else if (rr_h33_res < 0) MENU_SET_WARNING(MENU_WARN_ADVICE, "Last REC: Canon's words not as expected, recorded Canon's 3x5.");
    else if (rr_rows_sel()) MENU_SET_WARNING(MENU_WARN_INFO, "Applied at each HFR REC press, Canon's words back after the clip.");
}
static MENU_UPDATE_FUNC(rr_hfrsh_update)     /* 4K raw uncropped > Shutter */
{
    int x = hfrtall_shutter_x10(rr_rows_sel());
    if (x) MENU_SET_WARNING(MENU_WARN_INFO, "Records at 1/%d.%d. Canon's shutter display does not change.", x / 10, x % 10);
}
static MENU_UPDATE_FUNC(rr_h32sh_update)     /* v5.150 HFR > Shutter: ht_sh_rows acts on the 3:2 sets here */
{
    if (rr_mode >= 0 && rr_mode != RR_M_HFR) { MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "HFR is OFF."); return; }
    if (rr_rows_sel() < 19) { MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Only for the 3:2 rows. Other rows use Canon's dial."); return; }
    rr_hfrsh_update(entry, info);
}
static MENU_UPDATE_FUNC(rr_solo_update)      /* v5.150 */
{
    if (rr_mode == RR_M_HFR && rr_rows_sel() >= 19 && !rr_hfr_solo) MENU_SET_WARNING(MENU_WARN_INFO, "The 3:2 rows always record raw only.");
}
static MENU_UPDATE_FUNC(rr_ufmt_update)      /* 4K raw uncropped > Bit depth */
{
    rr_hfmt_update(entry, info);
    if (rr_hfr_fmt() == 2) MENU_SET_WARNING(MENU_WARN_ADVICE, "12-bit is near the card's limit: 10-bit if frames drop.");
}
static MENU_UPDATE_FUNC(rr_urate_update)     /* 4K raw uncropped: 4.6 of 10 bits/px on the camera (v5.141, daylight, 10-bit) */
{
    int kb = 1033 * rt_fmt_bpp[rr_hfr_fmt()] * 46 / 100, r10 = kb * (rr_unc_rate == 1 ? 25000 : 23976) / 102400;
    MENU_SET_VALUE("~%d MiB/s", (r10 + 5) / 10);
    MENU_SET_RINFO("card %d", (rr_card10 + 5) / 10);
    if (r10 > (int)rr_card10) MENU_SET_WARNING(MENU_WARN_ADVICE, "Above the card's speed in the last clip: frames may be lost.");
}
static MENU_UPDATE_FUNC(rr_mp4_update)   /* v5.106: Raw only has no Canon MP4 to keep or delete */
{
    if (rr_solo_sel()) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Canon recording = Raw only: Canon records no MP4.");
}
static void rr_main_value(struct menu_entry *entry, struct menu_display_info *info, int m)
{
    rr_ctx = m;
    int chg, sel = rr_menu_crop(), bpp = rr_menu_bpp();   /* v5.118: what REC records (nearest tested setting) */
    struct rr_set s = rr_menu_eff(&chg);
    if (sel == RT_CROP_FULL) MENU_SET_VALUE("%s, %d-bit%s", m == RR_M_4K ? "4104x2168" : "2256x1268", bpp, s.crx ? " LL" : "");
    else MENU_SET_VALUE("%dx%d, %d-bit%s", rt_crop_wh[sel][0], rt_crop_wh[sel][1], bpp, s.crx ? " LL" : "");
    if (rr_active) MENU_SET_RINFO("REC");
    else if (!rr_need_warn(entry, info, m) && chg)
        MENU_SET_WARNING(MENU_WARN_INFO, "At %s REC uses the nearest tested setting (see below).", rr_cm_name(rr_vk4(), rr_vfc()));
    rr_ctx = 0;
}
static MENU_UPDATE_FUNC(rr_1080_update)
{
    if (rr_mode == RR_M_1080) rr_main_value(entry, info, RR_M_1080);
}
static MENU_UPDATE_FUNC(rr_4k_update)
{
    static const char *n[6] = { "", "4104x2312", "4104x2648", "4320x2168", "4320x2430", "3840x2560" };
    if (rr_mode != RR_M_4K) return;
    rr_short_name(info, RR_M_4K);
    int t4 = rr_t4_of();
    if (!t4) { rr_main_value(entry, info, RR_M_4K); return; }
    MENU_SET_VALUE("%s, 10-bit LL", n[t4]);
    if (rr_active) MENU_SET_RINFO("REC");
    else if (tall4k_active() || !rr_need_warn(entry, info, RR_M_4K)) tall4k_height_update(entry, info);
}

/* v4.8: pre-record length that fits: (RT_MAXCH_VIDEO - 2) chunks of RT_CHUNK_TGT, whole frames per chunk (estimate:
 * the camera may give fewer chunks; the clip log has the real ring) */
static MENU_UPDATE_FUNC(rr_pre_update)
{
    if (!rr_pre_sel) return;
    if (rt_crop_sel < 0 || rt_crop_sel >= COUNT(rt_crop_wh)) rt_crop_sel = 0;
    if (rr_vt4()) { MENU_SET_WARNING(MENU_WARN_INFO, "Tall / wide sizes: about 0.5 s fits."); return; }
    int bpp = rr_menu_bpp(), sel = rr_menu_crop();   /* v5.118: the tested setting REC uses */
    uint32_t w = rt_crop_wh[sel][0], h = rt_crop_wh[sel][1];
    if (!w) { w = rr_vk4() == 1 ? 4256 : 2304; h = rr_vk4() == 1 ? 2214 : 1290; }
    uint32_t slot = (w * h * bpp / 8 + RT_VIDF_PRE + 4095) & ~4095;
    int fr = (RT_MAXCH_VIDEO - 2) * MAX(1, (int)(RT_CHUNK_TGT / slot));
    int ms30 = fr * 1001 / 30, want = rr_pre_ms[rr_pre_sel & 3];
    MENU_SET_RINFO("max %d.%d s", ms30 / 1000, ms30 / 100 % 10);
    if (want > ms30)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Only ~%d.%d s fit at this size (29.97p): the clip starts that far back.", ms30 / 1000, ms30 / 100 % 10);
    else
        MENU_SET_WARNING(MENU_WARN_INFO, "REC: PRE-REC. REC again: records from up to %d.%d s before.", want / 1000, want / 100 % 10);
}

static const uint16_t rr_t4_rows[6] = { 0, 2312, 2648, 2168, 2430, 2560 };   /* recorded picture rows per t4.mode */
static const uint16_t rr_t4_w[6] = { 0, 4104, 4104, 4320, 4320, 3840 };
static int rr_hfr_rate;                 /* v5.67: 1 while the HFR raw (R) menu's Data rate line is drawn */
static MENU_UPDATE_FUNC(rr_rate_update)
{
    if (rt_crop_sel < 0 || rt_crop_sel >= COUNT(rt_crop_wh)) rt_crop_sel = 0;
    int bpp = rr_hfr_rate ? rt_fmt_bpp[rr_hfr_fmt()] : rr_menu_bpp();   /* v5.118: what REC uses */
    if (rr_hfr_rate)                        /* v5.29: Canon HFR: 2304x786 lossless at 100 / 119.88 (typical scene); v5.67: HFR raw (R) menu */
    {
        /* v5.34: camera 2026-11-29: HFR frames compress to 19-31% of raw (1.9-3.1 bits/px at 10-bit): typical 25% */
        uint32_t kb = (uint32_t)RR_HFR_W * RR_HFR_ROWS() / 8 * (uint32_t)bpp / 4 / 1024;   /* KiB per frame (32-bit safe) */
        if (rr_rows_sel() >= 19)            /* v5.150: 3:2, camera 59 / 70 MiB/s at 10-bit = 28 % */
        {
            int r = (int)(kb * 112 / 100 * (rr_rows_sel() == 20 ? 5993 : 5000) / 10240);
            MENU_SET_VALUE("~%d MiB/s", (r + 5) / 10);
            MENU_SET_RINFO("card %d", (rr_card10 + 5) / 10);
            if (r > (int)rr_card10) MENU_SET_WARNING(MENU_WARN_ADVICE, "Above the card's speed in the last clip: frames may be lost.");
            return;
        }
        int r100 = (int)(kb * 1000 / 1024), r120 = (int)(kb * 1200000 / 1001 / 1024);                            /* MiB/s x10 */
        MENU_SET_VALUE("HFR %d / %d MiB/s", (r100 + 5) / 10, (r120 + 5) / 10);
        MENU_SET_RINFO("card %d", (rr_card10 + 5) / 10);
        if (r120 > rr_card10) MENU_SET_WARNING(MENU_WARN_ADVICE, "HFR 100 / 119.88 fps (lossless estimate): above the card's speed.");
        else MENU_SET_WARNING(MENU_WARN_INFO, "HFR at 100 / 119.88 fps, lossless estimate (scene dependent).");
        return;
    }
    if (rr_vt4())
    {   /* 10-bit lossless, 23.98p only */
        int r10 = (int)((uint64_t)rr_t4_w[rr_vt4()] * rr_t4_rows[rr_vt4()] * 449 / 800 * 240000 / 1001 / (1024 * 1024));
        MENU_SET_VALUE("~%d MiB/s", (r10 + 5) / 10);
        MENU_SET_RINFO("card %d", (rr_card10 + 5) / 10);
        if (r10 > (int)rr_card10) MENU_SET_WARNING(MENU_WARN_ADVICE, "Above the card's speed in the last clip: frames may be lost.");
        return;
    }
    int sel = rr_menu_crop(), ll = rr_menu_eff(0).crx;
    uint32_t r24 = rr_rate10(sel, bpp, ll, 0), r30 = rr_rate10(sel, bpp, ll, 1), card = rr_card10;
    MENU_SET_VALUE("%d / %d MiB/s", (r24 + 5) / 10, (r30 + 5) / 10);
    MENU_SET_RINFO("card %d", (card + 5) / 10);
    if (r24 > card)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Too fast for the card (~%d MiB/s) at 23.98p: frames will be lost.", card / 10);
    else if (r30 > card)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "23.98p only: 29.97p needs %d MiB/s, the card writes ~%d.", (r30 + 5) / 10, card / 10);
    else if (r30 * 100 > card * 95)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Close to the card's speed at 29.97p: long clips may lose frames.");
}

static MENU_UPDATE_FUNC(rr_hfr_rate_update)
{
    rr_hfr_rate = 1;
    rr_rate_update(entry, info);
    rr_hfr_rate = 0;
}

/* Crop marker (2026-10-30): a frame on the live view around the area the raw recorder will record. Shown in movie
 * mode (PROP_LV_MOVIE_SELECT 2) with RAW video ON, Global Draw on and the ML menu closed. The crop is placed like
 * the recorder does (centred in the MEM1 frame, x on a 64-px grid), then mapped from the MEM1 active area (optical
 * black removed) onto the LV image. MEM1 size from the Mem1Path struct when it holds a known size, else FHD. */
static CONFIG_INT("r.rawrec.mark", rr_mark, 1);
static int rr_mark_4k_guess;            /* 1 = MEM1 reported 4K, 0 = FHD (reported or assumed) */
static int rr_mark_assumed;             /* 1 = MEM1 size not readable, FHD assumed */

static int rr_mark_rect(int *bx, int *by, int *bw, int *bh)
{
    uint32_t m1w = MEM(RT_PATH + 0x10), m1h = MEM(RT_PATH + 0x14);
    int obl, obt;
    rr_mark_assumed = 0;
    if (rt_m1_4k(m1w, m1h)) { obl = 144; obt = 46; rr_mark_4k_guess = 1; }
    else
    {
        if (!(m1w == 2304 && m1h == 1290)) rr_mark_assumed = 1;
        m1w = 2304; m1h = 1290; obl = RT_OB_LEFT; obt = RT_OB_TOP; rr_mark_4k_guess = 0;
    }
    int sel = rr_menu_crop();           /* v5.118: the tested crop REC uses */
    if (sel < 0 || sel >= COUNT(rt_crop_wh)) sel = 0;
    uint32_t cw, ch;
    if (sel == RT_CROP_FULL) { cw = m1w; ch = m1h & ~1; }
    else { cw = MIN(rt_crop_wh[sel][0], m1w) & ~63; ch = MIN(rt_crop_wh[sel][1], m1h) & ~1; }
    uint32_t x0, y0;
    rt_crop_origin(m1w, m1h, cw, ch, &x0, &y0);
    int aw = m1w - obl, ah = m1h - obt;
    int ax0 = MAX((int)x0 - obl, 0), ay0 = MAX((int)y0 - obt, 0);
    int ax1 = MIN((int)(x0 + cw) - obl, aw), ay1 = MIN((int)(y0 + ch) - obt, ah);
    struct vram_info *v = get_yuv422_vram();   /* also refreshes the overlay geometry */
    if (!v || !vram_lv.width || !vram_lv.height) return 0;
    int lx0 = ax0 * vram_lv.width / aw, lx1 = ax1 * vram_lv.width / aw;
    int ly0 = ay0 * vram_lv.height / ah, ly1 = ay1 * vram_lv.height / ah;
    *bx = LV2BM_X(lx0); *by = LV2BM_Y(ly0);
    *bw = LV2BM_X(lx1) - *bx; *bh = LV2BM_Y(ly1) - *by;
    return *bw > 8 && *bh > 8;
}

static void rr_mark_draw(int color, int x, int y, int w, int h)
{
    bmp_draw_rect(color, x, y, w, h);
    bmp_draw_rect(color, x + 1, y + 1, w - 2, h - 2);
}

extern void tall4k_guide_tick(void);

/* ---- v5.107 Readout line (card t_6215ae9b stage A, read-only: RAM reads only, nothing written) ----
 * Sensor readout of the recorded picture, top to bottom (rolling shutter). Row time = SensorDrive HD x 10 ns (one HD =
 * 2 output rows in 20 ns units, ROM table 0xE1C75CE0): 4K 1444 = 14.44 us/row, Wide 1500 (ML's line), FHD / photo LV
 * 1210, HFR REC 900. ROM model = ML's survey in 225 clips = a1ex's flicker test, within 1 ms (readout-desk.md): Canon
 * 4K 31.2 ms, Tall 38.2, FHD 15.3. HD and MEM1 rows are sampled in movie LiveView with the ML menu closed (Canon may
 * change live state while the menu is open), so the menus show the last LiveView value. */
static uint32_t rd_hd, rd_m1h;          /* last sample: SensorDrive HD, MEM1 rows (0 = no sample yet) */
static int rd_t4;                       /* 4K tall/wide mode held at that sample (tall4k_held_mode), 0 = none */
static void rr_readout_sample(void)
{
    uint32_t hd = RR_HD(), w = MEM(RT_PATH + 0x10), h = MEM(RT_PATH + 0x14);
    int fc, k4 = rr_cm_class(RR_SMODE(), RR_SLOT(), &fc);   /* v5.118: Canon size / rate for the tested-setting menus */
    if (k4 >= 0 && !tall4k_held_mode()) { rr_cm_k4 = k4; rr_cm_fc = fc; }   /* magnify, taller 4K, HFR REC: keep the last one */
    if (hd < 500 || hd > 4000 || h < 64 || h > 4000 || w == 3520) return;   /* 3520: Canon's magnify (not recordable) */
    rd_hd = hd; rd_m1h = h; rd_t4 = tall4k_held_mode();
}
static void rr_readout_show(struct menu_display_info *info, uint32_t rows, uint32_t hd, int est)
{
    uint32_t r = (uint32_t)(((uint64_t)rows * hd + 5000) / 10000);   /* rows x HD x 10 ns, in 0.1 ms */
    MENU_SET_VALUE("%s%d.%d ms", est ? "~" : "", r / 10, r % 10);
    MENU_SET_RINFO("%d.%02d us/row", hd / 100, hd % 100);
}
static MENU_UPDATE_FUNC(rr_readout_raw_update)
{
    if (!rd_hd || rd_t4 || (rr_ctx && (rd_m1h >= 2214) != rr_vk4()))
    {
        MENU_SET_VALUE("not read yet");
        MENU_SET_WARNING(MENU_WARN_INFO, "Read in movie LiveView in this mode: close the ML menu there once.");
        return;
    }
    int sel = rr_menu_crop();           /* v5.118 */
    if (sel < 0 || sel >= COUNT(rt_crop_wh)) sel = 0;
    uint32_t obt = rd_m1h >= 2214 ? 46 : rd_m1h == 1290 ? RT_OB_TOP : 0;   /* 4K / FHD top OB rows (as the recorder) */
    uint32_t act = rd_m1h - obt;
    uint32_t rows = sel == RT_CROP_FULL ? act : MIN((uint32_t)rt_crop_wh[sel][1], act);
    rr_readout_show(info, rows, rd_hd, 0);
}
static MENU_UPDATE_FUNC(rr_readout_hfr_update)
{
    uint32_t rows = RR_HFR_ROWS();
    rr_readout_show(info, rows > RR_OB_TOP_HFR ? rows - RR_OB_TOP_HFR : rows, 900, 0);   /* HFR REC line, ROM 0xE1C75CE0 */
    MENU_SET_WARNING(MENU_WARN_INFO, "During HFR REC. HFR standby reads on FHD's slower line.");
}
static MENU_UPDATE_FUNC(rr_readout_un_update)
{
    rr_readout_show(info, 3780, 900, 0);
    MENU_SET_WARNING(MENU_WARN_INFO, "During REC. Standby reads on FHD's slower line.");
}
static MENU_UPDATE_FUNC(rr_readout_t4_update)
{
    int m = rr_vt4();
    if (m < 1 || m > 5) { MENU_SET_VALUE("OFF"); return; }
    int live = rd_hd && rd_t4 == m;
    uint32_t hd = live ? rd_hd : (m == 3 || m == 4) ? 1500 : fro_on ? 1270 : 1444;   /* model: Wide runs ML's 30.0 us line; v5.119 fast 1270 */
    rr_readout_show(info, rr_t4_rows[m], hd, !live);
    if (!live) MENU_SET_WARNING(MENU_WARN_INFO, "~ = estimate until this height is held (menu closed).");
}
static void rr_mark_task(void *unused)
{
    int drawn = 0, dx = 0, dy = 0, dw = 0, dh = 0, tick = 0;
    for (;;)
    {
        msleep(250);
        tick++;
        tall4k_guide_tick();            /* v5.09: frame guide of the taller / wide heights (no task of its own) */
        if (lv && lv_movie_select == LVMS_ENABLE_MOVIE && !gui_menu_shown()) rr_readout_sample();   /* v5.107 */
        int want = rr_mark && rr_on && lv && lv_movie_select == LVMS_ENABLE_MOVIE
                   && (get_global_draw() || (rawrec_running() && get_global_draw_setting()))   /* v5.122: stays during REC */
                   && !gui_menu_shown() && DISPLAY_IS_ON && !tall4k_active();   /* v5.121: 4K tall/wide shows the Frame guide instead */
        int x = 0, y = 0, w = 0, h = 0;
        if (want) want = rr_mark_rect(&x, &y, &w, &h);
        if (!want)
        {
            if (drawn && !gui_menu_shown()) { rr_mark_draw(COLOR_EMPTY, dx, dy, dw, dh); drawn = 0; }
            continue;
        }
        if (drawn && (x != dx || y != dy || w != dw || h != dh)) { rr_mark_draw(COLOR_EMPTY, dx, dy, dw, dh); drawn = 0; }
        if (!drawn || tick % 8 == 0)    /* redraw every 2 s: overlay wipes / Canon redraws may erase it */
        {
            rr_mark_draw(COLOR_YELLOW, x, y, w, h);
            dx = x; dy = y; dw = w; dh = h; drawn = 1;
        }
    }
}

static MENU_UPDATE_FUNC(rr_mark_update)
{
    if (!rr_mark) return;
    if (rr_mark_assumed)
        MENU_SET_WARNING(MENU_WARN_INFO, "Movie size unknown: frame assumes FHD (exact after a clip).");
    else if (rr_mark_4k_guess)
        MENU_SET_WARNING(MENU_WARN_INFO, "4K: frame position not verified on the camera yet.");
}

/* v5.142: the two normal raw submenus: each entry sets whose settings the shared functions show */
#define RR_CTX_U(f, s, m) static MENU_UPDATE_FUNC(f##_##s) { rr_ctx = m; f(entry, info); rr_ctx = 0; }
#define RR_CTX_S(f, s, m) static MENU_SELECT_FUNC(f##_##s) { rr_ctx = m; f(priv, delta); rr_ctx = 0; }
#define RR_CTX(s, m) RR_CTX_U(rr_fmt_update, s, m) RR_CTX_S(rr_fmt_select, s, m) RR_CTX_U(rr_crx_update, s, m) RR_CTX_S(rr_crx_select, s, m) \
    RR_CTX_U(rr_src_update, s, m) RR_CTX_S(rr_src_select, s, m) RR_CTX_U(rr_rate_update, s, m) RR_CTX_U(rr_pre_update, s, m)
RR_CTX(1080, RR_M_1080)
RR_CTX(4k, RR_M_4K)
RR_CTX_U(rr_res1080_update, 1080, RR_M_1080)
RR_CTX_U(rr_res4k_update, 4k, RR_M_4K)
RR_CTX_U(rr_readout_raw_update, 1080, RR_M_1080)
static MENU_UPDATE_FUNC(rr_readout_4k_update)
{
    rr_ctx = RR_M_4K;
    if (rr_vt4()) rr_readout_t4_update(entry, info);
    else rr_readout_raw_update(entry, info);
    rr_ctx = 0;
}

static struct menu_entry rr_menu[] = {
    {
        .name     = "1080p raw",
        .priv     = &rr_m_on[RR_M_1080],
        .max      = 1,
        .select   = rr_1080_select,
        .update   = rr_1080_update,
        .help     = "Whole sensor width in Full HD. REC records raw MLV.",
        .help2    = "Canon: Full HD, 23.98p, 25p or 29.97p. One raw mode at a time.",
        .children = (struct menu_entry[]) {
            {
                .name    = "Resolution",
                .priv    = &rr_res1080,
                .max     = 3,
                .choices = CHOICES("1920x1080", "1920x960", "1920x800", "Full width 2256x1268"),
                .select  = rr_res1080_select,
                .update  = rr_res1080_update_1080,
                .help    = "Full width: the whole sensor width. 1920: centre crops of it.",
            },
            {
                .name    = "Bit depth",
                .priv    = &rr_dfmt.ui,         /* v5.118: index into the tested bit depths; rt_fmt_sel set by the select */
                .max     = 2,
                .choices = CHOICES("14-bit", "12-bit", "10-bit"),
                .select  = rr_fmt_select_1080,
                .update  = rr_fmt_update_1080,
                .help    = "Fewer bits = lower data rate. 10-bit: a little less shadow detail.",
                .help2   = "Lists the tested depths. One setting for all raw modes.",
            },
            {
                .name    = "Compression",
                .priv    = &rr_dcrx.ui,         /* v5.118: index into the tested choices; rr_crx set by the select */
                .max     = 1,
                .choices = CHOICES("OFF", "Lossless"),
                .select  = rr_crx_select_1080,
                .update  = rr_crx_update_1080,
                .help    = "Lossless: Canon's CR3 encoder, ~45% of raw size at 10-bit.",
                .help2   = "PC: crx2mlv.py makes a normal MLV. Pre-record ~0.8 s at 3840.",
            },
            {
                .name    = "Lossless source",
                .priv    = &rr_crx_src,
                .max     = 2,
                .choices = CHOICES("Copy", "Direct", "Direct+verify"),
                .select  = rr_src_select_1080,       /* v5.118: Copy only where tested (4K 23.98p) */
                .update  = rr_src_update_1080,
                .advanced = 1,                  /* v5.60: under Advanced... (shown anyway when not the default) */
                .help    = "Direct (recommended): the encoder reads Canon's frame itself.",
                .help2   = "Needed for 29.97p. Copy: copied first. +verify: 1 raw frame/s.",
            },
            {
                .name    = "Lossless copy-out",
                .priv    = &rr_xsplit,
                .max     = 1,
                .choices = CHOICES("HPCopy", "HPCopy+EDMAC"),
                .advanced = 1,                  /* v5.60 */
                .help    = "Direct source: HPCopy+EDMAC uses two copy engines (faster).",
                .help2   = "HPCopy: one engine. 12-bit 4K 29.97p always uses HPCopy.",
            },
            {
                .name    = "Pre-record",
                .priv    = &rr_pre_sel,
                .max     = 3,
                .choices = CHOICES("OFF", "0.5 s", "1 s", "2 s"),
                .update  = rr_pre_update_1080,
                .help    = "REC: PRE-REC (frames kept). REC again: clip starts this far back.",
                .help2   = "3rd REC stops. Trash cancels PRE-REC. No audio in these clips.",
            },
            {
                .name    = "Audio",
                .priv    = &rr_audio,
                .max     = 1,
                .update  = rr_audio_update,     /* v5.118 */
                .help    = "Records the camera's mic into the MLV (48 kHz stereo).",
                .help2   = "Needs Canon Sound rec. Auto or Manual. In sync within a frame.",
            },
            {
                .name    = "Audio meters",
                .priv    = &rr_meter,
                .max     = 1,
                .update  = rr_meter_update,     /* v5.118 */
                .help    = "L/R level bars next to REC status: -48..0 dBFS, peak, CLIP.",
                .help2   = "Red from -3 dB; CLIP lights for 2 s after a sample hits full scale.",
            },
            {
                .name    = "Crop marker",
                .priv    = &rr_mark,
                .max     = 1,
                .update  = rr_mark_update,
                .help    = "Yellow frame on the live view around the area that is recorded.",
                .help2   = "Movie mode, Global Draw ON.",
            },
            {
                .name    = "Data rate",
                .update  = rr_rate_update_1080,
                .help    = "Data rate at 23.98p / 29.97p. Card: speed in the last clip.",
                .help2   = "A warning shows when the card is too slow for this setting.",
            },
            {
                .name    = "Readout",           /* v5.107, read-only */
                .update  = rr_readout_raw_update_1080,
                .help    = "Sensor read time of the recorded picture, top to bottom.",
                .help2   = "Rolling shutter: pans lean in step with the us/row figure.",
            },
            MENU_ADVANCED_TOGGLE,
            MENU_EOL,
        },
    },
    {
        .name     = "4K raw cropped (full sharpness)",
        .priv     = &rr_m_on[RR_M_4K],
        .max      = 1,
        .select   = rr_4k_select,
        .update   = rr_4k_update,
        .help     = "Every sensor pixel, narrower view (~1.7x crop). REC records raw.",
        .help2    = "Canon: 4K. Resolution has the tall, wide and open gate sizes.",
        .children = (struct menu_entry[]) {
            {
                .name    = "Resolution",
                .priv    = &rr_res4k,
                .max     = 7,                   /* same order as rr_res4k_crop */
                .choices = CHOICES("3840x2160", "Full 4104x2168", "16:9 4104x2312", "Tall 4104x2648", "Wide 4320x2168",
                                   "Wide 16:9 4320x2430", "Open gate 3840x2560", "1920x1080 (2x crop)"),
                .select  = rr_res4k_select,
                .update  = rr_res4k_update_4k,
                .help    = "16:9 4104, Tall, Wide, Open gate: more of the sensor than Canon 4K.",
                .help2   = "Those five: 4K 23.98p, AF 1-point, switch ~2 s after closing.",
            },
            {
                .name    = "Bit depth",
                .priv    = &rr_dfmt.ui,         /* v5.118: index into the tested bit depths; rt_fmt_sel set by the select */
                .max     = 2,
                .choices = CHOICES("14-bit", "12-bit", "10-bit"),
                .select  = rr_fmt_select_4k,
                .update  = rr_fmt_update_4k,
                .help    = "Fewer bits = lower data rate. 10-bit: a little less shadow detail.",
                .help2   = "Lists the tested depths. One setting for all raw modes.",
            },
            {
                .name    = "Compression",
                .priv    = &rr_dcrx.ui,         /* v5.118: index into the tested choices; rr_crx set by the select */
                .max     = 1,
                .choices = CHOICES("OFF", "Lossless"),
                .select  = rr_crx_select_4k,
                .update  = rr_crx_update_4k,
                .help    = "Lossless: Canon's CR3 encoder, ~45% of raw size at 10-bit.",
                .help2   = "PC: crx2mlv.py makes a normal MLV. Pre-record ~0.8 s at 3840.",
            },
            {
                .name    = "Lossless source",
                .priv    = &rr_crx_src,
                .max     = 2,
                .choices = CHOICES("Copy", "Direct", "Direct+verify"),
                .select  = rr_src_select_4k,       /* v5.118: Copy only where tested (4K 23.98p) */
                .update  = rr_src_update_4k,
                .advanced = 1,                  /* v5.60: under Advanced... (shown anyway when not the default) */
                .help    = "Direct (recommended): the encoder reads Canon's frame itself.",
                .help2   = "Needed for 29.97p. Copy: copied first. +verify: 1 raw frame/s.",
            },
            {
                .name    = "Lossless copy-out",
                .priv    = &rr_xsplit,
                .max     = 1,
                .choices = CHOICES("HPCopy", "HPCopy+EDMAC"),
                .advanced = 1,                  /* v5.60 */
                .help    = "Direct source: HPCopy+EDMAC uses two copy engines (faster).",
                .help2   = "HPCopy: one engine. 12-bit 4K 29.97p always uses HPCopy.",
            },
            {
                .name    = "Pre-record",
                .priv    = &rr_pre_sel,
                .max     = 3,
                .choices = CHOICES("OFF", "0.5 s", "1 s", "2 s"),
                .update  = rr_pre_update_4k,
                .help    = "REC: PRE-REC (frames kept). REC again: clip starts this far back.",
                .help2   = "3rd REC stops. Trash cancels PRE-REC. No audio in these clips.",
            },
            {
                .name    = "Audio",
                .priv    = &rr_audio,
                .max     = 1,
                .update  = rr_audio_update,     /* v5.118 */
                .help    = "Records the camera's mic into the MLV (48 kHz stereo).",
                .help2   = "Needs Canon Sound rec. Auto or Manual. In sync within a frame.",
            },
            {
                .name    = "Audio meters",
                .priv    = &rr_meter,
                .max     = 1,
                .update  = rr_meter_update,     /* v5.118 */
                .help    = "L/R level bars next to REC status: -48..0 dBFS, peak, CLIP.",
                .help2   = "Red from -3 dB; CLIP lights for 2 s after a sample hits full scale.",
            },
            {
                .name    = "Crop marker",
                .priv    = &rr_mark,
                .max     = 1,
                .update  = rr_mark_update,
                .help    = "Yellow frame on the live view around the area that is recorded.",
                .help2   = "Movie mode, Global Draw ON.",
            },
            {
                .name    = "Frame guide",
                .priv    = &t4_guide,
                .max     = 4,
                .choices = CHOICES("OFF", "Bottom left", "Bottom right", "Top left", "Top right"),
                .help    = "Map: how much of the recorded picture the screen shows.",
                .help2   = "Yellow = recorded, white = screen. +N = px beyond each edge.",
            },
            {
                .name    = "Screen view",
                .priv    = &t4_view,
                .max     = 1,
                .choices = CHOICES("Centre 1:1", "Whole frame"),
                .update  = tall4k_view_update,
                .help    = "16:9 / Wide 16:9: Whole frame scales 4096x2304 to the screen.",
                .help2   = "Tall / Open gate: always 3:2. Wide: always a letterbox.",
            },
            {
                .name    = "Fast readout",      /* v5.119 fastro_r.c, card t_6215ae9b stage E */
                .priv    = &fro_on,
                .max     = 1,
                .choices = CHOICES("OFF", "ON (MF only)"),
                .update  = fro_menu_update,
                .help    = "Shorter sensor line, AF data off: ~12% less rolling shutter.",
                .help2   = "4K 23.98p, lens on MF, not in Wide. No Canon focus guide.",
            },
            {
                .name    = "Data rate",
                .update  = rr_rate_update_4k,
                .help    = "Data rate at 23.98p / 29.97p. Card: speed in the last clip.",
                .help2   = "A warning shows when the card is too slow for this setting.",
            },
            {
                .name    = "Readout",           /* v5.107, read-only */
                .update  = rr_readout_4k_update,
                .help    = "Sensor read time of the recorded picture, top to bottom.",
                .help2   = "Rolling shutter: pans lean in step with the us/row figure.",
            },
#ifdef RT_RESEARCH
            {
                .name    = "Open gate view test",   /* v5.72, desk ogview-desk.md; not camera-run */
                .priv    = &t4_ogv,              /* plain int: OFF at every power-on */
                .max     = 4,
                .choices = CHOICES("OFF", "P0 bars", "T0 sizes", "Fill", "Fit"),
                .update  = tall4k_ogv_update,
                .advanced = 1,
                .help    = "Research, Open gate only: screen view from a 3840x2520 develop (camera-run v5.72).",
                .help2   = "P0 side bars proof, T0 sizes only, Fill squeezed, Fit bars. Stop on the choice, close the menu.",
            },
            {
                .name    = "Fit bar width",         /* v5.73; not camera-run */
                .priv    = &t4_ogbar,            /* plain int: 52 px at every power-on */
                .max     = 5,
                .choices = CHOICES("OFF", "50 px", "51 px", "52 px", "53 px", "54 px"),
                .advanced = 1,
                .help    = "Research: black bars ML draws over Canon's blue side strips in Fit (px of 720).",
                .help2   = "Predicted 51.3. OFF shows the blue strips. Takes effect when the menu closes.",
            },
            {
                .name    = "3:2 screen test",        /* v5.74, desk ogscreen-desk.md; not camera-run */
                .priv    = &t4_ogs,              /* plain int: OFF at every power-on */
                .max     = 4,
                .choices = CHOICES("OFF", "L0 log", "P1 move up", "S1 resizer", "S2 full 3:2"),
                .update  = tall4k_ogs_update,
                .advanced = 1,
                .help    = "Research, with Open gate view test = Fill: 3:2 picture on the LCD (1024x672).",
                .help2   = "L0 logs only, P1 1 word, S1 5 resizer words, S2 all 7. Stop on it, close the menu.",
            },
            {
                .name    = "EVF 3:2 test",           /* v5.93, desk evf32-desk.md 7.1; not camera-run */
                .priv    = &t4_evft,             /* plain int: OFF at every power-on */
                .max     = 5,
                .choices = CHOICES("OFF", "L0 log", "L0 + P1 move up", "L0 + S1 EVF 840", "Fit 1096 left", "Fit 1096 centred"),
                .advanced = 1,
                .help    = "Research, Open gate: logs each LCD/EVF eye switch to TALL4K.TXT (read-only).",
                .help2   = "OFF/L0/centred: normal EVF Fit (centred 3:2). Left: no centring. P1/S1: no Fit.",
            },
            {
                .name    = "Wide view test",         /* v5.79, desk widelb-desk.md; not camera-run */
                .priv    = &t4_wlt,              /* plain int: OFF at every power-on */
                .max     = 14,
                .choices = CHOICES("OFF", "L0 log (Wide)", "P x 380 (Wide)", "P16 x 380 (16:9)", "PV1 0x76 (16:9)", "S1 sizes (Wide)", "S2 squeeze (Wide)", "S3 letterbox (Wide)", "N 4096 centre (Wide)", "N 4096 left (Wide)", "F1 memif (Wide)", "F1 + S3 4320 (Wide)", "F2 memif (Wide)", "F2 + S3 4320 (Wide)", "P1 tint proof (Wide)"),
                .update  = tall4k_wlt_update,
                .advanced = 1,
                .help    = "Research: Wide 4320x2168 on the LCD. OFF = default letterbox (N centre). ML/LOGS/WL*.BIN.",
                .help2   = "F1: code patch, F2: ML sets Canon's YUV line width. Alone, then + S3. Wait for 'dump saved'.",
            },
            {
                .name    = "cpu1 probe cache op",
                .priv    = &romremap_probe_op,   /* plain int: Clean+inval again at every power-on */
                .max     = 2,
                .choices = CHOICES("Clean+inval (v5.68)", "Inval (v5.48-5.67)", "None (v5.47)"),
                .advanced = 1,
                .help    = "cpu1 check (4K tall/wide, taller HFR): cache op on the probed line before cpu1 reads it.",
                .help2   = "A/B for v5.67's 'cpu1 check failed'. Research. Back to Clean+inval at power-on.",
            },
#endif
            MENU_ADVANCED_TOGGLE,
            MENU_EOL,
        },
    },
    {
        .name     = "4K raw uncropped (less sharp)",
        .priv     = &rr_m_on[RR_M_UNCROP],
        .max      = 1,
        .select   = rr_uncrop_select,
        .update   = rr_uncrop_update,
        .help     = "Whole sensor width, 23.976p or 25p. Softer left/right.",
        .help2    = "Canon: Full HD, NTSC. ML sets High Frame Rate. No audio.",
        .children = (struct menu_entry[]) {
            {
                .name    = "Bit depth",
                .priv    = &rr_dhfmt.ui,        /* v5.118: 12 / 10-bit (tested in HFR); rt_fmt_sel set by the select */
                .max     = 1,
                .choices = CHOICES("12-bit", "10-bit"),
                .select  = rr_hfmt_select,
                .update  = rr_ufmt_update,
                .help    = "Fewer bits = lower data rate. One setting for all raw modes.",
            },
            {
                .name    = "Shutter",
                .priv    = &hfrtall_shutter,
                .max     = 4,
                .choices = CHOICES("Canon dial", "1/25", "1/30", "1/50", "1/60"),
                .update  = rr_hfrsh_update,
                .help    = "Exposure of the clip: Canon's dial stops at 1/125 here.",
                .help2   = "Standby can't go below ~1/60: the clip may be brighter.",
            },
            {
                .name    = "Autofocus in REC",
                .priv    = &rr_caf_on,
                .max     = 1,
                .help    = "Half-press or AF-ON while recording: focus once in the box.",
                .help2   = "Box = Canon's AF point, set it before REC. Lens on AF.",
            },
            {
                .name    = "Frame rate",
                .priv    = &rr_unc_rate,         /* v5.150 */
                .max     = 1,
                .choices = CHOICES("23.976p", "25p"),
                .help    = "Exact 23.976 or 25 fps. Canon stays on NTSC for both.",
                .help2   = "After a change: close the menu, wait 5 s.",
            },
            {
                .name    = "Data rate",
                .update  = rr_urate_update,   /* v5.67 */
                .help    = "Estimate from a daylight clip. Card: speed in the last clip.",
            },
            {
                .name    = "Readout",           /* v5.107, read-only */
                .update  = rr_readout_un_update,
                .help    = "Sensor read time of the recorded picture, top to bottom.",
                .help2   = "Rolling shutter: pans lean in step with the us/row figure.",
            },
            MENU_EOL,
        },
    },
    {
        .name     = "HFR",
        .priv     = &rr_m_on[RR_M_HFR],
        .max      = 1,
        .select   = rr_hfr_select,
        .update   = rr_hfr_update,
        .help     = "Slow motion raw, 78 to 120 fps, whole sensor width.",
        .help2    = "Canon: Full HD. ML sets High Frame Rate. Lossless, no audio.",
        .children = (struct menu_entry[]) {
            {
                .name    = "HFR rows",
                .priv    = &rr_hfr33,
                .max     = 6,
                .choices = CHOICES("Canon 3 of 5", "3x3 top", "3x3 centred", "3x3 1080p ~89fps", "3x3 full ~78fps", "3:2 50 fps", "3:2 60 fps"),
                .update  = rr_h33_update,
                .help    = "3x3: 2304x786. 1080p: 2304x1106. Full: 2304x1290. 3:2: 2304x1522.",
                .help2   = "Canon 3 of 5: 100 / 120 fps, stretch.\n"
                           "2304x786, square pixels, from the top.\n"
                           "2304x786, square pixels, centred.\n"
                           "Canon on NTSC. Pick before the 1st HFR REC after power-on.\n"
                           "Canon on NTSC. Pick before the 1st HFR REC after power-on.\n"
                           "Raw only, NTSC. Screen may tear in pans, the clip doesn't.\n"
                           "Raw only, NTSC. Whole sensor, 59.93 fps.",
            },
            {
                .name    = "Bit depth",
                .priv    = &rr_dhfmt.ui,        /* v5.118: 12 / 10-bit (tested in HFR); rt_fmt_sel set by the select */
                .max     = 1,
                .choices = CHOICES("12-bit", "10-bit"),
                .select  = rr_hfmt_select,
                .update  = rr_hfmt_update,
                .help    = "Fewer bits = lower data rate. One setting for all raw modes.",
            },
            {
                .name    = "Shutter (3:2)",
                .priv    = &hfrtall_shutter,     /* v5.150: the uncropped Shutter setting also acts on the 3:2 sets */
                .max     = 4,
                .choices = CHOICES("Canon dial", "1/25", "1/30", "1/50", "1/60"),
                .update  = rr_h32sh_update,
                .help    = "Exposure of 3:2 clips. Shared with 4K raw uncropped.",
                .help2   = "The frame rate limits it: ~1/50 at 50 fps, ~1/60 at 60 fps.",
            },
            {
                .name    = "Canon recording",
                .priv    = &rr_hfr_solo,
                .max     = 1,
                .choices = CHOICES("Canon MP4 + raw", "Raw only"),
                .update  = rr_solo_update,
                .help    = "Raw only: REC records raw alone; ML starts Canon's HFR readout.",
                .help2   = "No Canon MP4: more card speed for raw, no 7:29 limit, any rows.",
            },
            {
                .name    = "Canon MP4 (HFR)",
                .priv    = &hfrtall_mp4,
                .max     = 1,
                .choices = CHOICES("Keep", "Delete after REC"),
                .update  = rr_mp4_update,       /* v5.106 */
                .help    = "Canon's 1280x720 MP4 beside the MLV. Delete: gone after REC.",
                .help2   = "Only after a clean MLV. Playback: unplayable until power off/on.",
            },
            {
                .name    = "HFR tall screen",
                .priv    = &hfrtall_view,
                .max     = 1,
                .choices = CHOICES("Canon (stretched)", "Square pixels"),
                .advanced = 1,                  /* v5.60 */
                .help    = "Taller HFR sets: REC screen and Canon MP4 with square pixels.",
                .help2   = "Full: whole 16:9 frame. 1080p: centred, black bars. Raw unaffected.",
            },
            {
                .name    = "Auto Canon HFR",
                .priv    = &hfrtall_auto,
                .max     = 1,
                .advanced = 1,                  /* v5.60 */
                .help    = "Taller sets: ML turns Canon's HFR off and on itself to apply them.",
                .help2   = "New rows ~3 s after the menu closes. OFF: use Canon's menu.",
            },
            {
                .name    = "Data rate",
                .update  = rr_hfr_rate_update,   /* v5.67 */
                .help    = "Lossless estimate at 100 / 119.88 fps. Card: speed in the last clip.",
            },
            {
                .name    = "Readout",           /* v5.107, read-only */
                .update  = rr_readout_hfr_update,
                .help    = "Sensor read time of the recorded picture, top to bottom.",
                .help2   = "Rolling shutter: pans lean in step with the us/row figure.",
            },
#ifdef RT_RESEARCH
            {
                .name    = "HFR rows test",
                .priv    = &rr_h33_test,         /* plain int: OFF at every power-on; replaces HFR rows */
                .max     = 11,
                .choices = CHOICES("OFF", "timing test", "3x3 +40 rows test", "+40 sensor+engine", "+40 sensor+records", "3x3 slow control",
                                   "1:1 rows test A", "1:1 rows test B", "1:1 rows test C", "1:1 1290 rows", "1:1 2214 rows", "1:1 2694 rows"),
                .advanced = 1,
                .help    = "Research: replaces HFR rows until power-off.",
                .help2   = "3826 rows: Movie > 4K raw uncropped.",
            },
            {
                .name    = "HFR border",
                .priv    = &rr_hfr_cut,
                .max     = 2,
                .choices = CHOICES("Kept", "Cut at 48", "Cut at 64"),
                .advanced = 1,
                .help    = "Leave the sensor's black border out of the clip.",
                .help2   = "Whole black frame, as before.\n"
                           "2240 columns: the whole picture. Untested start address.\n"
                           "2208 columns: loses 1.4% of the width.",
            },
            {
                .name    = "HFR centre test",
                .priv    = &hfrtall_cen,
                .max     = 2,
                .choices = CHOICES("OFF", "Opti origin out px", "Opti origin in px"),
                .advanced = 1,
                .help    = "v5.59 proof: 1080p / +40 with Square pixels: moves the REC screen / MP4 picture down to centre.",
                .help2   = "Not saved; ON (out px) at boot since v5.65 (proven). OFF = picture at the top. Raw unaffected.",
            },
            {
                .name    = "HFR tall tables",
                .priv    = &hfrtall_tab,
                .max     = 2,
                .choices = CHOICES("Canon HFR (line)", "FHD V offset", "FHD V offset+grid"),
                .advanced = 1,
                .help    = "Taller HFR sets: Canon's FHD shading tables for the REC screen / MP4 (HFR's end at row 786).",
                .help2   = "Canon HFR = v5.55 behaviour: thin magenta line at 60% height. Raw unaffected. Research.",
            },
#endif
            MENU_ADVANCED_TOGGLE,
            MENU_EOL,
        },
    },
};

/* v20: Shoot > LV silent pictures */
static MENU_UPDATE_FUNC(sp_menu_update)
{
    if (!sp_mode) return;
    if (lv_movie_select != LVMS_ENABLE_MOVIE)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Movie mode only. Canon size 4K: 4256x2214 (1:1, ~1.7x crop).");
    else if (rr_on)
        MENU_SET_WARNING(MENU_WARN_INFO, "A raw mode is ON too: REC records raw while nothing is armed.");
}

static struct menu_entry sp_menu[] = {
    {
        .name     = "LV silent pictures",
        .priv     = &sp_mode,
        .max      = 2,
        .choices  = CHOICES("OFF", "Burst", "Pre-capture"),
        .update   = sp_menu_update,
        .help     = "DNG stills from the live-view raw feed, no shutter. Movie mode.",
        .help2    = "Half-press arms (~2 s); full press takes frames while held (~12).",
        .children = (struct menu_entry[]) {
            {
                .name    = "Bit depth",
                .priv    = &sp_bits,
                .max     = 1,
                .choices = CHOICES("10-bit", "12-bit"),
                .help    = "10-bit: a 4K frame copies in ~20 ms, ahead of the sensor.",
                .help2   = "12-bit (~30 ms) tears 4K frames (camera-tested): FHD only.",
            },
            {
                .name    = "Frames before press",
                .priv    = &sp_pre_sel,
                .max     = 3,
                .choices = CHOICES("3", "5", "7", "9"),
                .help    = "Frames kept from before the full press (30 fps: 5 = ~0.17 s).",
                .help2   = "At most all frames in memory minus 2 (~8-10 at 4K).",
            },
            {
                .name    = "Arm",
                .priv    = &sp_arm_sel,
                .max     = 1,
                .choices = CHOICES("Half-press", "Always"),
                .help    = "Always: armed in movie LV (overlays pause, no raw REC).",
                .help2   = "Still half + full press; Always only skips the ~2 s arming.",
            },
            {
                .name    = "Timed test",
                .select  = sp_sim_select,
                .help    = "No buttons: close the menu; it arms, then 'presses' for 1 s.",
                .help2   = "Pictures: S<day><hhmm>/ at the card root. Log: ML/RECTEST.TXT.",
            },
            MENU_EOL,
        },
    },
};

#ifdef R_TESTS
static struct menu_entry rt_menu[] = {
    {
        .name   = "LV record test",
        .select = menu_open_submenu,
        .help   = "Raw record test: frame-synced EDMAC crop copy + batched card writes",
        .children = (struct menu_entry[]) {
            {
                .name    = "Crop",
                .priv    = &rt_crop_sel,
                .max     = 7,
                .choices = CHOICES("1920x1080", "1920x960", "1920x800", "Full frame", "2560x1080", "2560x1440", "2880x1216", "3840x2160"),
                .help    = "Full frame: whole LV raw frame (FHD movie 2304x1290, 4K movie 4256x2214, incl. black borders)",
                .help2   = "2560/2880 crops need Canon movie size 4K (1:1 pixels); 2880x1216: 10-bit 23.98p only",
            },
            {
                .name    = "Duration",
                .priv    = &rt_dur_sel,
                .max     = 2,
                .choices = CHOICES("10 s", "20 s", "40 s"),
            },
            {
                .name    = "Format",
                .priv    = &rt_fmt_sel,
                .max     = 3,
                .choices = CHOICES("BIN 14-bit", "MLV 14-bit", "MLV 12-bit", "MLV 10-bit"),
                .help    = "BIN: Canon's bit order (PC converter). MLV: camera writes .MLV (pack unit set to ML order).",
            },
            {
                .name    = "REC diagnostics",
                .priv    = &rr_diag,
                .max     = 1,
                .help    = "ON: REC-button clips also write test files: ML/RTnn.IDX/.SYN, ML/RRKEYS.TXT, the full",
                .help2   = "log and USB copies in DCIM. REC button switch: the raw modes in Movie.",
            },
            {
                .name    = "Sync",
                .priv    = &rt_sync_sel,
                .max     = 2,
                .choices = CHOICES("auto", "IRQ", "timer"),
                .help    = "auto: frame-end IRQ if the survey shows it works, else HPTimer",
            },
            {
                .name   = "Start",
                .select = rt_select,
                .update = rt_update,
                .help   = "NOT recording. SET, close menu, wait for DONE (duration + ~5 s).",
                .help2  = "Writes ML/RTnn.BIN (~2 GB per 20 s). Freeze: pull battery.",
            },
            {
                .name   = "Pack test",
                .select = rt_pack_select,
                .update = rt_update,
                .help   = "v14.1: tries pack-unit bit 0, 12-bit, 10-bit on the LV raw; bands to ML/PACKTEST.BIN.",
                .help2  = "~3 s. Restores Canon's values. Freeze: pull battery.",
            },
            MENU_EOL,
        },
    },
};
#elif 0   /* v5.18 release cleanup: Debug > RAW video diagnostics not in the camera build (REC diagnostics forced off) */
static struct menu_entry rt_menu[] = {
    {
        .name   = "RAW video diagnostics",
        .select = menu_open_submenu,
        .help   = "Extra logging for raw clips (v4.88: the fixed-length test runs, BIN format",
        .help2  = "and pack test are left out of the build; R_TESTS brings them back).",
        .children = (struct menu_entry[]) {
            {
                .name    = "REC diagnostics",
                .priv    = &rr_diag,
                .max     = 1,
                .help    = "ON: REC-button clips also write test files: ML/RTnn.IDX/.SYN, ML/RRKEYS.TXT, the full",
                .help2   = "log and USB copies in DCIM. REC button switch: the raw modes in Movie.",
            },
            {
                .name    = "Sync",
                .priv    = &rt_sync_sel,
                .max     = 2,
                .choices = CHOICES("auto", "IRQ", "timer"),
                .help    = "Frame sync for clips. auto: frame-end IRQ if the survey shows it works, else HPTimer.",
            },
            MENU_EOL,
        },
    },
};
#endif

/* ---- export for USB: over PTP the R shows only files in DCIM/100EOS_R with
 * image-like names (v13.2 probe: RTPB0002.JPG visible; .TXT files, MISC and the
 * DCIM root hidden). v13.3 test: a file is listed only if its 4-digit number
 * is 0001-9999 AND unique in the folder (two names sharing a number: both
 * hidden). So each run's exports get their own numbers: run r -> RTLG(3r+1),
 * RTIX(3r+2), RTSY(3r+3) .JPG (runs 0..99 -> 0001..0300); status RTST0999.JPG.
 * Canon playback shows them as unreadable images; harmless. ---- */
#define RT_EXPORT_DIR "DCIM/100EOS_R/"

static void rt_copy_file(const char *src, const char *dst)
{
    int len = 0;
    uint8_t *b = read_entire_file(src, &len);
    if (!b) return;
    FILE *f = FIO_CreateFile(dst);
    if (f) { FIO_WriteFile(f, b, len); FIO_CloseFile(f); }
    fio_free(b);
}

static void rt_export(int run)
{
    char s[32], d[48];
    int n = 3 * run + 1;
    snprintf(d, sizeof(d), RT_EXPORT_DIR "RTLG%04d.JPG", n); rt_copy_file("ML/RECTEST.TXT", d);
    snprintf(s, sizeof(s), "ML/RT%02d.IDX", run); snprintf(d, sizeof(d), RT_EXPORT_DIR "RTIX%04d.JPG", n + 1); rt_copy_file(s, d);
    snprintf(s, sizeof(s), "ML/RT%02d.SYN", run); snprintf(d, sizeof(d), RT_EXPORT_DIR "RTSY%04d.JPG", n + 2); rt_copy_file(s, d);
}

/* status for USB: which plan ran, and what's left */
static void rt_status(const char *fmt, ...)
{
    char t[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof(t) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    n = MIN(n, (int)sizeof(t) - 2);
    t[n++] = '\n';
    FILE *f = FIO_CreateFile(RT_EXPORT_DIR "RTST0999.JPG");
    if (f) { FIO_WriteFile(f, t, n); FIO_CloseFile(f); }
}

/* ---- auto-run: ML/RTAUTO.TXT, unattended runs ----
 * Read 10 s after boot. Plans are separated by lines starting with "---";
 * each boot runs the next plan (ML/RTAUTO.POS holds its number). A plan has up
 * to 6 lines "<crop height|full> <seconds> [auto|irq|timer] [bin|mlv14|mlv12|mlv10]", e.g. "1080 20 auto mlv12",
 * or "pack" (v14 pack test);
 * '#' starts a comment. Waits up to 30 s for live view; without it (e.g. USB
 * cable in: PC-connection screen) nothing is used up. RTAUTO.POS is advanced
 * before the plan runs, so a freeze + battery pull skips that plan instead of
 * looping. After the last plan RTAUTO.TXT is renamed to RTAUTO.DON. */
#define RT_AUTO_CFG "ML/RTAUTO.TXT"
#define RT_AUTO_POS "ML/RTAUTO.POS"
#define RT_AUTO_DON "ML/RTAUTO.DON"

static int rt_auto_skipped;
static int rt_auto_parse(const char *t, int len, int (*runs)[5], int max)
{
    int n = 0, i = 0;
    while (i < len && n < max)
    {
        int v[5] = { -1, -1, -1, 0, 0 }, k = 0, vw = 0;
        while (i < len && t[i] != '\n')
        {
            char c = t[i];
            if (c == '#') { while (i < len && t[i] != '\n') i++; break; }
            if (c >= '0' && c <= '9' && k < 2)
            {
                int x = 0;
                while (i < len && t[i] >= '0' && t[i] <= '9') x = x * 10 + (t[i++] - '0');
                if (k == 0 && i + 1 < len && (t[i] == 'x' || t[i] == 'X') && t[i + 1] >= '0' && t[i + 1] <= '9')
                {                       /* v17: "WxH" crop, e.g. 2560x1440 */
                    vw = x; x = 0; i++;
                    while (i < len && t[i] >= '0' && t[i] <= '9') x = x * 10 + (t[i++] - '0');
                }
                v[k++] = x;
                continue;
            }
            if (k == 0 && (c == 'f' || c == 'F'))  /* "full": whole MEM1 frame */
            {
                v[k++] = 9999;
                while (i < len && t[i] != '\n' && t[i] != ' ' && t[i] != '\t' && t[i] != '\r') i++;
                continue;
            }
            if (k == 0 && (c == 'p' || c == 'P'))  /* "pack": pack test */
            {
                k = 9;
                while (i < len && t[i] != '\n') i++;
                break;
            }
            if (k >= 2 && (c == 'o' || c == 'O'))   /* "osd": REC status on screen during this run */
            {
                v[4] = 1;
                while (i < len && t[i] != '\n' && t[i] != ' ' && t[i] != '\t' && t[i] != '\r') i++;
                if (k < 4) k = 4;
                continue;
            }
            if ((k == 2 || k == 3) && (c == 'b' || c == 'B' || c == 'm' || c == 'M'))   /* format: bin, mlv14, mlv12 */
            {
                int twelve = 0, ten = 0;
                while (i < len && t[i] != '\n' && t[i] != ' ' && t[i] != '\t' && t[i] != '\r')
                {
                    if (t[i] == '1' && i + 1 < len && t[i + 1] == '2') twelve = 1;
                    if (t[i] == '1' && i + 1 < len && t[i + 1] == '0') ten = 1;
                    i++;
                }
                v[3] = (c == 'b' || c == 'B') ? 0 : ten ? 3 : twelve ? 2 : 1;
                k = 4;
                continue;
            }
            if (k == 2 && (c == 'a' || c == 'i' || c == 'I' || c == 't'))
            {
                v[2] = c == 'a' ? SYNC_AUTO : c == 't' ? SYNC_TIMER : SYNC_IRQ;
                k = 3;
                while (i < len && t[i] != '\n' && t[i] != ' ' && t[i] != '\t' && t[i] != '\r') i++;
                continue;
            }
            i++;
        }
        i++;
        if (k == 0) continue;           /* blank or comment line */
        if (k == 9) { runs[n][0] = -1; runs[n][1] = runs[n][2] = runs[n][3] = runs[n][4] = 0; n++; continue; }
        int cs = v[0] == 9999 && !vw ? RT_CROP_FULL : -1;
        for (int q = 0; q < COUNT(rt_crop_wh) && cs < 0 && v[0] > 0; q++)   /* "1080" = 1920x1080; v17: "WxH" */
            if (q != RT_CROP_FULL && rt_crop_wh[q][0] == (vw ? vw : 1920) && rt_crop_wh[q][1] == v[0]) cs = q;
        int ds = v[1] == 10 ? 0 : v[1] == 20 ? 1 : v[1] == 40 ? 2 : -1;
        if (k < 2 || cs < 0 || ds < 0) { rt_auto_skipped++; continue; }
        runs[n][0] = cs; runs[n][1] = ds; runs[n][2] = v[2] < 0 ? SYNC_AUTO : v[2]; runs[n][3] = v[3]; runs[n][4] = v[4];
        n++;
    }
    return n;
}

/* find plan k (0-based) in the text: start offset and length of its chunk; returns number of plans */
static int rt_auto_plan(const char *t, int len, int k, int *start, int *plen)
{
    int np = 0, ls = 0, cs = 0;
    *start = 0; *plen = 0;
    for (int i = 0; i <= len; i++)
    {
        if (i < len && t[i] != '\n') continue;
        int sep = i - ls >= 3 && t[ls] == '-' && t[ls + 1] == '-' && t[ls + 2] == '-';
        if (sep || i == len)
        {
            int end = sep ? ls : len;
            if (np == k) { *start = cs; *plen = end - cs; }
            np++;
            cs = i + 1;
        }
        ls = i + 1;
    }
    return np;
}

static int rt_read_int(const char *name, int dflt)
{
    int len = 0, v = 0, any = 0;
    char *b = (char *)read_entire_file(name, &len);
    if (!b) return dflt;
    for (int i = 0; i < len && b[i] >= '0' && b[i] <= '9'; i++) { v = v * 10 + b[i] - '0'; any = 1; }
    fio_free(b);
    return any ? v : dflt;
}

#if defined(R_TESTS) || defined(RT_HOST)   /* v4.88 cleanup: unattended plan runs (ML/RTAUTO), not built */
static void rt_write_int(const char *name, int v)
{
    char t[16];
    int n = snprintf(t, sizeof(t), "%d\n", v);
    FILE *f = FIO_CreateFile(name);
    if (f) { FIO_WriteFile(f, t, n); FIO_CloseFile(f); }
}

static void rt_auto_task(void *unused)
{
    msleep(10000);
    if (!is_file(RT_AUTO_CFG)) return;
    int len = 0;
    char *t = (char *)read_entire_file(RT_AUTO_CFG, &len);
    if (!t) return;
    int pos = rt_read_int(RT_AUTO_POS, 0), ps, pl;
    int np = rt_auto_plan(t, len, pos, &ps, &pl);
    int runs[6][5];
    rt_auto_skipped = 0;
    int n = pos < np ? rt_auto_parse(t + ps, pl, runs, 6) : 0;
    fio_free(t);
    if (pos >= np)
    {
        FIO_RemoveFile(RT_AUTO_DON);
        FIO_RenameFile(RT_AUTO_CFG, RT_AUTO_DON);
        FIO_RemoveFile(RT_AUTO_POS);
        rt_status("auto: all %d plans done", np);
        return;
    }
    for (int w = 0; w < 30 && !lv; w++) msleep(1000);
    if (!lv)
    {
        NotifyBox(6000, "Record test auto: no live view, plan %d of %d kept", pos + 1, np);
        rt_status("auto: plan %d of %d waiting (no live view at boot)", pos + 1, np);
        return;
    }
    rt_write_int(RT_AUTO_POS, pos + 1);     /* before running: a freeze can't repeat this plan */
    if (rt_auto_skipped)
    {
        NotifyBox(5000, "Record test auto: %d invalid line(s) skipped", rt_auto_skipped);
        msleep(5000);
    }
    if (!n) rt_status("auto: plan %d of %d has no valid runs", pos + 1, np);
    int first_run = -1;
    for (int i = 0; i < n; i++)
    {
        while (rt_busy) msleep(500);
        NotifyBox(3000, "Record test auto: plan %d/%d, run %d of %d", pos + 1, np, i + 1, n);
        rt_status("auto: plan %d of %d, run %d of %d in progress", pos + 1, np, i + 1, n);
        msleep(3000);
        rt_busy = 1;
        rt_last[0] = 0;
        if (runs[i][0] < 0) { rt_pack_task(0); continue; }   /* synchronous; clears rt_busy */
        rt_crop_sel = runs[i][0]; rt_dur_sel = runs[i][1]; rt_sync_sel = runs[i][2]; rt_fmt_sel = runs[i][3];
        rt_osd_run = runs[i][4];
        rt_task(0);                     /* synchronous; clears rt_busy */
        rt_osd_run = 0;
        if (first_run < 0) first_run = rt_run_id;
        msleep(3000);
    }
    if (pos + 1 >= np)
    {
        FIO_RemoveFile(RT_AUTO_DON);
        FIO_RenameFile(RT_AUTO_CFG, RT_AUTO_DON);
        FIO_RemoveFile(RT_AUTO_POS);
    }
    rt_status("auto: plan %d of %d done, runs RT%02d..RT%02d; last: %s", pos + 1, np, first_run, rt_run_id, rt_last);
    NotifyBox(10000, "Record test auto: plan %d of %d DONE (%d runs)", pos + 1, np, n);
}

#endif

static void rt_init(void *unused)
{
    task_create("rr_status", 0x1f, 0x1000, rr_status_task, 0);
    task_create("rr_mark", 0x1f, 0x1000, rr_mark_task, 0);
    menu_add("Movie", rr_menu, COUNT(rr_menu));       /* v5.142: 1080p raw, 4K raw cropped, 4K raw uncropped, HFR */
#ifdef R_TESTS
    menu_add("Debug", rt_menu, COUNT(rt_menu));
#endif
    menu_add("Shoot", sp_menu, COUNT(sp_menu));     /* v20 */
    task_create("sp_watch", 0x1f, 0x1000, sp_watch_task, 0);
#ifdef R_TESTS
    task_create("rt_auto", 0x1e, 0x2000, rt_auto_task, 0);
#endif
}

INIT_FUNC("rectest", rt_init);

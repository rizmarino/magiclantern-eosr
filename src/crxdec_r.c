/* riz v5.126 (EOS R): Debug > "CRX decode test" - first camera proof of Canon's HARDWARE CR3 (CRX) decoder,
 * for the M-Film darkroom (desk study ~/ml/ghidra/notes/crxdec-desk.md, 2026-12-21; research kits only).
 *
 * Decodes ONE lossless CRX image with Canon's own engine through its manager (algsmgr), the way Canon's in-camera
 * RAW processing does it (InnerDevelop: pm_fmTwainDevelop = small raw, pm_fmDevelop = full raw):
 *   ALGSMGR_StartDecodeForInner(sample, size, out, pitch_px, x, y, cmp1, cmp1_size, cb, ctx, 0, 0)  e066b3ee
 *   cb(ctx, out_or_1, size) from algsmgr's decode task: out = success, 1 = sample header rejected (clean).
 * Input, prepared on the PC from one of this camera's CR3s (tests/crx_host/crx_extract.py):
 *   ML/CRXDS.CMP + ML/CRXDS.SMP  small raw (1624x1080) CMP1 box payload (52 B) + track sample
 *   ML/CRXDF.CMP + ML/CRXDF.SMP  full raw (6888x4546)
 * Output: ML/CRXDS.OUT / ML/CRXDF.OUT ("CRXD" header + the decoded frame as the engine wrote it, packed),
 *         ML/LOGS/CRXDEC.LOG (open/append/close per line: survives a crash).
 * Every gate below guards a Canon assert (a crash): a CMP1 width not in the manager's table, a busy decoder.
 * An engine error or a decode over algsmgr's own 1000 ms timer also asserts inside Canon's code: battery pull.
 * Never clears the manager's per-Id init flag (each re-init leaks codec work memory): uses Canon's own pitches. */

#include <stdarg.h>
#include "dryos.h"
#include "menu.h"
#include "bmp.h"
#include "property.h"
#include "timer.h"
#include "fio-ml.h"
#include "exmem.h"

extern volatile int r_crx_busy;
int crxmem_take(uint32_t *a, uint32_t *s, char *why, int whylen);   /* crxmem_r.c: Canon's Mem1Place */
int crxmem_give(uint32_t a);            /* rectest_r.c: rawrec_running() includes it */

#define CD_MGR   0x5A80                    /* algsmgr manager pointer (DAT_e066b110) [decomp] */
#define CD_CTX   0x11AC8                   /* CRaw core ctx pointer [decomp] */
#define CD_DS    0x46E0C                   /* DsDefine RAM copy InnerDevelop reads pitches from [decomp] */
#define CD_LOG   "ML/LOGS/CRXDEC.LOG"
#define CD_VER   "v5.128"

typedef int (*cd_inner_t)(void *smp, uint32_t smp_size, void *out, uint32_t pitch_px, uint32_t x, uint32_t y,
                          void *cmp1, uint32_t cmp1_size, void (*cb)(void *, uint32_t, uint32_t), void *ctx,
                          uint32_t alt, uint32_t flag2);
#define CD_START_INNER ((cd_inner_t)0xE066B3EF)   /* ALGSMGR_StartDecodeForInner (Thumb) */

static int cd_track;                       /* 0 small raw, 1 full raw (plain int: 0 at every power-on) */
static int cd_where;                       /* 0 playback (waits for Play), 1 live view / now */
static volatile int cd_running;
static char cd_last[64] = "not run";
static struct semaphore *cd_sem;
static volatile uint32_t cd_a, cd_b, cd_n;
static volatile uint64_t cd_t;

static void cd_log(const char *fmt, ...)
{
    char buf[200];
    int n = snprintf(buf, sizeof(buf), "%7d ", get_ms_clock());
    va_list ap; va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    FILE *f = FIO_CreateFileOrAppend(CD_LOG);
    if (f) { FIO_WriteFile(f, buf, n); FIO_CloseFile(f); }
}

/* from algsmgr's decode task */
static void cd_cb(void *ctx, uint32_t a, uint32_t b)
{
    cd_a = a; cd_b = b; cd_t = get_us_clock(); cd_n++;
    give_semaphore(cd_sem);
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static int ram_ptr(uint32_t p) { return p >= 0x1000 && p < 0x40000000 && !(p & 3); }

/* clean + invalidate the D-cache lines of a range (DCCIMVAC), so cached reads see what the engine's DMA wrote */
static void cd_dcache_ci(uint32_t a, uint32_t n)
{
    for (uint32_t p = a & ~31; p < a + n; p += 32) asm volatile("mcr p15, 0, %0, c7, c14, 1" : : "r"(p) : "memory");
    asm volatile("dsb" : : : "memory");
}

/* a contiguous shoot-memory buffer: its uncached address, 4 KiB aligned */
static struct memSuite *cd_alloc(uint32_t size, uint32_t *unc)
{
    struct memSuite *s = shoot_malloc_suite_contig(size + 8192);
    if (!s) return 0;
    uint32_t a = (uint32_t)GetMemoryAddressOfMemoryChunk(GetFirstChunkFromSuite(s));
    *unc = ((uint32_t)UNCACHEABLE(a) + 4095) & ~4095;
    return s;
}

/* whole file into an uncached buffer (DMA), 4 MB at a time; bytes read or -1 */
static int cd_read(const char *fn, uint32_t buf, uint32_t max, uint32_t *ms)
{
    uint32_t size = 0;
    if (FIO_GetFileSize(fn, &size) || !size || size > max) { cd_log("%s: size %d (max %d)", fn, size, max); return -1; }
    FILE *f = FIO_OpenFile(fn, O_RDONLY);
    if (!f) { cd_log("%s: can't open", fn); return -1; }
    uint32_t t0 = get_ms_clock(), got = 0;
    while (got < size)
    {
        uint32_t k = size - got > (4 << 20) ? (4 << 20) : size - got;
        int r = FIO_ReadFile(f, (void *)(buf + got), k);
        if (r != (int)k) { cd_log("%s: read %d of %d at %d", fn, r, k, got); break; }
        got += k;
    }
    FIO_CloseFile(f);
    *ms = get_ms_clock() - t0;
    return got == size ? (int)size : -1;
}

struct cd_hdr
{
    char magic[4];                         /* "CRXD" */
    uint32_t hdr_size, ver, w, h, bits, pitch_px, pitch_b, us, a, b, out_size, lv;
};

static void cd_task(void *unused)
{
    cd_running = 1;
    r_crx_busy = 1;
    struct memSuite *S = 0, *O = 0;
    int keep = 0;                          /* a timeout: the engine may still write, so the buffers stay allocated */
    uint32_t mem1 = 0;                     /* full raw: Canon's Mem1Place, given back at the end */
    const int full = cd_track;
    const char *cmpf = full ? "ML/CRXDF.CMP" : "ML/CRXDS.CMP";
    const char *smpf = full ? "ML/CRXDF.SMP" : "ML/CRXDS.SMP";
    const char *outf = full ? "ML/CRXDF.OUT" : "ML/CRXDS.OUT";
    cd_log("---- CRX decode test " CD_VER ": %s raw, %s", full ? "full" : "small", cd_where ? "live view" : "playback");
    if (!cd_sem) cd_sem = create_named_semaphore("crx_dec", 0);
    while (take_semaphore(cd_sem, 1) == 0) ;

    if (!cd_where)
    {
        snprintf(cd_last, sizeof(cd_last), "waiting: press Play (20 s)");
        for (int i = 0; i < 200 && !PLAY_MODE; i++) msleep(100);
        if (!PLAY_MODE) { snprintf(cd_last, sizeof(cd_last), "not run: no Play mode in 20 s"); cd_log("abort: %s", cd_last); goto out; }
        msleep(1500);                      /* let playback settle (Canon decodes its own preview first) */
    }
    snprintf(cd_last, sizeof(cd_last), "running...");
    if (RECORDING) { snprintf(cd_last, sizeof(cd_last), "not while recording"); cd_log("abort: %s", cd_last); goto out; }

    uint32_t m = MEM(CD_MGR), c = MEM(CD_CTX);
    if (!ram_ptr(m) || !ram_ptr(c) || !ram_ptr(MEM(m + 0x10)))
    { snprintf(cd_last, sizeof(cd_last), "no algsmgr (%x %x)", m, c); cd_log("abort: %s", cd_last); goto out; }
    uint32_t st = MEM(m + 0x10);
    cd_log("mgr %08x w58 %d w5c %d w78 %d w7c %d | init6 %d init7 %d initF %d | cur %08x state %d | lv %d play %d",
           m, MEM(m + 0x58), MEM(m + 0x5C), MEM(m + 0x78), MEM(m + 0x7C), MEM(m + 0x13C), MEM(m + 0x140),
           MEM(m + 0x160), MEM(m + 0x118), MEM(st + 0x1C), lv, PLAY_MODE);
    cd_log("ctx %08x mode %x work %08x size %x bump %08x | DS pitch28 %d sm240 %d w1e0 %d",
           c, MEM(c + 0x10), MEM(c + 8), MEM(c + 0xC), MEM(c + 0x14), MEM(CD_DS + 0x28), MEM(CD_DS + 0x240),
           MEM(CD_DS + 0x1E0));

    /* the CMP1 first (52 B), then the buffers sized from it */
    uint32_t cmp_size = 0;
    if (FIO_GetFileSize(cmpf, &cmp_size) || cmp_size != 52)
    { snprintf(cd_last, sizeof(cd_last), "%s missing / not 52 B", cmpf + 3); cd_log("abort: %s (%d)", cd_last, cmp_size); goto out; }
    uint32_t smp_size = 0;
    if (FIO_GetFileSize(smpf, &smp_size) || smp_size < 4096 || smp_size > (48 << 20))
    { snprintf(cd_last, sizeof(cd_last), "%s missing / bad size", smpf + 3); cd_log("abort: %s (%d)", cd_last, smp_size); goto out; }
    const uint32_t W = full ? 6888 : 1624, H = full ? 4546 : 1080;
    const uint32_t pitch_px = full ? 6896 : 1624;                 /* Canon's: DsDefine +0x28 / +0x240 [ROM] */
    const uint32_t pitch_b = pitch_px * 14 / 8, out_size = pitch_b * H;

    uint32_t sbuf = 0, obuf = 0;
    if (!(S = cd_alloc(((smp_size + 4095) & ~4095) + 4096, &sbuf)))
    { snprintf(cd_last, sizeof(cd_last), "no %d KB for the sample", smp_size >> 10); cd_log("abort: %s", cd_last); goto out; }
    if (!full && !(O = cd_alloc(out_size, &obuf)))
    { snprintf(cd_last, sizeof(cd_last), "no %d KB for the output", out_size >> 10); cd_log("abort: %s", cd_last); goto out; }
    uint32_t cbuf = sbuf + ((smp_size + 4095) & ~4095);
    uint32_t rms = 0, cms = 0;
    if (cd_read(smpf, sbuf, smp_size, &rms) < 0 || cd_read(cmpf, cbuf, 52, &cms) < 0)
    { snprintf(cd_last, sizeof(cd_last), "can't read the input files"); cd_log("abort: %s", cd_last); goto out; }
    if (full)                              /* v5.128: the output goes into Canon's own develop buffer (Mem1Place) */
    {
        uint32_t ms = 0;
        int r = crxmem_take(&obuf, &ms, cd_last, sizeof(cd_last));
        if (r) { cd_log("abort: %s (crxmem_take %d; see CRXMEM.LOG)", cd_last, r); obuf = 0; goto out; }
        mem1 = obuf;
        cd_log("Canon's Mem1Place %08x +%08x for the output", obuf, ms);
    }
    cd_log("sample %d B at %08x read in %d ms | CMP1 at %08x | out %d B at %08x (pitch %d px, %d B)",
           smp_size, sbuf, rms, cbuf, out_size, obuf, pitch_px, pitch_b);
    for (int k = 0; k < 3; k++)            /* the three rows checked after: untouched output shows (uncached writes) */
    {
        uint32_t row = obuf + (H * k / 2 - (k == 2)) * pitch_b;
        for (uint32_t i = 0; i < pitch_b; i += 4) MEM(row + i) = 0xA5A5A5A5;
    }

    const uint8_t *cp = (const uint8_t *)cbuf;
    uint32_t w = be32(cp + 8), h = be32(cp + 12), d = cp[0x18], pl = cp[0x19] >> 4, lvl = cp[0x1A] & 0xF;
    uint32_t hs = (uint32_t)cp[0x1E] << 8 | cp[0x1F];
    cd_log("CMP1 %08x %dx%d %d-bit planes %d levels %d mdathdr %d", be32(cp), w, h, d, pl, lvl, hs);

    /* GATES: each one guards a Canon assert */
    if (w != W || h != H || d != 14 || pl != 4 || lvl != 0)
    { snprintf(cd_last, sizeof(cd_last), "CMP1 is not the R's %s raw", full ? "full" : "small"); cd_log("abort: %s", cd_last); goto out; }
    if (full ? (MEM(m + 0x58) != W) : (MEM(m + 0x5C) != W || MEM(m + 0x58) == W))
    { snprintf(cd_last, sizeof(cd_last), "width table differs: would assert"); cd_log("abort: %s", cd_last); goto out; }
    if (MEM(m + 0x118) || MEM(st + 0x1C))
    { snprintf(cd_last, sizeof(cd_last), "decoder busy"); cd_log("abort: %s", cd_last); goto out; }
    uint32_t init = MEM(m + (full ? 0x13C : 0x140));
    if (!init && MEM(c + 8) + MEM(c + 0xC) - MEM(c + 0x14) < 0x2000)
    { snprintf(cd_last, sizeof(cd_last), "codec work area nearly full"); cd_log("abort: %s", cd_last); goto out; }

    uint32_t bump0 = MEM(c + 0x14);
    cd_n = 0;
    cd_log("start (init flag %d)", init);
    uint64_t t0 = get_us_clock();
    int rc = CD_START_INNER((void *)sbuf, smp_size, (void *)obuf, pitch_px, 0, 0, (void *)cbuf, 52, cd_cb, (void *)0xC0DE, 0, 0);
    cd_log("StartDecodeForInner -> %d", rc);
    if (rc & 1) { snprintf(cd_last, sizeof(cd_last), "start refused (%d)", rc); goto out; }
    int to = take_semaphore(cd_sem, 3000);           /* > algsmgr's own 1000 ms timer */
    uint32_t us = cd_n ? (uint32_t)(cd_t - t0) : 0;
    cd_log("after: n %d a %08x b %d, %d us | cur %08x state %d init %d bump %08x (was %08x)",
           cd_n, cd_a, cd_b, us, MEM(m + 0x118), MEM(st + 0x1C), MEM(m + (full ? 0x13C : 0x140)), MEM(c + 0x14), bump0);
    if (to) { keep = 1; snprintf(cd_last, sizeof(cd_last), "TIMEOUT: restart the camera"); cd_log("TIMEOUT: no callback in 3 s"); goto out; }
    if (cd_a != obuf)
    { snprintf(cd_last, sizeof(cd_last), "error callback a=%d b=%d", cd_a, cd_b); cd_log("error callback (sample rejected)"); goto out; }

    /* untouched words in three rows; then the read-speed / coherence check M-Film needs (1 MB from the middle) */
    int un[3];
    for (int k = 0; k < 3; k++)
    {
        uint32_t row = obuf + (H * k / 2 - (k == 2)) * pitch_b, n = 0;
        for (uint32_t i = 0; i + 4 <= W * 14 / 8; i += 4) n += MEM(row + i) == 0xA5A5A5A5;
        un[k] = n;
    }
    uint32_t mid = obuf + (out_size / 2 & ~4095), len = 1 << 20, s1 = 0, s2 = 0;
    uint64_t ta = get_us_clock();
    for (uint32_t i = 0; i < len; i += 4) s1 += MEM(mid + i);
    uint64_t tb = get_us_clock(), tc = tb, td = tb;
    if (!mem1)                             /* the 2nd GB has no cached alias */
    {
        cd_dcache_ci((uint32_t)CACHEABLE(mid), len);
        tc = get_us_clock();
        for (uint32_t i = 0; i < len; i += 4) s2 += MEM((uint32_t)CACHEABLE(mid) + i);
        td = get_us_clock();
    }
    cd_log("untouched words in rows 0 / mid / last: %d %d %d | 1 MB sum uncached %08x in %d us, cached %08x in %d us (invalidate %d us)",
           un[0], un[1], un[2], s1, (int)(tb - ta), s2, (int)(td - tc), (int)(tc - tb));

    struct cd_hdr hd = { {'C','R','X','D'}, sizeof(struct cd_hdr), 1, W, H, 14, pitch_px, pitch_b, us, cd_a, cd_b, out_size, lv };
    uint32_t tw = get_ms_clock(), cp_us = 0;
    FILE *f = FIO_CreateFile(outf);
    int wr = -1;
    if (f)
    {
        FIO_WriteFile(f, &hd, sizeof(hd));
        wr = 0;
        for (uint32_t o = 0; o < out_size; )
        {
            uint32_t k = out_size - o > (4 << 20) ? (4 << 20) : out_size - o;
            uint32_t src = obuf + o;
            if (mem1)
            {
                uint32_t t = get_us_clock();
                for (uint32_t i = 0; i < k; i += 4) MEM(sbuf + i) = MEM(src + i);
                cp_us += get_us_clock() - t;
                src = sbuf;
            }
            if (FIO_WriteFile(f, (void *)src, k) != (int)k) { wr = -1; break; }
            o += k;
        }
        FIO_CloseFile(f);
    }
    cd_log("%s %s in %d ms (copy out of Canon's buffer %d ms)", outf, wr ? "NOT written" : "written", get_ms_clock() - tw, cp_us / 1000);
    snprintf(cd_last, sizeof(cd_last), "OK %d ms decode%s", us / 1000, wr ? ", write failed" : "");
    cd_log("OK: decoded in %d us", us);

out:
    if (!keep)
    {
        msleep(100);
        if (mem1 && crxmem_give(mem1)) { cd_log("Canon's buffer give-back unconfirmed"); snprintf(cd_last, sizeof(cd_last), "give-back unconfirmed: restart"); }
        if (O) shoot_free_suite(O);
        if (S) shoot_free_suite(S);
    }
    else if (mem1) cd_log("Canon's buffer kept (timeout): no RAW processing before a restart");
    cd_log("done: %s", cd_last);
    r_crx_busy = 0;
    cd_running = 0;
}

static MENU_SELECT_FUNC(cd_select)
{
    if (cd_running) return;
    task_create("crx_dec", 0x1e, 0x4000, cd_task, 0);
}

static MENU_UPDATE_FUNC(cd_update)
{
    MENU_SET_VALUE("%s", cd_last);
}

static struct menu_entry cd_menu[] = {
    {
        .name    = "CRX decode track",
        .priv    = &cd_track,
        .max     = 1,
        .choices = CHOICES("Small raw (1624x1080)", "Full raw (6888x4546)"),
        .help    = "Which CR3 image Canon's decoder gets: ML/CRXDS.* or ML/CRXDF.*",
        .help2   = "Full: output into Canon's own 52 MB develop buffer.",
    },
    {
        .name    = "CRX decode where",
        .priv    = &cd_where,
        .max     = 1,
        .choices = CHOICES("Playback (press Play)", "Live view (now)"),
        .help    = "Playback: press Play within 20 s after Run; it runs there.",
        .help2   = "Playback at power-on.",
    },
    {
        .name    = "CRX decode test",
        .select  = cd_select,
        .update  = cd_update,
        .icon_type = IT_ACTION,
        .help    = "Canon's hardware CR3 decoder, one image. Log: LOGS/CRXDEC.LOG",
        .help2   = "May freeze (battery pull). Result: ML/CRXDS.OUT / CRXDF.OUT.",
    },
};

static void cd_init(void *unused) { menu_add("Debug", cd_menu, COUNT(cd_menu)); }
INIT_FUNC("crx_dec", cd_init);

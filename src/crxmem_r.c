/* riz v5.127 (EOS R): Debug > "CRX mem test" - can ML borrow Canon's own 52.5 MiB develop output buffer
 * ("Mem1Place", SRM map id 0x12, request 0x4C) for the full-raw hardware CR3 decode? (research kits only)
 * Desk: ~/ml/ghidra/notes/crxdec-mem-desk.md (route B1, section 4). NO decode here: request, test, give back.
 *   alloc  0xE04EB8D5(ignored, cbr, ctx)    -> cbr(ctx, addr, size) later, from the RscMgr task
 *   free   0xE04EB91F(addr != 0, cbr, ctx)  -> cbr(ctx, 0)
 * The request can PARK instead of failing (a conflicting region in use: no callback until it is freed), and a
 * second waiter on the same id asserts, so the active part runs only in playback and only when SRM's own
 * bitmap says the grant is immediate. Everything before that is passive reads of RAM ML already knows.
 * 2nd-GB CPU access: word reads/writes only (a byte-read survey of that range froze the camera, lv-survey v7). */

#include "dryos.h"
#include "menu.h"
#include "bmp.h"
#include "property.h"
#include "fio-ml.h"
#include <stdarg.h>

extern volatile int r_crx_busy;            /* rectest_r.c: rawrec_running() includes it */

#define CM_OBJP   0x5124                   /* *(0x5124) = RscMgr/SRM object [ROM, DAT_e04ebccc] */
#define CM_BITMAP 0x35F28                  /* SRM allocated-id bitmap, 4 words [ROM DAT_e04504b8] */
#define CM_WAITP  0x6FBC                   /* -> waiter array [id] */
#define CM_MAPTBL 0x7050                   /* + 4*mode -> per-id record ptrs {addr, size} */
#define CM_REQ4C  ((void (*)(int, void *, void *))0xE04EB8D5)          /* Mem1Place alloc [ROM, checked] */
#define CM_FREE4C ((void (*)(uint32_t, void *, void *))0xE04EB91F)     /* Mem1Place free  [ROM, checked] */
#define CM_LOG    "ML/LOGS/CRXMEM.LOG"
#define CM_NEED   54861128                 /* full-raw output: 6896 px * 14 bit / 8 * 4546 rows */

static struct semaphore *cm_sem;
static volatile uint32_t cm_a, cm_s, cm_n, cm_fn;
static volatile int cm_running;
static char cm_last[64] = "not run";

static void cm_log(const char *fmt, ...)
{
    char buf[200];
    int n = snprintf(buf, sizeof(buf), "%7d ", get_ms_clock());
    va_list ap; va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    FILE *f = FIO_CreateFileOrAppend(CM_LOG);
    if (f) { FIO_WriteFile(f, buf, n); FIO_CloseFile(f); }
}

/* both from the RscMgr task: record and wake, nothing else */
static void cm_cb(void *ctx, uint32_t a, uint32_t s) { cm_a = a; cm_s = s; cm_n++; give_semaphore(cm_sem); }
static void cm_fcb(void *ctx, uint32_t z) { cm_fn++; give_semaphore(cm_sem); }

static int ram_ptr(uint32_t p) { return p >= 0x1000 && p < 0x40000000 && !(p & 3); }
static int rom_or_ram(uint32_t p) { return ram_ptr(p) || (p >= 0xE0000000 && p < 0xE2000000 && !(p & 3)); }
static int bit(int id) { return (MEM(CM_BITMAP + 4 * (id >> 5)) >> (id & 31)) & 1; }

/* the passive part: SRM's state as Canon sees it; returns the mode, -1 if SRM isn't where the desk says */
static int cm_dump(const char *where)
{
    uint32_t o = MEM(CM_OBJP);
    if (!ram_ptr(o)) { cm_log("%s: SRM object %08x not in RAM", where, o); return -1; }
    int m = MEM(o + 0x150);
    cm_log("%s: srm %08x mode %d prev %d | bitmap %08x %08x %08x %08x | play %d lv %d",
           where, o, m, MEM(o + 0x168), MEM(CM_BITMAP), MEM(CM_BITMAP + 4), MEM(CM_BITMAP + 8), MEM(CM_BITMAP + 12),
           PLAY_MODE, lv);
    uint32_t w = MEM(CM_WAITP);
    cm_log("%s: waiters %08x [12]=%08x [13]=%08x [25]=%08x | list88 %08x->%08x list8c %08x->%08x", where,
           w, ram_ptr(w) ? MEM(w + 0x48) : 0, ram_ptr(w) ? MEM(w + 0x4C) : 0, ram_ptr(w) ? MEM(w + 0x94) : 0,
           MEM(o + 0x88), ram_ptr(MEM(o + 0x88)) ? MEM(MEM(o + 0x88) + 4) : 0,
           MEM(o + 0x8C), ram_ptr(MEM(o + 0x8C)) ? MEM(MEM(o + 0x8C) + 4) : 0);
    if (m == 0 || m == 2 || m == 3 || m == 5)
    {
        uint32_t t = MEM(CM_MAPTBL + 4 * m);
        static const int ids[] = { 0x12, 0x13, 0x25, 0x16, 0x2C, 0x31 };
        for (int i = 0; i < 6; i++)
        {
            uint32_t r = rom_or_ram(t) ? MEM(t + 4 * ids[i]) : 0;
            cm_log("%s: map[%d][%02x] rec %08x: %08x +%08x", where, m, ids[i], r,
                   rom_or_ram(r) ? MEM(r) : 0, rom_or_ram(r) ? MEM(r + 4) : 0);
        }
    }
    cm_log("%s: in use 12 %d 13 %d 25 %d 2c %d 31 %d 3e %d 45 %d 26 %d 2b %d 2a %d 34 %d 2d %d", where,
           bit(0x12), bit(0x13), bit(0x25), bit(0x2C), bit(0x31), bit(0x3E), bit(0x45), bit(0x26), bit(0x2B),
           bit(0x2A), bit(0x34), bit(0x2D));
    return m;
}

static void cm_task(void *unused)
{
    cm_running = 1;
    r_crx_busy = 1;
    int parked = 0;
    cm_log("---- CRX mem test v5.127");
    if (!cm_sem) cm_sem = create_named_semaphore("crx_mem", 0);
    while (take_semaphore(cm_sem, 1) == 0) ;

    cm_dump(lv ? "LV" : "here");             /* where the menu was opened */

    snprintf(cm_last, sizeof(cm_last), "waiting: press Play (20 s)");
    for (int i = 0; i < 200 && !PLAY_MODE; i++) msleep(100);
    if (!PLAY_MODE) { snprintf(cm_last, sizeof(cm_last), "LV part only: no Play in 20 s"); goto out; }
    msleep(1500);
    snprintf(cm_last, sizeof(cm_last), "running...");
    if (RECORDING) { snprintf(cm_last, sizeof(cm_last), "not while recording"); goto out; }

    int m = cm_dump("play");
    /* GATES: each one guards a Canon assert or a parked request */
    if (m != 0 && m != 2 && m != 3 && m != 5)
    { snprintf(cm_last, sizeof(cm_last), "SRM mode %d: would assert", m); goto out; }
    if (bit(0x12) || bit(0x2C) || (m == 0 && bit(0x31)))
    { snprintf(cm_last, sizeof(cm_last), "would WAIT: not asked (OK result)"); goto out; }
    uint32_t w = MEM(CM_WAITP);
    if (w && (!ram_ptr(w) || MEM(w + 0x48)))
    { snprintf(cm_last, sizeof(cm_last), "a waiter is there: not asked"); goto out; }

    cm_n = 0;
    cm_log("asking for Mem1Place");
    uint64_t t0 = get_us_clock();
    CM_REQ4C(0, cm_cb, (void *)0xC0DE);
    if (take_semaphore(cm_sem, 2000))
    {
        parked = 1;
        cm_log("NO CALLBACK in 2 s: parked (bit12 %d, waiter %08x); waiting for it to give it back", bit(0x12),
               ram_ptr(w = MEM(CM_WAITP)) ? MEM(w + 0x48) : 0);
        snprintf(cm_last, sizeof(cm_last), "PARKED: no RAW processing; restart");
        while (take_semaphore(cm_sem, 1000)) ;   /* until Canon grants it (or power-off) */
        cm_log("late grant: %08x +%08x", cm_a, cm_s);
        goto give_back;
    }
    uint32_t us = (uint32_t)(get_us_clock() - t0);
    cm_log("Mem1Place %08x +%08x (%d B) in %d us | bit12 %d", cm_a, cm_s, cm_s, us, bit(0x12));
    if ((cm_a & 0xFFF) || cm_s < CM_NEED || cm_a < 0x40000000 || cm_a > 0xBFFFFFFF - cm_s)
    { cm_log("unexpected address/size: no CPU test"); snprintf(cm_last, sizeof(cm_last), "odd grant %08x +%x", cm_a, cm_s); goto give_back; }

    /* CPU access: aligned words, a breadcrumb before each kind (a hang names its step) */
    const uint32_t offs[5] = { 0, 4096, (cm_s / 2) & ~3, CM_NEED - 4, cm_s - 4 };
    cm_log("reading 5 words");
    for (int i = 0; i < 5; i++) cm_log("rd %08x = %08x", cm_a + offs[i], MEM(cm_a + offs[i]));
    cm_log("writing 5 words");
    for (int i = 0; i < 5; i++) MEM(cm_a + offs[i]) = 0x5A000000 ^ offs[i];
    int ok = 0;
    for (int i = 0; i < 5; i++)
    {
        uint32_t v = MEM(cm_a + offs[i]);
        ok += v == (0x5A000000 ^ offs[i]);
        cm_log("wr/rd %08x -> %08x", cm_a + offs[i], v);
    }
    uint32_t s1 = 0;
    uint64_t ta = get_us_clock();
    for (uint32_t i = 0; i < (1 << 20); i += 4) s1 += MEM(cm_a + 8192 + i);
    uint32_t rus = (uint32_t)(get_us_clock() - ta);
    cm_log("1 MB word reads: %d us (%d KB/s), sum %08x | pattern %d of 5", rus, rus ? (int)(1024000000ULL / rus) : 0, s1, ok);
    snprintf(cm_last, sizeof(cm_last), "%s: %08x, %d KB, %d MB/s", ok == 5 ? "OK" : "RAM BAD", cm_a, cm_s >> 10,
             rus ? (int)(1000000 / rus) : 0);

give_back:
    cm_fn = 0;
    CM_FREE4C(cm_a, cm_fcb, (void *)0xC0DE);
    int to = take_semaphore(cm_sem, 2000);
    cm_log("given back: cb %d (timeout %d) bit12 %d", cm_fn, to, bit(0x12));
    if (to) snprintf(cm_last, sizeof(cm_last), "give-back unconfirmed: restart");
    if (parked && !to) snprintf(cm_last, sizeof(cm_last), "was parked, now given back");
    cm_dump("after");

out:
    cm_log("done: %s", cm_last);
    r_crx_busy = 0;
    cm_running = 0;
}

int crxmem_give(uint32_t a);

/* v5.128, for the CRX decode test's full raw: the same gated request, as a function.
 * 0 = granted (*a, *s set); -1 = a gate said no (why set, nothing asked); -2 = it parked: waited for the late
 * grant, gave it back, why set (Canon RAW processing safe again). Call only from an ML task (playback or LV:
 * camera v5.127 showed only 0x2B in use in photo LV, 0x26 in playback; neither conflicts with 0x12 in mode 0). */
int crxmem_take(uint32_t *a, uint32_t *s, char *why, int whylen)
{
    if (!cm_sem) cm_sem = create_named_semaphore("crx_mem", 0);
    while (take_semaphore(cm_sem, 1) == 0) ;
    cm_log("---- crxmem_take (CRX decode test, full raw)");
    int m = cm_dump("take");
    if (RECORDING) { snprintf(why, whylen, "not while recording"); return -1; }
    if (m != 0 && m != 2 && m != 3 && m != 5) { snprintf(why, whylen, "SRM mode %d: would assert", m); return -1; }
    if (bit(0x12) || bit(0x2C) || (m == 0 && bit(0x31))) { snprintf(why, whylen, "Canon buffer in use: would WAIT"); return -1; }
    uint32_t w = MEM(CM_WAITP);
    if (w && (!ram_ptr(w) || MEM(w + 0x48))) { snprintf(why, whylen, "Canon buffer: a waiter is there"); return -1; }
    cm_n = 0;
    uint64_t t0 = get_us_clock();
    CM_REQ4C(0, cm_cb, (void *)0xC0DE);
    if (take_semaphore(cm_sem, 2000))
    {
        cm_log("take: NO CALLBACK in 2 s: parked; waiting for it to give it back");
        while (take_semaphore(cm_sem, 1000)) ;
        crxmem_give(cm_a);
        snprintf(why, whylen, "Canon buffer parked, given back");
        return -2;
    }
    cm_log("take: Mem1Place %08x +%08x in %d us", cm_a, cm_s, (int)(get_us_clock() - t0));
    if ((cm_a & 0xFFF) || cm_s < CM_NEED || cm_a < 0x40000000 || cm_a > 0xBFFFFFFF - cm_s)
    {
        crxmem_give(cm_a);
        snprintf(why, whylen, "odd grant %08x +%x", cm_a, cm_s);
        return -1;
    }
    *a = cm_a; *s = cm_s;
    return 0;
}

/* 0 = Canon confirmed */
int crxmem_give(uint32_t a)
{
    cm_fn = 0;
    CM_FREE4C(a, cm_fcb, (void *)0xC0DE);
    int to = take_semaphore(cm_sem, 2000);
    cm_log("give: %08x cb %d (timeout %d) bit12 %d", a, cm_fn, to, bit(0x12));
    return to ? -1 : 0;
}

static MENU_SELECT_FUNC(cm_select)
{
    if (cm_running) return;
    task_create("crx_mem", 0x1e, 0x4000, cm_task, 0);
}

static MENU_UPDATE_FUNC(cm_update) { MENU_SET_VALUE("%s", cm_last); }

static struct menu_entry cm_menu[] = {
    {
        .name    = "CRX mem test",
        .select  = cm_select,
        .update  = cm_update,
        .icon_type = IT_ACTION,
        .help    = "Borrow Canon's 52 MB develop buffer, test it, give it back.",
        .help2   = "Run, then press Play within 20 s. Log: LOGS/CRXMEM.LOG",
    },
};

static void cm_init(void *unused) { menu_add("Debug", cm_menu, COUNT(cm_menu)); }
INIT_FUNC("crx_mem", cm_init);

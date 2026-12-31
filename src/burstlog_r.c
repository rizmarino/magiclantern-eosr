/* R: freeze log for full-buffer silent bursts (EOS R 1.8.0, v5.151 test builds only: make R_BURSTLOG=y).
 *
 * While a burst runs, a task looks every 10 ms at Canon's two memory pools (malloc heap; AllocateMemory: free and largest free
 * block) and at the 4 step lists of the release engine (ConcurrentFlow: *0xEC10, 4 x 0x630), and notes the lowest values and
 * any step that does not finish. Nothing is written to the card during a burst: a second task writes ML/LOGS/BURST.TXT after
 * it, or once a step is stuck. At Canon's FIRST assert the registers and the stack are kept (bl_assert_entry); if it is a
 * failed AllocateMemory they hold the size asked for. debug.c puts that and the log so far into the crash log. */
#include "burstlog_r.h"
#ifndef BL_HOST
#include "bmp.h"
#include "silentlv_r.h"
#include "heapext_r.h"
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "logtext.h"
#include "arm-mcr.h"
#include "version.h"
extern int GetSizeOfMaxRegion(int *max_region);
#define RD(a) (*(volatile uint32_t *)(a))
#define BL_STR(a) ((const char *)(a))
#endif

#define BL_LOG    "ML/LOGS/BURST.TXT"
#define BL_BUF    32768             /* 256 ML blocks x ~36, or 4 stops x 2 x 36 changes x ~100 */
#define BL_HEAP   0x2885C           /* Canon's malloc status: +8 total, +0x18 peak used, +0x1C used */
#define BL_UNITS  4
#define BL_STUCK  1500              /* ms without a step finishing before it is logged */
#define BL_SHOW   3000              /* ... and shown on the screen */
#define BL_PTR(p) ((p) >= 0x1000 && !((p) & 3) && ((p) < 0x80000000 || ((p) >= 0xE0000000 && (p) < 0xE2000000)))

struct bl_unit { uint32_t table, name, n, fin; uint32_t wait[2]; };   /* wait: steps started, not finished */
static struct { uint32_t table, fin, since, said; } bl_seen[BL_UNITS];
static struct bl_unit bl_snap[BL_UNITS];                              /* taken inside Canon's assert */
static int bl_snap_heap;
struct { uint32_t r[8], sp, lr; } bl_regs;                            /* r4-r11 at the first assert (asm below) */
volatile int bl_asserted;
static char bl_where[100];                                            /* "at file:line, task:address" of the first assert */
static char bl_first[400];                                            /* what the first assert was about */
#define BL_NOMEM  0xE05528A5        /* AllocateMemory that must not fail (FUN_e0552814): return address of its assert */

static int bl_on = 1, bl_hold, bl_holds, bl_low, bl_low_all, bl_frames, bl_big_low, bl_max_low, bl_max_all, bl_stuck;
static uint32_t bl_t0, bl_last_frame, bl_worst;
static char bl_worst_at[80];
static char *bl_buf[2];
static volatile int bl_len[2], bl_cur, bl_lost;

static void bl_printf(const char *fmt, ...)
{
    char s[240];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s, sizeof(s), lt_get(fmt), ap);
    va_end(ap);
    n = COERCE(n, 0, (int)sizeof(s) - 1);
    uint32_t old = cli();
    int b = bl_cur;
    if (bl_buf[b] && bl_len[b] + n <= BL_BUF) { memcpy(bl_buf[b] + bl_len[b], s, n); bl_len[b] += n; }
    else bl_lost++;
    sei(old);
}

static int bl_heap(void)      { return (int)(RD(BL_HEAP + 8) - RD(BL_HEAP + 0x1C)); }
/* free bytes of the AllocateMemory pool, read straight from its header (GetMemoryInformation takes a lock) */
static int bl_pool(void)
{
    uint32_t m = RD(0x50BC);
    return m >= 0x1000 && !(m & 3) && m < 0x40000000 ? (int)RD(m + 0x28) : 0;
}
/* Off since test9 (make a build with -DBL_POOLSCAN to have it back): the ROM walks the whole free list (~1000 pieces in a full
 * hold) with interrupts off, and the log did that every 10 ms. test6 and test8 locked up without an error in such holds. */
#ifndef BL_POOLSCAN
#define bl_pool_max() 0
#else
static int bl_pool_max(void)        /* its largest free block (Canon's own function, takes the pool's lock for a moment) */
{
    int n = 0;
    return bl_pool() && !GetSizeOfMaxRegion(&n) ? n : 0;
}
#endif
static int bl_heap_boot(void) { return (int)(RD(BL_HEAP + 8) - RD(BL_HEAP + 0x18)); }

/* copy one step list; 0 = not in use (or it changed during the copy) */
static int bl_read(int k, struct bl_unit *u)
{
    uint32_t base = RD(0xEC10);
    if (!BL_PTR(base) || base >= 0x80000000) return 0;
    uint32_t p = base + k * 0x630;
    u->table = RD(p + 4); u->n = RD(p); u->name = RD(p + 8);
    if (!u->table || !BL_PTR(u->table) || !u->n || u->n > 64) return 0;
    u->fin = RD(p + 0x614);
    u->wait[0] = u->wait[1] = 0;
    for (uint32_t i = 0; i < u->n; i++)
        if (RD(p + 0x20 + i * 0x18) == 1) u->wait[i >> 5] |= 1u << (i & 31);
    return RD(p + 4) == u->table;
}

static const char *bl_name(uint32_t a)
{
    return a >= 0xE0000000 && a < 0xE2000000 ? BL_STR(a) : "?";
}

/* "LvSilentHiContiOneshot_CONTI 14 PoWaitCapready + 11 ShootExposure" */
static void bl_describe(const struct bl_unit *u, char *s, int size)
{
    int n = snprintf(s, size, "%s", bl_name(u->name)), first = 1;
    for (uint32_t i = 0; i < u->n && n < size - 1; i++)
        if (u->wait[i >> 5] >> (i & 31) & 1)
        {
            n += snprintf(s + n, size - n, "%s%d %s", first ? " " : " + ", (int)i, bl_name(RD(u->table + i * 0x20 + 0x18)));
            first = 0;
        }
}

/* Map of the AllocateMemory pool for ML/LOGS/POOL.BIN (read on the PC, tools/pool_map.py): every block's size and the first word
 * of its contents (they lie back to back from +0x60 to the end mark, +0x4C), then Canon's own list of the free blocks. Taken
 * WITHOUT the pool's lock, so Canon is never kept waiting. A walk that meets a bad size is tried again; the longest one is
 * kept, with the place where it stopped. test6 allowed 3000 blocks and threw such a walk away: all its maps were empty. */
#define BL_MAPN   12000
#define BL_MAPF   800
#define BL_POOLF  "ML/LOGS/POOL.BIN"
struct bl_map
{
    uint32_t magic, kind, burst, photo, ms, first, n, pool_free, pool_max, end, tries, us, stop, stop_w[2], nfree;
    uint32_t e[BL_MAPN + BL_MAPF][2];
};
enum { BL_REST = 1, BL_TIGHT = 2, BL_FAILED = 3 };
static struct bl_map *bl_map;               /* outside the pool it describes (bmp.c, r_screen_mem) */
typedef char bl_map_fits[sizeof(struct bl_map) <= R_SCREEN_DIAG ? 1 : -1];
static volatile int bl_map_ready;           /* holds a map that is not on the card yet */
static int bl_map_low;                      /* largest block when the last map of this burst was taken */

static int bl_map_walk(uint32_t m)
{
    uint32_t a = m + 0x60, end = RD(m + 0x4C);
    int n = 0;
    bl_map->first = a; bl_map->end = end; bl_map->stop = 0;
    if (end <= a || end - a > 0x4000000) { bl_map->stop = a; return 0; }
    while (a < end)
    {
        uint32_t s = RD(a + 8), len = s & ~1u;
        if (len < 0x10 || (len & 3) || len > end - a || n >= BL_MAPN)
        { bl_map->stop = a; bl_map->stop_w[0] = s; bl_map->stop_w[1] = RD(a + 4); break; }
        bl_map->e[n][0] = s; bl_map->e[n][1] = len > 0x10 ? RD(a + 0x10) : 0;
        n++; a += len;
    }
    return n;
}
static int bl_map_take(int kind, uint32_t ms)
{
#ifndef BL_POOLSCAN
    return 0;
#endif
    uint32_t m = RD(0x50BC), t0 = (uint32_t)get_us_clock();
    if (!bl_map || (bl_map_ready && bl_map_ready >= kind) || !bl_pool()) return 0;
    bl_map_ready = 0;
    bl_map->magic = 0x324D5050; bl_map->kind = kind; bl_map->burst = bl_holds; bl_map->photo = bl_frames; bl_map->ms = ms;
    bl_map->pool_free = bl_pool(); bl_map->pool_max = bl_pool_max();
    int n = 0, t = 0, best = 0, f = 0;
    do { n = bl_map_walk(m); t++; if (n > best) best = n; } while (bl_map->stop && t < 3);
    if (n < best && t < 6) { n = bl_map_walk(m); t++; }
    bl_map->n = n; bl_map->tries = t;
    /* free blocks: a ring through +4, its head is inside the pool's own struct (m + 0x10) */
    uint32_t end = bl_map->end;
    for (uint32_t a = RD(m + 0x14); f < BL_MAPF && a >= m + 0x60 && a < end && !(a & 3); a = RD(a + 4), f++)
    { bl_map->e[n + f][0] = a; bl_map->e[n + f][1] = RD(a + 8); }
    bl_map->nfree = f; bl_map->us = (uint32_t)get_us_clock() - t0;
    bl_map_ready = kind;
    return n;
}

/* called from ML's assert handler (interrupt or any task): copy only */
void bl_assert(void)
{
    if (bl_asserted) return;
    for (int k = 0; k < BL_UNITS; k++)
        if (!bl_read(k, &bl_snap[k])) bl_snap[k].n = 0;
    bl_snap_heap = bl_heap();
    bl_asserted = 1;

    const char *w = strstr(get_assert_msg(), "\nat ");
    if (w) { snprintf(bl_where, sizeof(bl_where), "%s", w + 4); char *q = strchr(bl_where, '\n'); if (q) *q = 0; }
    uint32_t sp = bl_regs.sp;
    int n = 0;
    if (sp < 0x1000 || sp >= 0x40000000 || (sp & 3)) return;
    if (bl_regs.lr == BL_NOMEM)     /* its locals: +8 largest, +0xC free, +0x10 total, +0x14 blocks used, +0x18 free; +0x24 caller */
    {
        bl_map_ready = 0;
        bl_map_take(BL_FAILED, bl_t0);
        n = snprintf(bl_first, sizeof(bl_first), "NO MEMORY: asked %d, largest %d,\nfree %d of %d, blocks %d + %d free,\nfrom %x\n",
                     (int)bl_regs.r[1], (int)RD(sp + 8), (int)RD(sp + 0xC), (int)RD(sp + 0x10),
                     (int)RD(sp + 0x14), (int)RD(sp + 0x18), RD(sp + 0x24));
    }
    n += snprintf(bl_first + n, sizeof(bl_first) - n, "stack:");
    for (int i = 0, k = 0; i < 128 && k < 12; i++)                    /* return addresses into Canon's code */
    {
        uint32_t a = RD(sp + i * 4);
        if ((a & 1) && ((a >= 0xE0040000 && a < 0xE1300000) || (a >= 0x02200000 && a < 0x02300000)))
        { n += snprintf(bl_first + n, sizeof(bl_first) - n, " %x", a); k++; }
    }
}
const char *bl_first_msg(void) { return bl_asserted ? bl_first : ""; }
/* for the screen: where the first assert was and, for a failed allocation, the sizes; no stack */
const char *bl_screen_msg(void)
{
    static char s[260];
    char *e = strstr(bl_first, "stack:");
    int n = e ? (int)(e - bl_first) : 0;
    snprintf(s, sizeof(s), "FIRST ERROR: %s\n%s", bl_where, bl_first);
    int k = strlen("FIRST ERROR: ") + strlen(bl_where) + 1 + n;
    if (e && k < (int)sizeof(s)) s[k] = 0;
    return s;
}
/* the burst so far, for the crash log: it is in memory until the burst is over */
const char *bl_text(int *len) { int b = bl_cur; *len = bl_len[b]; return bl_buf[b]; }

/* No live view: the setting (0 off, 1 always, 21 = 1 in 2, 31 = 1 in 3) and gaps so far; the difference is the burst's */
static void bl_gaps(void)
{
#ifndef BL_HOST
    int with, without, late, mode = slv_stats(&with, &without, &late);
    bl_printf(LT("no live view: mode %d, gaps with live view %d, without %d, late readings dropped %d\n"), mode, with, without, late);
#endif
}

/* Why does Canon end a burst that is still held? Everything its decision (FUN_e01d7bb2) looks at, noted on every change: by the
 * task every 10 ms and from our own steps (slv: at = 1 AFTER begins (11: without live view), 2 AFTER ends, 3 EXIT ends). The last BL_ST changes are
 * written when no photo came for 400 ms with room in the buffer, and what followed when the next one comes. Reads only. */
#define BL_ST 40
#define BL_SV 14
struct bl_st { uint32_t ms, at, photo, v[BL_SV]; };
static struct bl_st bl_st[BL_ST];
static volatile uint32_t bl_st_n;
static uint32_t bl_st_said;
static int bl_stops, bl_stopped;
static void bl_st_read(uint32_t *v)
{
    static const uint32_t f[BL_SV][2] = {
        { 0xB254, 0 }, { 0xB254, 0x74 },                                    /* release request: state, ended at the press */
        { 0xB208, 0x4DC }, { 0xB208, 0x52C }, { 0xB208, 0x870 },            /* stop asked for, ?, AF kind */
        { 0xB208, 0x464 }, { 0xB254, 0x70 },                                /* photos in this burst, limit (0 = none) */
        { 0xB200, 4 }, { 0xB200, 0x48 },                                    /* WaitRel flags, those that do not count */
        { 0xB238, 0x90 }, { 0xB238, 8 }, { 0xB238, 0x40 }, { 0xB238, 0x44 },/* LvCtrl: busy flags, state, ?, started */
        { 0xB21C, 0x6C },                                                   /* the reason Canon noted when it last stopped */
    };
    for (int i = 0; i < BL_SV; i++)
    {
        uint32_t p = RD(f[i][0]);
        v[i] = p >= 0x1000 && p < 0x40000000 && !(p & 3) ? RD(p + f[i][1]) : 0xBAD;
    }
}
void bl_state(int at)
{
    uint32_t v[BL_SV], now = get_ms_clock();
    bl_st_read(v);
    uint32_t old = cli();
    if (at || !bl_st_n || memcmp(v, bl_st[(bl_st_n - 1) % BL_ST].v, sizeof(v)))
    {
        struct bl_st *s = &bl_st[bl_st_n % BL_ST];
        s->ms = now; s->at = at; s->photo = bl_frames;
        memcpy(s->v, v, sizeof(v));
        bl_st_n++;
    }
    sei(old);
}
static void bl_st_print(void)
{
    uint32_t end = bl_st_n, i = bl_st_said;
    if (end - i > BL_ST - 4) i = end - (BL_ST - 4);
    for (; i != end; i++)
    {
        struct bl_st s = bl_st[i % BL_ST];
        const uint32_t *v = s.v;
        bl_printf(LT("  s %d p%d at%d: rel %x %x, stop %x %x af %x, n %d max %d, wait %x/%x, lv %x st %x %x %x, why %x\n"), (int)(s.ms - bl_t0), (int)s.photo, (int)s.at,
                  v[0], v[1], v[2], v[3], v[4], (int)v[5], (int)v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13]);
    }
    bl_st_said = end;
}
/* now, places free in the buffer, a photo was just taken */
static void bl_st_step(uint32_t now, int room, int photo)
{
    if (photo && bl_stopped) { bl_printf(LT("went on:\n")); bl_st_print(); bl_stopped = 0; }
    if (!photo && !bl_stopped && bl_stops < 4 && room > 3 && now - bl_last_frame > 400)
    {
        bl_stopped = 1; bl_stops++;
        bl_printf(LT("STOPPED after photo %d, room for %d:\n"), bl_frames, room);
        bl_st_print();
    }
}

/* one look; now = ms, p = { release counter, free shots, job state } */
static void bl_step(uint32_t now, const uint32_t *p)
{
    static uint32_t rel;
    static int have, assert_said;
    char s[200];
    int h = bl_heap(), big = bl_pool(), mx = bl_pool_max(), active = 0, show = 0;

    if (bl_asserted && !assert_said)
    {
        assert_said = 1;
        bl_printf(LT("ASSERT at %d ms, heap free %d K, %s\n"), (int)(now - bl_t0), bl_snap_heap / 1024, get_assert_msg());
        for (int k = 0; k < BL_UNITS; k++)
            if (bl_snap[k].n)
            {
                bl_describe(&bl_snap[k], s, sizeof(s));
                bl_printf(LT("  list %d: %d of %d steps done, waiting: %s\n"), k, (int)bl_snap[k].fin, (int)bl_snap[k].n, s);
            }
    }

    if (!have) { have = 1; rel = p[0]; }
    if (p[0] != rel)
    {
        if (!bl_hold)
        {
            bl_hold = 1; bl_holds++; bl_frames = 0; bl_t0 = now; bl_low = h; bl_big_low = big; bl_max_low = mx; bl_stuck = 0; bl_stops = bl_stopped = 0; bl_map_low = 160 * 1024; bl_worst = 0; bl_worst_at[0] = 0;
            memset(bl_seen, 0, sizeof(bl_seen));
            bl_printf(LT("\n# burst %d, heap free %d K, lowest since power-on %d K, other pool %d K, largest block %d K\n"), bl_holds, h / 1024,
                      bl_heap_boot() / 1024, big / 1024, mx / 1024);
            bl_gaps();
        }
        bl_frames += p[0] - rel;
        rel = p[0]; bl_last_frame = now;
        bl_printf(LT("%d ms: photo %d, room %d, heap %d K low %d, pool %d K low %d, block %d K low %d\n"), (int)(now - bl_t0), bl_frames, (int)p[1],
                  h / 1024, bl_low / 1024, big / 1024, bl_big_low / 1024, mx / 1024, bl_max_low / 1024);
    }
    if (!bl_hold) return;
    bl_st_step(now, (int)p[1], now == bl_last_frame);
    if (h < bl_low) bl_low = h;
    if (big < bl_big_low) bl_big_low = big;
    if (mx < bl_max_low) bl_max_low = mx;
    if (!bl_max_all || bl_max_low < bl_max_all) bl_max_all = bl_max_low;
    if (mx + 4096 <= bl_map_low && !bl_asserted)        /* tighter than the last map of this burst: take a new one */
    {
        bl_map_low = mx;
        if (bl_map_ready == BL_TIGHT) bl_map_ready = 0;
        bl_map_take(BL_TIGHT, now - bl_t0);
    }
    if (!bl_low_all || bl_low < bl_low_all) bl_low_all = bl_low;

    for (int k = 0; k < BL_UNITS; k++)
    {
        struct bl_unit u;
        if (!bl_read(k, &u)) { bl_seen[k].table = 0; continue; }
        active = 1;
        if (u.table != bl_seen[k].table || u.fin != bl_seen[k].fin)
        {
            bl_seen[k].table = u.table; bl_seen[k].fin = u.fin; bl_seen[k].since = now; bl_seen[k].said = 0;
            continue;
        }
        uint32_t t = now - bl_seen[k].since;
        if (t > bl_worst && t >= 100)
        {
            bl_worst = t;
            bl_describe(&u, bl_worst_at, sizeof(bl_worst_at));
        }
        if (t >= BL_STUCK && t - bl_seen[k].said >= BL_STUCK)
        {
            bl_seen[k].said = t;
            bl_describe(&u, s, sizeof(s));
            bl_printf(LT("%d ms: NO PROGRESS for %d ms, heap %d K, room for %d, job %x, list %d: %d of %d done, waiting: %s\n"),
                      (int)(now - bl_t0), (int)t, h / 1024, (int)p[1], p[2], k, (int)u.fin, (int)u.n, s);
            bl_stuck = 1;
            if (t >= BL_SHOW && !bl_asserted) show = 1;
        }
    }
    /* last: the message box may wait for the display, the log lines above are already in the buffer */
    if (show) NotifyBox(60000, "Burst stuck. Memory now %dK, lowest %dK\n%s", h / 1024, bl_low / 1024, s);

    if (!active && !p[2] && now - bl_last_frame > 3000)
    {
        bl_hold = 0;
        bl_printf(LT("# end: %d photos in %d ms, heap free %d K, lowest %d K (since power-on %d K), other pool lowest %d K, largest block lowest %d K, longest wait %d ms: %s\n"), bl_frames,
                  (int)(bl_last_frame - bl_t0), h / 1024, bl_low / 1024, bl_heap_boot() / 1024, bl_big_low / 1024,
                  bl_max_low / 1024, (int)bl_worst, bl_worst_at);
        bl_gaps();
    }
}

#ifndef BL_HOST
static void bl_task(void *unused)
{
    uint32_t p[3];
    while (!ml_shutdown_requested)
    {
        bl_state(0); st_burst_props(p); bl_step(get_ms_clock(), p);
        msleep(bl_hold ? 10 : 50);
    }
}

/* also called for the crash log (debug.c) */
void bl_map_save(void)
{
    if (!bl_map_ready) return;
    FILE *f = FIO_CreateFileOrAppend(BL_POOLF);
    if (f) { FIO_WriteFile(f, bl_map, sizeof(*bl_map) - sizeof(bl_map->e) + (bl_map->n + bl_map->nfree) * 8); FIO_CloseFile(f); }
    bl_map_ready = 0;
}

/* where ML's own blocks are, for the map */
extern int mem_ml_block(int i, uint32_t *ptr, int *len, const char **file, int *line);
static void bl_list_ml(void)
{
    uint32_t p; int len, line; const char *file;
    bl_printf("ML blocks:\n");
    for (int i = 0, n = 1; i < n; i++)
    {
        n = mem_ml_block(i, &p, &len, &file, &line);
        if (p) bl_printf("  %x %d %s:%d\n", p, len, file, line);
    }
}

static void bl_write_task(void *unused)
{
    int said = -1;
    uint8_t *mm = r_screen_mem(R_SCREEN_DIAGMEM);
    if (mm) bl_map = UNCACHEABLE(mm);                                /* written to the card by DMA */
    bl_buf[1] = fio_malloc(BL_BUF);
    bl_buf[0] = fio_malloc(BL_BUF);
    if (!bl_buf[0] || !bl_buf[1]) return;
    for (int i = 0; i < 100 && !lt_ready(); i++) msleep(100);      /* the log text is loaded by another task */
    int big = bl_pool();
    bl_printf(LT("\n=== power-on, %s, heap free %d K, lowest since power-on %d K, other pool %d K, largest block %d K\n"), build_id, bl_heap() / 1024,
              bl_heap_boot() / 1024, big / 1024, bl_pool_max() / 1024);
#ifndef BL_POOLSCAN
    bl_printf(LT("largest block and pool map: not measured in this build (0 K)\n"));
#endif
    bl_printf(LT("screen buffers outside the pool: %d (%x), lent to the heap: %d K (%d)\n"), r_screen_mem_ok, (uint32_t)mm, heapext_size / 1024, heapext_err);
    while (1)
    {
        msleep(1000);
        if (bl_hold && !bl_stuck) continue;                            /* no card write during a burst */
        if (bl_on && !bl_hold && !bl_asserted)
        {
            bl_map_save();                                             /* the tightest moment of the last burst */
            if (said != bl_holds && !bl_len[bl_cur])                   /* the text is on the card: now the pool at rest */
            {
                said = bl_holds;
                bl_list_ml();
                bl_map_take(BL_REST, 0);
                bl_map_save();
            }
        }
        int b = bl_cur;
        if (!bl_len[b]) continue;
        uint32_t old = cli();
        bl_cur = !b;
        sei(old);
        FILE *f = bl_on ? FIO_CreateFileOrAppend(BL_LOG) : NULL;
        if (f) { FIO_WriteFile(f, bl_buf[b], bl_len[b]); FIO_CloseFile(f); }
        bl_len[b] = 0;
    }
}

static MENU_UPDATE_FUNC(bl_update)
{
    if (bl_asserted) MENU_SET_WARNING(MENU_WARN_INFO, "Canon reported an error since power-on.");
    if (bl_low_all) MENU_SET_VALUE("%s, heap low %dK", bl_on ? "ON" : "OFF", bl_low_all / 1024);
    MENU_SET_HELP("Now: heap %dK, other pool %dK.", bl_heap() / 1024, bl_pool() / 1024);
}

/* Canon's assert calls this first: keep r4-r11, sp, lr of the first one, then ML's normal handler */
void __attribute__((naked, used)) bl_assert_entry(void)
{
    asm volatile(
        "ldr   ip, 2f\n"
        "ldr   ip, [ip]\n"
        "cmp   ip, #0\n"
        "bne   1f\n"
        "ldr   ip, 3f\n"
        "stmia ip, {r4-r11}\n"
        "str   sp, [ip, #32]\n"
        "str   lr, [ip, #36]\n"
        "1: b.w my_assert_handler\n"
        ".align 2\n"
        "2: .word bl_asserted\n"
        "3: .word bl_regs\n");
}
struct menu_entry bl_menu[] = {
    {
        .name   = "Freeze log",
        .priv   = &bl_on,
        .max    = 1,
        .update = bl_update,
        .help   = "Test build: largest free memory block and any stuck step in a burst.",
        .help2  = "ON: written to " BL_LOG " after each burst.",
    },
};
static void bl_init(void *unused)
{
    menu_add("Shoot", bl_menu, COUNT(bl_menu));
    task_create("burstlog", 0x18, 0x1000, bl_task, 0);
    task_create("burstlog_w", 0x1e, 0x1000, bl_write_task, 0);
}
INIT_FUNC("burstlog_r", bl_init);
#endif

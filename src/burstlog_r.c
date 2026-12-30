/* R: freeze log for full-buffer silent bursts (EOS R 1.8.0, v5.151 test builds only: make R_BURSTLOG=y).
 *
 * Read-only: no hooks, no writes to Canon memory. While a burst runs, a task looks every 10 ms at Canon's malloc heap and at
 * the 4 step lists of the release engine (ConcurrentFlow: *0xEC10, 4 x 0x630), and notes the lowest free heap and any step
 * that does not finish. A second task writes ML/LOGS/BURST.TXT, so a blocked card does not stop the first one. */
#include "burstlog_r.h"
#ifndef BL_HOST
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "logtext.h"
#include "arm-mcr.h"
#include "version.h"
#include "heapext_r.h"
#define RD(a) (*(volatile uint32_t *)(a))
#define BL_STR(a) ((const char *)(a))
#endif

#define BL_LOG    "ML/LOGS/BURST.TXT"
#define BL_BUF    8192
#define BL_HEAP   0x2885C           /* Canon's malloc status: +8 total, +0x18 peak used, +0x1C used */
#define BL_UNITS  4
#define BL_STUCK  1500              /* ms without a step finishing before it is logged */
#define BL_SHOW   3000              /* ... and shown on the screen */
#define BL_PTR(p) ((p) >= 0x1000 && !((p) & 3) && ((p) < 0x80000000 || ((p) >= 0xE0000000 && (p) < 0xE2000000)))

struct bl_unit { uint32_t table, name, n, fin; uint32_t wait[2]; };   /* wait: steps started, not finished */
static struct { uint32_t table, fin, since, said; } bl_seen[BL_UNITS];
static struct bl_unit bl_snap[BL_UNITS];                              /* taken inside Canon's assert */
static volatile int bl_asserted;
static int bl_snap_heap;

static int bl_on = 1, bl_hold, bl_holds, bl_low, bl_low_all, bl_frames, bl_big_low;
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

/* called from ML's assert handler (interrupt or any task): copy only */
void bl_assert(void)
{
    if (bl_asserted) return;
    for (int k = 0; k < BL_UNITS; k++)
        if (!bl_read(k, &bl_snap[k])) bl_snap[k].n = 0;
    bl_snap_heap = bl_heap();
    bl_asserted = 1;
}

/* one look; now = ms, p = { release counter, free shots, job state } */
static void bl_step(uint32_t now, const uint32_t *p)
{
    static uint32_t rel;
    static int have, assert_said;
    char s[200];
    int h = bl_heap(), big = bl_pool(), active = 0, show = 0;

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
            bl_hold = 1; bl_holds++; bl_frames = 0; bl_t0 = now; bl_low = h; bl_big_low = big; bl_worst = 0; bl_worst_at[0] = 0;
            memset(bl_seen, 0, sizeof(bl_seen));
            bl_printf(LT("\n# burst %d, heap free %d K, lowest since power-on %d K, other pool %d K\n"), bl_holds, h / 1024,
                      bl_heap_boot() / 1024, big / 1024);
        }
        bl_frames += p[0] - rel;
        rel = p[0]; bl_last_frame = now;
        bl_printf(LT("%d ms: photo %d, room for %d, heap %d K, lowest %d K, other pool %d K\n"), (int)(now - bl_t0), bl_frames, (int)p[1],
                  h / 1024, bl_low / 1024, big / 1024);
    }
    if (!bl_hold) return;
    if (h < bl_low) bl_low = h;
    if (big < bl_big_low) bl_big_low = big;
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
            if (t >= BL_SHOW) show = 1;
        }
    }
    /* last: the message box may wait for the display, the log lines above are already in the buffer */
    if (show) NotifyBox(60000, "Burst stuck. Memory now %dK, lowest %dK\n%s", h / 1024, bl_low / 1024, s);

    if (!active && !p[2] && now - bl_last_frame > 3000)
    {
        bl_hold = 0;
        bl_printf(LT("# end: %d photos in %d ms, heap free %d K, lowest %d K (since power-on %d K), other pool lowest %d K, longest wait %d ms: %s\n"), bl_frames,
                  (int)(bl_last_frame - bl_t0), h / 1024, bl_low / 1024, bl_heap_boot() / 1024, bl_big_low / 1024,
                  (int)bl_worst, bl_worst_at);
    }
}

#ifndef BL_HOST
static void bl_task(void *unused)
{
    uint32_t p[3];
    while (!ml_shutdown_requested)
    {
        if (bl_on) { st_burst_props(p); bl_step(get_ms_clock(), p); }
        msleep(bl_hold ? 10 : 50);
    }
}

static void bl_write_task(void *unused)
{
    bl_buf[1] = fio_malloc(BL_BUF);
    bl_buf[0] = fio_malloc(BL_BUF);
    if (!bl_buf[0] || !bl_buf[1]) return;
    for (int i = 0; i < 100 && !lt_ready(); i++) msleep(100);      /* the log text is loaded by another task */
    int big = bl_pool();
    bl_printf(LT("\n=== power-on, %s, heap free %d K, lowest since power-on %d K, other pool %d K, lent %d K (%d)\n"), build_id, bl_heap() / 1024,
              bl_heap_boot() / 1024, big / 1024, heapext_size / 1024, heapext_err);
    while (1)
    {
        msleep(1000);                   /* a card write per second at most: it must not disturb the burst */
        int b = bl_cur;
        if (!bl_len[b]) continue;
        uint32_t old = cli();
        bl_cur = !b;
        sei(old);
        FILE *f = FIO_CreateFileOrAppend(BL_LOG);
        if (f) { FIO_WriteFile(f, bl_buf[b], bl_len[b]); FIO_CloseFile(f); }
        bl_len[b] = 0;
    }
}

static MENU_UPDATE_FUNC(bl_update)
{
    if (!bl_on) return;
    if (!bl_low_all) MENU_SET_VALUE("ON, no burst yet");
    else MENU_SET_VALUE("ON, lowest %dK", bl_low_all / 1024);
    MENU_SET_HELP("Canon heap %dK free (%dK of it lent by ML), other pool %dK.", bl_heap() / 1024, heapext_size / 1024, bl_pool() / 1024);
}
struct menu_entry bl_menu[] = {
    {
        .name   = "Freeze log",
        .priv   = &bl_on,
        .max    = 1,
        .update = bl_update,
        .help   = "Test build: lowest free memory and any stuck step in a burst.",
        .help2  = "Written to " BL_LOG ".",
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

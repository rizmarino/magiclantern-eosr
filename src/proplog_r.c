/* EOS R Debug > Canon settings log (v5.57, R_TESTS research build).
 *
 * Purpose: find the Canon property that switches Movie > High Frame Rate, so ML can later toggle it itself (the taller
 * HFR sets need HFR off -> set -> HFR on). Registers ONE property slave for ~1100 candidate IDs (classes 0x8000..0x8005,
 * 0x0201, 0x0204, 0x0205), keeps the first value it is given for each and logs every later change with old / new data
 * to ML/LOGS/PROPLOG.TXT. Read-only: never requests a change. Started from the menu only (not at boot: the slave stays
 * registered until power-off, and Canon's heap is tight at boot). Usage: start it, toggle Canon's HFR off / on once,
 * wait 2 s; the file is appended about once a second. */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "property.h"

extern void *_prop_cleanup(void *token, unsigned property);   /* stubs.S, as prop-debug.c uses it */

#define PL_LOG   "ML/LOGS/PROPLOG.TXT"
#define PL_W     8                      /* words kept per property */
#define PL_NEV   512

struct pl_prop { uint32_t id, len, seen, w[PL_W]; };
struct pl_ev { uint32_t ms, id, len, mode, oldw[4], neww[PL_W]; };

static const struct { uint32_t base, n; } pl_ranges[] = {
    { 0x80000000, 0x100 }, { 0x80010000, 0x80 }, { 0x80020000, 0x80 }, { 0x80030000, 0x80 }, { 0x80040000, 0x80 },
    { 0x80050000, 0x80 }, { 0x02010000, 0x40 }, { 0x02040000, 0x40 }, { 0x02050000, 0x80 },
};
static unsigned *pl_ids;
static struct pl_prop *pl_p;
static struct pl_ev *pl_ev;
static int pl_n, pl_started, pl_task_on;
static volatile int pl_head, pl_tail, pl_lost, pl_base_n, pl_calls;
static void *pl_token;

static void pl_token_handler(void *token) { pl_token = token; }

static void pl_copy(uint32_t *dst, const void *addr, uint32_t len, int nw)
{
    const uint8_t *s = addr;
    uint8_t *d = (uint8_t *)dst;
    memset(dst, 0, nw * 4);
    uint32_t n = len < (uint32_t)nw * 4 ? len : (uint32_t)nw * 4;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void *pl_handler(unsigned property, void *priv, void *addr, unsigned len)
{
    pl_calls++;
    for (int i = 0; i < pl_n; i++)
    {
        if (pl_ids[i] != property) continue;
        struct pl_prop *p = &pl_p[i];
        uint32_t w[PL_W];
        pl_copy(w, addr, len, PL_W);
        if (!p->seen)
        {
            p->seen = 1; p->len = len; memcpy(p->w, w, sizeof(w));
            pl_base_n++;
        }
        else if (p->len != len || memcmp(p->w, w, sizeof(w)))
        {
            int h = pl_head, nh = (h + 1) % PL_NEV;
            if (nh == pl_tail) pl_lost++;
            else
            {
                struct pl_ev *e = &pl_ev[h];
                e->ms = get_ms_clock(); e->id = property; e->len = len; e->mode = MEM(0xef24 + 0xc);
                memcpy(e->oldw, p->w, sizeof(e->oldw)); memcpy(e->neww, w, sizeof(w));
                pl_head = nh;
            }
            p->len = len; memcpy(p->w, w, sizeof(w));
        }
        break;
    }
    return (void *)_prop_cleanup(pl_token, property);
}

static char pl_buf[4096];
static int pl_len;
static FILE *pl_f;
static void pl_flush(void) { if (pl_len && pl_f) FIO_WriteFile(pl_f, pl_buf, pl_len); pl_len = 0; }
static void pl_printf(const char *fmt, ...)
{
    if (pl_len > (int)sizeof(pl_buf) - 300) pl_flush();
    va_list ap;
    va_start(ap, fmt);
    pl_len += vsnprintf(pl_buf + pl_len, sizeof(pl_buf) - pl_len, fmt, ap);
    va_end(ap);
}

static void pl_task(void *unused)
{
    pl_task_on = 1;
    int base_done = 0, lost_seen = 0;
    msleep(1500);                               /* Canon delivers the current values right after the registration */
    while (1)
    {
        int have = pl_head != pl_tail || !base_done || pl_lost != lost_seen;
        if (have && (pl_f = FIO_CreateFileOrAppend(PL_LOG)))
        {
            if (!base_done)
            {
                pl_printf("\n# Canon settings log (v5.57): %d IDs watched, %d delivered at start (t=%d, mode %d)\n", pl_n, pl_base_n,
                          get_ms_clock(), (int)MEM(0xef24 + 0xc));
                for (int i = 0; i < pl_n; i++)
                    if (pl_p[i].seen)
                    {
                        pl_printf("base %08x len %d:", (int)pl_ids[i], (int)pl_p[i].len);
                        for (int k = 0; k < PL_W && k * 4 < (int)pl_p[i].len; k++) pl_printf(" %08x", (int)pl_p[i].w[k]);
                        pl_printf("\n");
                    }
                base_done = 1;
            }
            while (pl_tail != pl_head)
            {
                struct pl_ev *e = &pl_ev[pl_tail];
                pl_printf("t=%d mode %d chg %08x len %d: old", (int)e->ms, (int)e->mode, (int)e->id, (int)e->len);
                for (int k = 0; k < 4; k++) pl_printf(" %08x", (int)e->oldw[k]);
                pl_printf(" -> new");
                for (int k = 0; k < PL_W && k * 4 < (int)e->len; k++) pl_printf(" %08x", (int)e->neww[k]);
                pl_printf("\n");
                pl_tail = (pl_tail + 1) % PL_NEV;
            }
            if (pl_lost != lost_seen) { pl_printf("!! %d changes lost (ring full)\n", pl_lost - lost_seen); lost_seen = pl_lost; }
            pl_flush();
            FIO_CloseFile(pl_f); pl_f = 0;
        }
        msleep(1000);
    }
}

static void pl_select(void *priv, int delta)
{
    if (pl_started) { NotifyBox(2000, "Canon settings log: already on (until power-off)"); return; }
    int n = 0;
    for (unsigned r = 0; r < COUNT(pl_ranges); r++) n += pl_ranges[r].n;
    pl_ids = malloc(n * sizeof(unsigned));
    pl_p = malloc(n * sizeof(struct pl_prop));
    pl_ev = malloc(PL_NEV * sizeof(struct pl_ev));
    if (!pl_ids || !pl_p || !pl_ev)
    {
        if (pl_ids) free(pl_ids);
        if (pl_p) free(pl_p);
        if (pl_ev) free(pl_ev);
        pl_ids = 0; pl_p = 0; pl_ev = 0;
        NotifyBox(3000, "Canon settings log: not enough memory");
        return;
    }
    memset(pl_p, 0, n * sizeof(struct pl_prop));
    int k = 0;
    for (unsigned r = 0; r < COUNT(pl_ranges); r++)
        for (uint32_t j = 0; j < pl_ranges[r].n; j++) pl_ids[k++] = pl_ranges[r].base + j;
    pl_n = n;
    pl_started = 1;
    task_create("proplog", 0x1e, 0x1000, pl_task, 0);
    prop_register_slave(pl_ids, pl_n, pl_handler, 0, pl_token_handler);
    NotifyBox(3000, "Canon settings log ON: toggle HFR off/on, wait 2 s");
}

static MENU_UPDATE_FUNC(pl_update)
{
    if (!pl_started) MENU_SET_VALUE("OFF");
    else MENU_SET_VALUE("ON, %d IDs, %d changes", pl_base_n, (pl_head - pl_tail + PL_NEV) % PL_NEV);
    if (pl_lost) MENU_SET_WARNING(MENU_WARN_INFO, "%d changes lost (ring full)", pl_lost);
}

static struct menu_entry pl_menu[] = {
    {
        .name   = "Canon settings log",
        .select = pl_select,
        .update = pl_update,
        .help   = "Read-only: logs Canon setting (property) changes to " PL_LOG ". Stays on until power-off.",
        .help2  = "To find the HFR switch: SET, then Canon menu HFR Disable -> Enable, wait 2 s.",
    },
};

static void pl_init(void *unused)
{
    menu_add("Debug", pl_menu, COUNT(pl_menu));
}

INIT_FUNC("proplog_r", pl_init);

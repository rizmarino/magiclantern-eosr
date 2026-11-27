/* R: Debug > HFR tap probe (EOS R 1.8.0, v5.28). Personal diagnostic, R_TESTS builds only, not for upstream.
 *
 * Question (desk H1b, ~/ml/ghidra/notes/hfr-probe-desk.md; v5.27 Sensor regs log, camera 2026-11-27): Canon's HFR
 * mode runs 59.94/50 in standby (m_SensorMode 8, slot 0/1, SAP 922 rows) and switches to 119.88/100 (mode 9, slot
 * 10/11, HD 900, 786 rows) only while Canon itself records. Does Canon's raw tap (lv_save_raw) still deliver a fresh
 * frame per frame-end IRQ there, at what period, at which MEM1 address and size?
 *
 * Run: arm from the menu, close the menu; the probe turns the tap on (Canon's default 14-bit, NO pack or width
 * writes), hooks the MEM1 port-3 completion callback (as the recorder does) and for up to 25 s logs every IRQ
 * (DIGIC us timer, hashes of rows 30 and 760, mode/slot tag) and every change of the Mem1Path / SensorDrive state
 * (50 ms poll). The user presses Canon's REC when asked, records ~5 s and stops. Rows of the frame are only read
 * after the gate passes: tap on, Mem1Path initialised, pack = 14-bit Canon order, width 2304, height 700..1300,
 * address one of the 3 MEM1 buffers of Canon's LV memory maps and pitch * h inside it. A gate failure just stops the
 * reads (logged); a changed address/size is re-gated. If Canon re-registers its own callback (path rebuild at REC
 * start), the hook is re-installed only over Canon's own callback. Snapshots of 4 middle rows (standby + during the
 * REC phase) go to a RAM buffer. Nothing is written to the card until Canon has stopped recording (slot not 10/11,
 * RECORDING 0; max wait 30 s), then ML/LOGS/HFRP.TXT (appending) and ML/LOGS/HFRPnn.BIN. Opening the ML menu cancels.
 */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "gui.h"
#include "mem.h"
#include "timer.h"
#include "propvalues.h"
#include "property.h"

#ifndef MEM
#define MEM(x) (*(volatile uint32_t *)(x))
#endif

#define HP_VER      "v5.28"
#define HP_PATH     0x133CC             /* Mem1Path */
#define HP_STATE    0xef24              /* +0xc m_SensorMode */
#define HP_SDRV     0xcfd4              /* +0x70 fps slot, +0x78 HD */
#define HP_TAPF     (0x1311C + 4)
#define HP_UNC      0x40000000u
#define HP_CBRTAB   0x73DE8             /* {cbr, ctx} per EDMAC port */
#define HP_PORT     3
#define HP_CBR_CANON 0xE0638681u
#define HP_ROWT     30
#define HP_ROWB     760                 /* < 786 (HFR REC), 922 (HFR standby), 1290 (FHD) */
#define HP_W        2304
#define HP_PITCH    (HP_W * 14 / 8)     /* 4032 B */
#define HP_SROWS    4                   /* rows per snapshot (2 Bayer row pairs) */
#define HP_NSNAP    6
#define HP_NIRQ     3072
#define HP_NST      256
#define HP_RUN_MS   25000
#define HP_DT(a, b) (((a) - (b)) & 0xFFFFF)

static const uint32_t hp_bufs[3][2] = { { 0x28EEA940, 0xFB9D90 }, { 0x2275B600, 0x4F5D80 }, { 0x22B51F68, 0x4F5D80 } };

struct hp_irq { uint32_t t, top, bot, tag; };
struct hp_st { uint32_t ms, mode, slot, hd, w, h, a, w18, h1c, src28, f2, f3, tap, init, cbr, rec, gate; };
struct hp_snap { uint32_t ms, tag, w, h, a, row, us; uint8_t px[HP_SROWS * HP_PITCH]; };

static struct hp_irq *hp_irq;           /* fio_malloc'd once, never freed (the ISR may still be in flight) */
static struct hp_st *hp_st;
static struct hp_snap *hp_snap;
static volatile int hp_ni, hp_nst, hp_ns, hp_log_on, hp_want_sem, hp_running, hp_alive;
static volatile uint32_t hp_ubuf, hp_tag, hp_nirq_total, hp_orig, hp_hooks;
static struct semaphore *hp_sem;
static char hp_result[48] = "";

static uint32_t hp_probe(uint32_t ub, uint32_t row)
{
    uint32_t h = 0x811C9DC5;
    for (int s = 1; s <= 3; s++)
    {
        const volatile uint32_t *p = (const volatile uint32_t *)(ub + row * HP_PITCH + ((HP_PITCH * s / 4) & ~3));
        for (int i = 0; i < 4; i++) h = (h ^ p[i]) * 0x01000193;
    }
    return h;
}

static void hp_isr(void *ctx)
{
    uint32_t t = GET_DIGIC_TIMER(), ub = hp_ubuf, top = 0, bot = 0;
    if (ub) { top = hp_probe(ub, HP_ROWT); bot = hp_probe(ub, HP_ROWB); }
    int i = hp_ni;
    if (hp_log_on && i < HP_NIRQ) { hp_irq[i].t = t; hp_irq[i].top = top; hp_irq[i].bot = bot; hp_irq[i].tag = hp_tag; hp_ni = i + 1; }
    hp_nirq_total++;
    if (hp_want_sem) { hp_want_sem = 0; give_semaphore(hp_sem); }
    ((void (*)(void *))hp_orig)(ctx);
}

/* 0 = rows readable; else a letter naming the failed check */
static int hp_gate(struct hp_st *s)
{
    if (!s->tap || MEM(HP_PATH + 0x40) != 1) return 'T';
    if (s->init != 1) return 'I';
    if (s->f2 != 2 || s->f3 != 1) return 'P';
    if (s->w != HP_W || ((s->w18 * 14) >> 3) != HP_PITCH) return 'W';
    if (s->h < 700 || s->h > 1300) return 'H';
    uint32_t a = s->a & ~HP_UNC;
    for (int k = 0; k < 3; k++)
        if (a == hp_bufs[k][0]) return HP_PITCH * s->h <= hp_bufs[k][1] ? 0 : 'S';
    return 'A';
}

static void hp_read(struct hp_st *s)
{
    s->ms = get_ms_clock();
    s->mode = MEM(HP_STATE + 0xc);
    s->slot = MEM(HP_SDRV + 0x70); s->hd = MEM(HP_SDRV + 0x78);
    s->w = MEM(HP_PATH + 0x10); s->h = MEM(HP_PATH + 0x14); s->a = MEM(HP_PATH + 0x58);
    s->w18 = MEM(HP_PATH + 0x18); s->h1c = MEM(HP_PATH + 0x1c); s->src28 = MEM(HP_PATH + 0x28);
    s->f2 = MEM(HP_PATH + 0x64 + 8); s->f3 = MEM(HP_PATH + 0x64 + 12);
    s->tap = MEM(HP_TAPF); s->init = MEM(HP_PATH + 0x50);
    uint32_t c = MEM(HP_CBRTAB + HP_PORT * 8);
    s->cbr = c == (uint32_t)&hp_isr ? 1 : c == HP_CBR_CANON ? 0 : 2;
    s->rec = RECORDING ? 1 : 0;
    s->gate = hp_gate(s);
}

static int hp_same(const struct hp_st *a, const struct hp_st *b)
{
    return a->mode == b->mode && a->slot == b->slot && a->hd == b->hd && a->w == b->w && a->h == b->h && a->a == b->a &&
           a->w18 == b->w18 && a->h1c == b->h1c && a->src28 == b->src28 && a->f2 == b->f2 && a->f3 == b->f3 &&
           a->tap == b->tap && a->init == b->init && a->cbr == b->cbr && a->rec == b->rec && a->gate == b->gate;
}

static int hp_hfr(const struct hp_st *s) { return s->slot == 10 || s->slot == 11; }
static int hp_phase(const struct hp_st *s) { return hp_hfr(s) || s->rec; }   /* Canon REC (FHD control: RECORDING) */

static void hp_hook_check(void)
{
    uint32_t e = HP_CBRTAB + HP_PORT * 8;
    if (MEM(e) == (uint32_t)&hp_isr) return;
    if (MEM(e) == HP_CBR_CANON && MEM(HP_PATH + 0x50) == 1)
    {
        hp_orig = HP_CBR_CANON;
        asm volatile("dmb" ::: "memory");
        MEM(e) = (uint32_t)&hp_isr;
        hp_hooks++;
    }
}

static void hp_unhook(void)
{
    uint32_t e = HP_CBRTAB + HP_PORT * 8;
    hp_log_on = 0; hp_want_sem = 0;
    if (MEM(e) == (uint32_t)&hp_isr) MEM(e) = hp_orig;
    hp_ubuf = 0;
}

static void hp_snapshot(const struct hp_st *s)
{
    if (hp_ns >= HP_NSNAP || s->gate || !hp_ubuf) return;
    struct hp_snap *p = &hp_snap[hp_ns];
    uint32_t row = (s->h / 2) & ~1;
    while (!take_semaphore(hp_sem, 1)) ;            /* drain */
    hp_want_sem = 1;
    int r = take_semaphore(hp_sem, 100);
    uint32_t ub = hp_ubuf;
    if (r || !ub) { hp_want_sem = 0; return; }
    uint32_t t0 = GET_DIGIC_TIMER();
    memcpy(p->px, (void *)(ub + row * HP_PITCH), HP_SROWS * HP_PITCH);
    p->us = HP_DT(GET_DIGIC_TIMER(), t0);
    p->ms = get_ms_clock(); p->tag = hp_tag; p->w = s->w; p->h = s->h; p->a = s->a; p->row = row;
    hp_ns++;
}

/* ---- log text ---- */
#define HP_TXT 16384
static char *hp_txt;
static int hp_len;
static void hp_printf(const char *fmt, ...)
{
    if (!hp_txt || hp_len > HP_TXT - 200) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(hp_txt + hp_len, HP_TXT - hp_len, fmt, ap);
    va_end(ap);
    if (n > 0) hp_len += MIN(n, HP_TXT - hp_len - 1);
}

static void hp_sort(uint32_t *v, int n)
{
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) { uint32_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
}

/* IRQ statistics for one phase (hfr = 1: slot 10/11 tags). Returns the median interval in us. */
static uint32_t hp_stats(int hfr, uint32_t *tmp, int *n_out)
{
    int k = 0, fresh = 0, same = 0, zero = 0;
    for (int i = 1; i < hp_ni; i++)
    {
        uint32_t a = hp_irq[i - 1].tag, b = hp_irq[i].tag;
        int ah = (a & 0xff) == 10 || (a & 0xff) == 11, bh = (b & 0xff) == 10 || (b & 0xff) == 11;
        if (a != b || ah != hfr || bh != hfr) continue;
        tmp[k++] = HP_DT(hp_irq[i].t, hp_irq[i - 1].t);
        if (!hp_irq[i].bot) zero++;
        else if (hp_irq[i].bot != hp_irq[i - 1].bot) fresh++;
        else same++;
    }
    *n_out = k;
    if (!k) { hp_printf("  %s: no IRQ intervals\n", hfr ? "HFR slot 10/11" : "other"); return 0; }
    hp_sort(tmp, k);
    uint32_t med = tmp[k / 2];
    int slow = 0;
    for (int i = 0; i < k; i++) if (tmp[i] > med * 3 / 2) slow++;
    hp_printf("  %s: %d intervals, median %d us, min %d, max %d, > 1.5x median %d; bottom row new %d, same %d, not read %d\n",
              hfr ? "HFR slot 10/11" : "other", k, (int)med, (int)tmp[0], (int)tmp[k - 1], slow, fresh, same, zero);
    return med;
}

static void hp_write(void)
{
    char name[32];
    int n = 0;
    uint32_t sz;
    for (; n < 99; n++) { snprintf(name, sizeof(name), "ML/LOGS/HFRP%02d.BIN", n); if (FIO_GetFileSize(name, &sz)) break; }
    FILE *f = FIO_CreateFile(name);
    if (f)
    {
        uint32_t hdr[8] = { 0x50524648, 528, hp_ni, sizeof(struct hp_irq), hp_nst, sizeof(struct hp_st), hp_ns, sizeof(struct hp_snap) };
        FIO_WriteFile(f, hdr, sizeof(hdr));
        if (hp_ni) FIO_WriteFile(f, hp_irq, hp_ni * sizeof(struct hp_irq));
        if (hp_nst) FIO_WriteFile(f, hp_st, hp_nst * sizeof(struct hp_st));
        if (hp_ns) FIO_WriteFile(f, hp_snap, hp_ns * sizeof(struct hp_snap));
        FIO_CloseFile(f);
        hp_printf("binary: %s\n", name);
    }
    else hp_printf("binary: could not create %s\n", name);
    FILE *t = FIO_CreateFileOrAppend("ML/LOGS/HFRP.TXT");
    if (t) { FIO_WriteFile(t, hp_txt, hp_len); FIO_CloseFile(t); }
    hp_len = 0;
}

static void hp_task(void *unused)
{
    hp_alive = 1;
    int raw_on = 0, cancel = 0, phase_seen = 0;
    uint32_t phase_t0 = 0, phase_end = 0, next_snap = 0;
    hp_ni = hp_nst = hp_ns = 0; hp_hooks = 0; hp_nirq_total = 0; hp_ubuf = 0; hp_len = 0;
    for (int k = 0; k < 100 && gui_menu_shown(); k++) msleep(100);
    hp_printf("=== HFR tap probe %s at %d ms: lv %d, lv_movie_select %d, fps slot %d, m_SensorMode %d\n", HP_VER,
              (int)get_ms_clock(), lv ? 1 : 0, lv_movie_select, (int)MEM(HP_SDRV + 0x70), (int)MEM(HP_STATE + 0xc));
    if (gui_menu_shown()) { snprintf(hp_result, sizeof(hp_result), "FAIL: menu not closed"); goto out; }
    if (!lv || lv_movie_select != LVMS_ENABLE_MOVIE) { snprintf(hp_result, sizeof(hp_result), "FAIL: not movie LV"); goto out; }
    if (!MEM(HP_TAPF)) { call("lv_save_raw", 1); raw_on = 1; }
    msleep(500);
    hp_log_on = 1;
    uint32_t t0 = get_ms_clock();
    struct hp_st cur, last;
    memset(&last, 0xff, sizeof(last));
    int prompted = 0;
    while (get_ms_clock() - t0 < HP_RUN_MS)
    {
        if (gui_menu_shown()) { cancel = 1; break; }
        hp_hook_check();
        hp_read(&cur);
        uint32_t now = cur.ms;
        hp_tag = (cur.slot & 0xff) | (cur.mode & 0xff) << 8 | cur.rec << 16;
        if (cur.gate) hp_ubuf = 0;
        else if (hp_ubuf != (cur.a | HP_UNC)) { hp_ubuf = 0; asm volatile("dmb" ::: "memory"); hp_ubuf = cur.a | HP_UNC; }
        if (!hp_same(&cur, &last) && hp_nst < HP_NST) { hp_st[hp_nst++] = cur; last = cur; }
        if (!prompted && now - t0 > 1500)
        {
            hp_snapshot(&cur);                      /* standby frame */
            NotifyBox(5000, "Press Canon REC now, ~5 s, then stop");
            prompted = 1;
            next_snap = now + 3000;
        }
        if (prompted && now >= next_snap) { hp_snapshot(&cur); next_snap = now + (phase_seen ? 1500 : 3000); }
        if (hp_phase(&cur))
        {
            if (!phase_seen) { phase_seen = 1; phase_t0 = now; next_snap = now + 700; }
            phase_end = 0;
        }
        else if (phase_seen)
        {
            if (!phase_end) phase_end = now;
            else if (now - phase_end > 1000) break;  /* REC stopped and settled */
        }
        msleep(20);
    }
    hp_unhook();
    msleep(50);
    if (raw_on) call("lv_save_raw", 0);
    /* no card writes while Canon records */
    for (int k = 0; k < 300; k++)
    {
        struct hp_st s; hp_read(&s);
        if (!hp_phase(&s)) break;
        if (k == 0) NotifyBox(5000, "Probe done: stop Canon REC to save");
        msleep(100);
    }
    hp_printf("run: %d ms, cancel %d, REC phase seen %d (from +%d ms), hooks %d, IRQs %d (logged %d), snapshots %d, tap turned on %d\n",
              (int)(get_ms_clock() - t0), cancel, phase_seen, phase_seen ? (int)(phase_t0 - t0) : -1, (int)hp_hooks,
              (int)hp_nirq_total, hp_ni, hp_ns, raw_on);
    hp_printf("states (gate 0 = rows read; T tap, I init, P pack, W width, H height, A address, S size; cbr 1 = hooked):\n");
    for (int i = 0; i < hp_nst; i++)
    {
        struct hp_st *s = &hp_st[i];
        hp_printf("  +%d ms mode %d slot %d HD %d MEM1 %dx%d at %x w18 %d h1c %d src %x pack %d/%d tap %d init %d cbr %d REC %d gate %x\n",
                  (int)(s->ms - t0), (int)s->mode, (int)s->slot, (int)s->hd, (int)s->w, (int)s->h, (int)s->a, (int)s->w18,
                  (int)s->h1c, (int)s->src28, (int)s->f2, (int)s->f3, (int)s->tap, (int)s->init, (int)s->cbr, (int)s->rec,
                  s->gate ? s->gate : 0);
    }
    for (int i = 0; i < hp_ns; i++)
        hp_printf("  snapshot %d: +%d ms tag %x, %dx%d at %x, rows %d..%d, copy %d us\n", i, (int)(hp_snap[i].ms - t0),
                  (int)hp_snap[i].tag, (int)hp_snap[i].w, (int)hp_snap[i].h, (int)hp_snap[i].a, (int)hp_snap[i].row,
                  (int)hp_snap[i].row + HP_SROWS - 1, (int)hp_snap[i].us);
    uint32_t *tmp = fio_malloc(HP_NIRQ * 4);
    int nh = 0, no = 0;
    uint32_t mh = 0;
    if (tmp) { hp_stats(0, tmp, &no); mh = hp_stats(1, tmp, &nh); fio_free(tmp); }
    if (cancel) snprintf(hp_result, sizeof(hp_result), "cancelled (menu opened)");
    else if (!phase_seen) snprintf(hp_result, sizeof(hp_result), "no HFR seen: %d IRQs", hp_ni);
    else if (nh) snprintf(hp_result, sizeof(hp_result), "OK: HFR IRQ %d us, %d frames", (int)mh, nh);
    else snprintf(hp_result, sizeof(hp_result), "REC seen, no HFR IRQs");
    hp_printf("verdict: %s\n", hp_result);
    hp_write();
out:
    if (hp_len) hp_write();
    hp_running = 0;
    hp_alive = 0;
    NotifyBox(8000, "%s", hp_result);
}

static void hp_select(void *priv, int delta)
{
    if (hp_running || hp_alive) { NotifyBox(2000, "HFR probe already running"); return; }
    if (!hp_irq) hp_irq = fio_malloc(HP_NIRQ * sizeof(struct hp_irq));
    if (!hp_st) hp_st = fio_malloc(HP_NST * sizeof(struct hp_st));
    if (!hp_snap) hp_snap = fio_malloc(HP_NSNAP * sizeof(struct hp_snap));
    if (!hp_txt) hp_txt = malloc(HP_TXT);
    if (!hp_sem) hp_sem = create_named_semaphore("hfrp", SEM_CREATE_LOCKED);
    if (!hp_irq || !hp_st || !hp_snap || !hp_txt || !hp_sem) { NotifyBox(3000, "HFR probe: not enough memory"); return; }
    hp_running = 1;
    snprintf(hp_result, sizeof(hp_result), "running");
    task_create("hfrprobe", 0x1e, 0x1000, hp_task, 0);
    NotifyBox(4000, "HFR probe: close the ML menu to start");
}

static MENU_UPDATE_FUNC(hp_update)
{
    MENU_SET_VALUE("%s", hp_result[0] ? hp_result : "idle");
}

static struct menu_entry hp_menu[] = {
    {
        .name   = "HFR tap probe",
        .select = hp_select,
        .update = hp_update,
        .help   = "Movie LV: raw tap at Canon 14-bit + frame IRQ log; press Canon REC when asked.",
        .help2  = "No sensor/pack writes. Opening the ML menu cancels. Log: ML/LOGS/HFRP.TXT",
    },
};

static void hp_init(void *unused)
{
    menu_add("Debug", hp_menu, COUNT(hp_menu));
}

INIT_FUNC("hfrprobe_r", hp_init);

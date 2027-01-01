/* EOS R: one shared ROM -> RAM remap for ML's runtime ROM data patches (cpu0 only).
 *
 * Generalised from silenttest_r.c v1.8-v3.18 (camera-verified: silent H burst fps patch). Canon's L1 table is copied,
 * the 0xE0 supersection split, and each listed 4 KB ROM page backed by a RAM copy through a small-page L2 table for
 * its 1 MB section; then TTBR is switched once to the copy. All pages are set up together on first use: a second,
 * independent remap would install its own L1 copy and silently drop the first one's pages.
 * Pages start as exact copies of ROM, so nothing changes until a feature writes to its page. Never freed (the active
 * tables live in it); gone at power off, never written to flash. Memory: Canon's AllocateMemory pool (~1.8 MB free),
 * not ML's heap/bss (Canon needs > ~450 KB free malloc heap for full-buffer bursts). */

#include "dryos.h"
#include "mem.h"
#include "romremap_r.h"

#ifdef CONFIG_MMU
#include "mmu_utils.h"
extern void change_mmu_tables(uint8_t *ttbr0, uint8_t *ttbr1, uint32_t cpu_id);
extern void *_AllocateMemory(size_t size);
extern void *_malloc(size_t size);

/* page list: silent burst fps tables; dual ISO: m_AnalogIsoGainFix (ISO register 0x2D rows, 9 modes);
 * v4.61 taller 4K: SAP/MEM1 size records 0xE0F2E5F8 (same 1 MB section as the silent fps page);
 * v4.83 taller 4K: "valid area" records 0xE12250B8 / 0xE12251C0 (AF data window, 16 MB supersection 0xE1);
 * v5.10 screen zoom proof: MvPostDevelop {k_h, k_v} records 0xE11D3DFC.. (new 1 MB section 0xE1100000; appended, so
 * the earlier pages keep their RAM slots);
 * v5.13 whole-frame view tests: MvPostDevelop entry 0 (0xE11D411C.., page 0xE11D4000) and the MvDevelop 4K entry +
 * develop record (0xE123957C, 0xE1239C58, page 0xE1239000). Both sections are already split: 2 pages, no new L2 table */
static const uint32_t rmp_pages[RR_NPAGES] = { 0xE0F16000, 0xE0B40000, 0xE0B41000, 0xE0B42000, 0xE0F2E000, 0xE1225000, 0xE11D3000,
                                               0xE11D4000, 0xE1239000
                                               , 0xE06C2000      /* v5.36 research, v5.119 every build (Fast readout): FUN_e06c2842 (m_SensorMode -> DAF flag), section 0xE0600000 */
                                               /* v5.49 taller HFR: SAP driver code (SapHivshd / SapRshd / SapOrbben, section 0xE0800000)
                                                * and the Warp size code (0xE06E2000) carry SAP mode 3 heights as immediates */
                                               , 0xE08F3000, 0xE08F4000, 0xE06E2000
                                               , 0xE0F29000      /* v5.53: defect-correction geometry record (HFR id 11), section 0xE0F00000 */
                                               /* v5.74 research (desk OG-screen, ogscreen-desk.md): OrcaPary vertical record
                                                * index 19 (0xE0F65BA4, section 0xE0F00000) and the movie LCD display record
                                                * of property 0x30050 (0xE1DB2380, new section 0xE1D00000) */
                                               , 0xE0F65000, 0xE1DB2000
                                               /* v5.82 research F1, v5.84 every build (Wide 4320 letterbox, camera
                                                * v5.83): LvMode_MemifWidth code (cbz at 0xE00D0AEA), section 0xE0000000 */
                                               , 0xE00D0000
                                               , 0xE0F61000      /* v5.95 research, v5.96 every build (EVF 3:2 Fit,
                                                * camera v5.95): OrcaPary H record index 20 (0xE0F61428), section
                                                * 0xE0F00000 already split */
                                               , 0xE0092000      /* v5.137: FUN_e0092140 (EppParam), section 0xE0000000 already split */
                                               , 0xE1187000      /* v5.151: release scenario pointers of seq 61 (silentlv_r.c), section 0xE1100000 already split */
};
static const uint32_t rmp_sections[] = { 0xE0F00000, 0xE0B00000, 0xE1200000, 0xE1100000, 0xE0600000, 0xE0800000, 0xE1D00000,
                                         0xE0000000 };
static const uint32_t rmp_supers[] = { 0xE0000000, 0xE1000000 };
#define RR_NSECT    ((int)(sizeof(rmp_sections) / sizeof(rmp_sections[0])))   /* 8 (v5.84: + 0xE0000000 in every build) */
#define RR_NSUPER   2
#define RR_L1_SIZE  0x4900              /* Canon L1 (0x4000) + core L2s for 0-1 MB + core L1s for 0-32 MB */
#define RR_L2_OFF   0x4C00              /* RR_NSECT x 1 KB L2 tables (v5.74: 7 tables end at 0x6800 < RR_PAGE_OFF) */
#define RR_PAGE_OFF 0x7000              /* RR_NPAGES x 4 KB RAM pages (v5.49: 0x6000 -> 0x7000, 6 L2 tables end at 0x6400) */
_Static_assert(RR_L2_OFF + sizeof(rmp_sections) / sizeof(rmp_sections[0]) * 0x400 <= RR_PAGE_OFF, "romremap: L2 tables overlap the RAM pages");
#define RR_SPAN     (RR_PAGE_OFF + RR_NPAGES * 0x1000)
#define RR_ALLOC    (RR_SPAN + 0x4000)  /* slack for the 16 KB L1 alignment: a full 0x4000 (silenttest v3.15) */

static uint8_t *rmp_buf, *rmp_l1;
static int rmp_from_heap, rmp_on, rmp_err;
static char rmp_stage[64];

static void rmp_log(const char *stage, uint32_t a, uint32_t b)
{
    snprintf(rmp_stage, sizeof(rmp_stage), "%s %x %x", stage, (unsigned)a, (unsigned)b);
}

static int rmp_setup(void)
{
    if (get_cpu_id() != 0) return -1;
    if (!rmp_buf)
    {
        uint8_t *p = _AllocateMemory(RR_ALLOC);
        if (p && (uint32_t)p >= 0x40000000) p = 0;      /* must be a plain cacheable RAM address (TTBR, L2 pointers); leaked */
        if (!p) { p = _malloc(RR_ALLOC); rmp_from_heap = 1; }
        if (!p || (uint32_t)p >= 0x40000000) return -10;
        rmp_buf = p;
    }
    uint32_t l1 = ((uint32_t)rmp_buf + 0x3FFF) & ~0x3FFF;
    if (l1 + RR_SPAN > (uint32_t)rmp_buf + RR_ALLOC) return -9;
    rmp_l1 = (uint8_t *)l1;
    rmp_log(rmp_from_heap ? "init heap" : "init AM", l1, l1 + RR_PAGE_OFF);
    if (copy_mmu_tables_ex(l1, 0xE0000000, RR_L1_SIZE)) return -2;
    uint32_t *a = (uint32_t *)l1, *b = (uint32_t *)0xE0000000, diff = 0;
    for (int i = 0; i < RR_L1_SIZE / 4; i++) if (a[i] != b[i] && i != 0x1200 && i != 0x1220) diff++;
    rmp_log("copy-diff", diff, a[0xE0F00000 >> 20]);
    if (diff) return -3;
    for (int k = 0; k < RR_NSUPER; k++)
    {
        /* v4.83: only split a supersection (bit 18 set in a section descriptor); a plain section needs nothing */
        uint32_t d = a[rmp_supers[k] >> 20];
        if ((d & 3) == 2 && (d & (1 << 18)) && split_l1_supersection(rmp_supers[k], l1)) return -4;
    }
    for (int s = 0; s < RR_NSECT; s++)
    {
        uint32_t sect = rmp_sections[s];
        uint32_t lf = get_l2_largepage_flags_from_l1_section(sect, l1);
        if (lf == 0xffffffff) return -5;
        /* large-page flags -> small-page descriptor: B C AP AP2 S nG stay, TEX 14:12 -> 8:6, XN 15 -> 0, type 0b1x */
        uint32_t sp = (lf & 0xE3C) | (((lf >> 12) & 7) << 6) | ((lf >> 15) & 1) | 2;
        uint32_t *l2 = (uint32_t *)(l1 + RR_L2_OFF + s * 0x400);
        for (int i = 0; i < 256; i++) l2[i] = (sect + i * 0x1000) | sp;
        for (int p = 0; p < RR_NPAGES; p++)
        {
            if ((rmp_pages[p] & 0xFFF00000) != sect) continue;
            uint8_t *ram = (uint8_t *)(l1 + RR_PAGE_OFF + p * 0x1000);
            memcpy(ram, (void *)rmp_pages[p], 0x1000);
            l2[(rmp_pages[p] - sect) >> 12] = (uint32_t)ram | sp;
        }
        if (assign_l2_table_to_l1_section(sect, l1, (uint32_t)l2)) return -6;
        rmp_log("tables", sect, sp);
    }
    dcache_clean(l1, RR_SPAN);
    rmp_log("ttbr-next", 0, 0);
    uint32_t old = cli();
    change_mmu_tables(rmp_l1 + RR_L1_SIZE - 0x100, rmp_l1, 0);   /* also TLBIALL */
    sei(old);
    _sync_caches();
    rmp_on = 1;
    /* the pages are still identical to ROM: prove each is mapped by writing a probe word through RAM and reading
     * it back through the ROM address, then restoring it */
    for (int p = 0; p < RR_NPAGES; p++)
    {
        volatile uint32_t *ram = (volatile uint32_t *)(l1 + RR_PAGE_OFF + p * 0x1000 + 0xFFC);
        volatile uint32_t *rom = (volatile uint32_t *)(rmp_pages[p] + 0xFFC);
        uint32_t keep = *ram, seen;
        uint32_t irq = cli();           /* no Canon task may read the probe value */
        *ram = keep ^ 0x5A5A5A5A;
        seen = *rom;
        *ram = keep;
        sei(irq);
        if (seen != (keep ^ 0x5A5A5A5A)) { rmp_log("probe", rmp_pages[p], seen); return -7; }
    }
    rmp_log("ttbr-done", rmp_pages[0], RR_NPAGES);
    return 0;
}

int romremap_init(void)
{
    if (rmp_on) return 0;
    if (rmp_err) return rmp_err;          /* don't retry a failed setup in the same power-on */
    rmp_err = rmp_setup();
    return rmp_err;
}

int romremap_on(void) { return rmp_on; }

/* v5.153: FUN_e004070a / FUN_e00406cc (registered at RAM 0x4EA8 by PROPAD) run around ROM access by Canon's settings code.
 * The second one loads Canon's tables at 0xE0000000 (FUN_e0060a40) and then clears 0x4210; rmp_on does not notice. Camera
 * (cropburst test26): loaded again on both cores, three times out of three. */
#define RR_CANON    0xE0000000
#define RR_ROMBUSY  0x4210              /* 1 from before the first table switch until after the last one */
static volatile int rmp_back[2];
static int rmp_lost(void)               /* this core; interrupts off for an answer that still holds */
{
    uint32_t t1;
    asm volatile("mrc p15, 0, %0, c2, c0, 1" : "=r"(t1));
    return (t1 & ~0x3FFFu) == RR_CANON && !*(volatile uint32_t *)RR_ROMBUSY;
}
int romremap_lost(void) { return rmp_on && get_cpu_id() == 0 && rmp_lost(); }
int romremap_backs(int cpu) { return rmp_back[cpu & 1]; }
int romremap_again(void)
{
    if (!rmp_on || get_cpu_id() != 0) return 0;
    uint32_t old = cli();
    int lost = rmp_lost();
    if (lost) { change_mmu_tables(rmp_l1 + RR_L1_SIZE - 0x100, rmp_l1, 0); rmp_back[0]++; }
    sei(old);
    if (lost) _sync_caches();
    return lost;
}
const char *romremap_stage(void) { return rmp_stage; }

/* v5.83 research diagnostics (F1 write not visible through 0xE00D0AE8 on camera v5.82): the live translation of va
 * against ours. o[0] TTBR0, o[1] TTBR1, o[2] TTBCR, o[3] our L1, o[4] live L1 descriptor of va (TTBR1 table), o[5] its
 * L2 descriptor (coarse only), o[6] our L1 descriptor, o[7] our L2 descriptor, o[8] runtime probe (1: a value written
 * through the RAM page is read back through va's page), o[9] RAM alias address. cpu0 only, read-only but the probe. */
int romremap_diag(uint32_t va, uint32_t *o)
{
    uint32_t t0, t1, tc;
    asm volatile("mrc p15, 0, %0, c2, c0, 0" : "=r"(t0));
    asm volatile("mrc p15, 0, %0, c2, c0, 1" : "=r"(t1));
    asm volatile("mrc p15, 0, %0, c2, c0, 2" : "=r"(tc));
    o[0] = t0; o[1] = t1; o[2] = tc; o[3] = (uint32_t)rmp_l1;
    uint32_t *live = (uint32_t *)(t1 & ~0x3FFFu);
    uint32_t d1 = live[va >> 20];
    o[4] = d1; o[5] = (d1 & 3) == 1 ? ((uint32_t *)(d1 & ~0x3FFu))[(va >> 12) & 0xFF] : 0;
    if (!rmp_on) { o[6] = o[7] = o[8] = o[9] = 0; return -1; }
    uint32_t e1 = ((uint32_t *)rmp_l1)[va >> 20];
    o[6] = e1; o[7] = (e1 & 3) == 1 ? ((uint32_t *)(e1 & ~0x3FFu))[(va >> 12) & 0xFF] : 0;
    uint8_t *ram = romremap_ram(va);
    o[9] = (uint32_t)ram;
    o[8] = 0;
    if (ram)
    {
        volatile uint32_t *r = (volatile uint32_t *)(((uint32_t)ram & ~0xFFFu) + 0xFFC);
        volatile uint32_t *v = (volatile uint32_t *)((va & ~0xFFFu) + 0xFFC);
        uint32_t irq = cli();
        uint32_t keep = *r;
        *r = keep ^ 0x5A5A5A5A;
        o[8] = *v == (keep ^ 0x5A5A5A5A);
        *r = keep;
        sei(irq);
    }
    return 0;
}

uint8_t *romremap_ram(uint32_t rom_addr)
{
    if (!rmp_on) return NULL;
    for (int p = 0; p < RR_NPAGES; p++)
        if ((rom_addr & ~0xFFF) == rmp_pages[p]) return rmp_l1 + RR_PAGE_OFF + p * 0x1000 + (rom_addr & 0xFFF);
    return NULL;
}

void romremap_flush(void *ram, size_t n)
{
    uint32_t a = (uint32_t)ram & ~0x1F;
    dcache_clean(a, ((uint32_t)ram + n - a + 0x1F) & ~0x1F);
}

/* v4.64: switch cpu1 to the same tables via Canon's inter-core RPC (stub _request_RPC 0xDF002BAA: the other core
 * calls f(arg) until clear_RPC_request()). The R's task_create_ex can't target cpu1 and CONFIG_RPC/SGI are off, so
 * this is the only way to run code there. The callee checks it really runs on cpu1, switches TTBR with cpu1's
 * per-core part (L1 + 0x4880, the slot copy_mmu_tables_ex fixes up for cpu1), then reads probe_addr through the ROM
 * address so cpu0 can tell whether cpu1 sees the remapped page. Returns 0 if cpu1 switched; results in cpu, val. */
extern int _request_RPC(void (*f)(void *), void *o);
extern int clear_RPC_request(void);
/* v5.15: request / answer are matched by a sequence number. v5.14 probed three addresses back to back and 4 of 6
 * checks read 0 with rc 0: a late extra call of the previous request (Canon's RPC may call f again before the clear
 * lands) ran between the caller's "done = 0" and "val = 0", set done, and the new request returned the reset value
 * at once without cpu1 ever reading it. Now the callee answers the sequence number it read on entry, the caller
 * publishes the address before the number (barriers: the two cores do not see plain stores in order), and only an
 * answer carrying the caller's own number counts. */
static volatile int rr1_cpu, rr1_calls;
static volatile uint32_t rr1_val, rr1_probe_addr, rr1_seq, rr1_ans;
static volatile int rmp_on1, rr1_ours, rr1_busy;
#ifdef R_REMAPTEST
static volatile int rr1_drop;
#endif
int romremap_probe_op;                   /* v5.68: cpu1 probe cache op on the probed line: 0 clean+invalidate, 1 invalidate, 2 none */
static void rr1_func(void *unused)
{
    rr1_calls++;
    __sync_synchronize();
    uint32_t s = rr1_seq;
    __sync_synchronize();
    if (rr1_ans != s)
    {
        int cpu = get_cpu_id();
        rr1_cpu = cpu;
        if (cpu == 1 && rmp_on)     /* v4.72: later calls only probe; v5.153: or switch again when Canon has loaded its own */
        {
            uint32_t old = cli(), t1;
            int lost = rmp_on1 && rmp_lost();
            if (!rmp_on1 || lost) change_mmu_tables(rmp_l1 + RR_L1_SIZE - 0x100 + 0x80, rmp_l1, 1);
            asm volatile("mrc p15, 0, %0, c2, c0, 1" : "=r"(t1));
            rr1_ours = (t1 & ~0x3FFFu) == (uint32_t)rmp_l1;
            sei(old);
            rmp_on1 = 1;
            if (lost) rmp_back[1]++;
        }
        uint32_t a = rr1_probe_addr;
        /* v5.48: drop cpu1's own (possibly stale) copy of the probed line first. cpu0's romremap_flush only cleans to
         * RAM; cpu1's L1 may still hold the line from an earlier read (v5.45/v5.47: record 7 read back old on cpu1
         * while record 3, another line, was new). Invalidate only: cpu1 never writes the remapped ROM pages. */
        /* v5.68: clean+invalidate (DCCIMVAC) instead (harmless: cpu1 never writes these pages). It was meant to stop
         * v5.67's stale 4K tall/wide probes, but camera v5.68 still saw the first probe stale in 2 of 4 with it (1 of 4
         * with the old invalidate): NOT the cause. What fixed the switches is tall4k's re-probe. romremap_probe_op
         * 1 = v5.48-v5.67 invalidate, 2 = none (v5.47 and older): research A/B (Movie > 4K tall/wide (R)). */
        if (a && romremap_probe_op != 2)
        {
            if (romremap_probe_op == 1) __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" :: "r"(a & ~0x1Fu) : "memory");
            else __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(a & ~0x1Fu) : "memory");
            __asm__ volatile("dsb" ::: "memory");
        }
        /* v5.49: code pages are patched too: drop cpu1's I-cache and branch predictor every call (cheap) */
        __asm__ volatile("mcr p15, 0, %0, c7, c5, 0\n\tmcr p15, 0, %0, c7, c5, 6\n\tdsb\n\tisb" :: "r"(0) : "memory");
        rr1_val = a ? *(volatile uint32_t *)a : 0;
#ifdef R_REMAPTEST
        if (cpu == 1 && rr1_drop) { rr1_drop = 0; ((void (*)(void))0xE0060A41)(); }
#endif
        __sync_synchronize();
        rr1_ans = s;
        __sync_synchronize();
    }
    clear_RPC_request();
}

int romremap_cpu1(uint32_t probe_addr, int *cpu, uint32_t *val, int *calls)
{
    if (!rmp_on) return -1;
    if (get_cpu_id() != 0) return -2;
    /* v5.153: one request at a time. Loading the tables again asks from another task than the 4K / HFR switches */
    for (int i = 0; ; i++)
    {
        uint32_t old = cli();
        int mine = !rr1_busy;
        if (mine) rr1_busy = 1;
        sei(old);
        if (mine) break;
        if (i >= 200) return -4;
        msleep(10);
    }
    rr1_cpu = -1; rr1_calls = 0; rr1_ours = 0;
    rr1_probe_addr = probe_addr;
    __sync_synchronize();
    uint32_t s = rr1_seq + 1;
    if (s == rr1_ans) s++;                  /* never start equal to a stale answer */
    rr1_seq = s;
    __sync_synchronize();
    int st = _request_RPC(rr1_func, 0);
    for (int i = 0; i < 100 && rr1_ans != s; i++) msleep(10);
    __sync_synchronize();
    int done = rr1_ans == s;
    int ours = rr1_ours;
    *cpu = rr1_cpu; *val = rr1_val; *calls = rr1_calls;
    rr1_busy = 0;
    if (!done) return 0x100 | (st & 0xff);
    return ours ? 0 : -3;
}
#ifdef R_REMAPTEST
int romremap_drop(void)
{
    int c, n; uint32_t v;
    if (!rmp_on) return 0;
    if (rmp_on1) { rr1_drop = 1; romremap_cpu1(0, &c, &v, &n); rr1_drop = 0; }
    ((void (*)(void))0xE0060A41)();
    return 1;
}
#endif
int romremap_on_cpu1(void) { return rmp_on1; }

#else
int romremap_init(void) { return -1; }
int romremap_on(void) { return 0; }
int romremap_lost(void) { return 0; }
int romremap_again(void) { return 0; }
int romremap_backs(int cpu) { return 0; }
const char *romremap_stage(void) { return "no MMU"; }
uint8_t *romremap_ram(uint32_t rom_addr) { return NULL; }
void romremap_flush(void *ram, size_t n) { }
int romremap_cpu1(uint32_t probe_addr, int *cpu, uint32_t *val, int *calls) { return -1; }
int romremap_on_cpu1(void) { return 0; }
int romremap_diag(uint32_t va, uint32_t *o) { return -1; }
#endif

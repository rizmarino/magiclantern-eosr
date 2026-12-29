/* R: Debug > Eye AF log (EOS R 1.8.0, v5.149). Personal research tool, test builds only (make R_STAGEA=y), not for upstream.
 *
 * Read-only: what stops Canon's eye AF first when a person walks away, the 26 px face minimum or the eye trust? Copies
 * Canon's face result buffers (written by FmidTask), FaceTrack's lock flags, the parameter block and the AF settings to
 * ML/LOGS/EYELOG.TXT about 5 times a second and at every change of state. No hooks, no writes to Canon memory. The first
 * lines list the core each AF / tracking task belongs to. OFF at every power-on. Addresses: ghidra/notes/afcore-desk.md. */
#include "dryos.h"
#include "menu.h"
#include "fio-ml.h"
#include "lens.h"
#include "property.h"

#define EL_LOG    "ML/LOGS/EYELOG.TXT"
#define EL_BUF    16384
#define EL_FB(i)  (0x50A8C + (i) * 0xA94)   /* 3 result buffers */
#define EL_COPY   0x730
#define EL_MAX    600000                    /* stops by itself after 10 minutes */
#define EL_OK(p)  ((p) >= 0x1000 && (p) < 0x40000000 && !((p) & 3))

static int el_on;
static volatile int el_alive;
static int el_size = -1, el_faces, el_lines;
static char *el_buf;
static int el_len;

static void el_printf(const char *fmt, ...)
{
    if (el_len > EL_BUF - 400) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(el_buf + el_len, 399, fmt, ap);
    va_end(ap);
    el_len += COERCE(n, 0, 398);
}
static void el_flush(void)
{
    FILE *f = el_len ? FIO_CreateFileOrAppend(EL_LOG) : 0;
    if (f) { FIO_WriteFile(f, el_buf, el_len); FIO_CloseFile(f); }
    el_len = 0;
}

static void el_tasks(void)              /* one task table for both cores: +0x24 name, +0x50 its core, +0x51 running on */
{
    static const char * const names[] = { "FmidTask", "FmidCtrl", "FaceTrack", "AFTask", "DAFDelivererTask", "DetSeqFaceT", "init1" };
    uint32_t base = MEM(0x40AC), top = MEM(0x40CC);
    el_printf("tasks: table %x, %d slots\n", base, (int)top);
    if (!EL_OK(base) || top > 1024) return;
    for (uint32_t i = 0; i < top; i++)
    {
        uint32_t t = base + i * 0x5C, nm = MEM(t + 0x24);
        if (nm < 0x1000 || (nm >= 0x40000000 && nm < 0xE0000000) || nm >= 0xF2000000) continue;
        for (unsigned k = 0; k < COUNT(names); k++)
            if (!strcmp((const char *)nm, names[k]))
                el_printf("task %s: core %d, running on %d, slot %d\n", names[k], *(volatile uint8_t *)(t + 0x50),
                          *(volatile uint8_t *)(t + 0x51), (int)i);
    }
}

static void el_task(void *unused)
{
    static uint32_t raw[EL_COPY / 4];
    #define H(o) (((uint16_t *)raw)[(o) / 2])
    uint32_t last_key = 0, last_cnt = 0, cnt0 = 0;
    int t0 = get_ms_clock(), t_line = 0, t_flush = t0, first = 1, skipped = 0;

    el_buf = fio_malloc(EL_BUF);
    if (!el_buf) { NotifyBox(3000, "Eye AF log: not enough memory"); el_on = 0; el_alive = 0; return; }
    el_len = 0; el_lines = 0;
    el_printf("\n# Eye AF log v5.149, t=%d\n", t0);
    el_tasks();
    el_printf("# ms since start | result count | faces / before 2nd filter | face 1 size state, face 2 size | eye trust L R | target, mode | "
              "object state trust WxH | lock flags | Min Hys face-hold object-hold ms | AF area codes, speed, sensitivity | focus distance cm\n");
    while (el_on && !ml_shutdown_requested && get_ms_clock() - t0 < EL_MAX)
    {
        msleep(50);
        int now = get_ms_clock();
        uint32_t i = MEM(0xC460);
        if (i > 2) continue;
        i = (i + 2) % 3;                    /* the newest index moves before its buffer is filled: read the one before */
        uint32_t c0 = MEM(EL_FB(i) + 0x18);
        memcpy(raw, (void *)EL_FB(i), EL_COPY);
        if (MEM(EL_FB(i) + 0x18) != c0) { skipped++; continue; }
        if (first) { cnt0 = c0; first = 0; }

        uint32_t obj = MEM(0x52C8), par = MEM(0xC3C4), pre = MEM(0x50A68 + i * 0xC + 4) & 0xFFFF;
        uint32_t lock = EL_OK(obj) ? MEM(obj + 0x7A8) : 0xFFFFFFFF;
        int nf = H(0x58);
        uint32_t key = (nf & 0xFF) | H(0x66) << 8 | H(0x6FE) << 12 | (lock & 0xFFFF) << 16;
        el_faces = nf; el_size = nf ? H(0x6E) : -1;
        if (key == last_key && (now - t_line < 200 || c0 == last_cnt)) goto flush;
        last_key = key; last_cnt = c0; t_line = now; el_lines++;
        el_printf("%d | %d | %d/%d | %d s%d, %d | %d %d | %d %d | s%d %d %dx%d | %x | ", now - t0, (int)(c0 - cnt0), nf, (int)pre,
                  H(0x6E), H(0x66), H(0x9E), H(0x70A), H(0x70C), H(0x54), H(0x56), H(0x6FE), H(0x702), H(0x6FA), H(0x6FC), lock);
        if (EL_OK(par))
            el_printf("%d %d %d %d | ", *(volatile uint8_t *)(par + 6), *(volatile uint8_t *)(par + 0xD6), (int)MEM(par + 0xE8),
                      (int)MEM(par + 0xF8));
        else el_printf("no block | ");
        el_printf("%x/%x %d %d | %d\n", MEM(0xABE0), MEM(0x494C8 + (*(volatile uint8_t *)0xAC85) * 0x80 + 8), (int)MEM(0xAC08),
                  (int)MEM(0xAC0C), (int)lens_info.focus_dist);
flush:
        if (now - t_flush > 1000 || el_len > EL_BUF / 2) { el_flush(); t_flush = now; }
    }
    el_printf("# end: %d ms, %d lines, %d reads skipped (buffer changed during the copy)\n", get_ms_clock() - t0, el_lines, skipped);
    el_flush();
    fio_free(el_buf); el_buf = 0;
    el_on = 0; el_alive = 0;
}

static void el_select(void *priv, int delta)
{
    if (el_on) { el_on = 0; return; }
    if (el_alive) return;                   /* the last run is still closing its file */
    el_on = 1; el_alive = 1;
    task_create("eyelog", 0x1e, 0x1000, el_task, 0);
}
static MENU_UPDATE_FUNC(el_update)
{
    if (!el_on) { MENU_SET_VALUE("OFF"); return; }
    MENU_SET_VALUE("ON");
    MENU_SET_WARNING(MENU_WARN_INFO, "%d lines, %d faces, size %d px.", el_lines, el_faces, el_size);
}
static struct menu_entry el_menu[] = {
    {
        .name   = "Eye AF log",
        .select = el_select,
        .update = el_update,
        .help   = "Read-only: face size and eye trust to " EL_LOG ".",
        .help2  = "SET = start / stop. OFF at power-on, stops after 10 minutes.",
    },
};
static void el_init(void *unused) { menu_add("Debug", el_menu, COUNT(el_menu)); }
INIT_FUNC("eyelog_r", el_init);

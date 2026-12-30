/* see logtext.h */
#include "dryos.h"
#include "mem.h"
#include "logtext.h"

#define LT_FILE "ML/data/logtext.bin"
/* same text in the file and in the core: a file of another build is refused. The Makefile compiles this file last. */
#define LT_STAMP "logtext " __DATE__ " " __TIME__
static const char lt_id[] __attribute__((section(".logtext_id"), used)) = LT_STAMP;
extern const char _logtext_start[], _logtext_end[];

/* straight from AllocateMemory: ML's malloc() may pick Canon's malloc heap this early, the pool this file is here to spare */
extern void *_AllocateMemory(size_t size);
extern void _FreeMemory(void *ptr);

static char *lt_buf;
static volatile int lt_tried;

static void lt_load_file(void)
{
    uint32_t n = _logtext_end - _logtext_start, size = 0;
    if (FIO_GetFileSize(LT_FILE, &size) || size != n) return;
    char *d = fio_malloc(n), *m = _AllocateMemory(n);        /* read through a DMA buffer, keep a plain cached copy */
    FILE *f = d && m ? FIO_OpenFile(LT_FILE, O_RDONLY | O_SYNC) : 0;
    int ok = 0;
    if (f)
    {
        ok = FIO_ReadFile(f, d, n) == (int)n && !memcmp(d, LT_STAMP, sizeof(LT_STAMP)) && !d[n - 1];
        FIO_CloseFile(f);
    }
    if (ok) memcpy(m, d, n);
    if (d) fio_free(d);
    if (ok) lt_buf = m;
    else if (m) _FreeMemory(m);
}

static void lt_load(void)
{
    if (lt_tried) return;
    lt_tried = 1;
    lt_load_file();
    lt_tried = 2;
}
int lt_ready(void) { return lt_tried == 2; }

const char *lt_get(const char *fmt)
{
    uint32_t o = (uint32_t)fmt - (uint32_t)_logtext_start;
    if (o >= (uint32_t)(_logtext_end - _logtext_start)) return fmt;
    if (!lt_tried) lt_load();
    return lt_buf ? lt_buf + o : "(no log text: ML/data/logtext.bin is missing or from another build)\n";
}

static void lt_init(void *unused) { lt_load(); }
INIT_FUNC("logtext", lt_init);

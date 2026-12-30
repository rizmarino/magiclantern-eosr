/* R (EOS R 1.8.0): ML sits in the memory of Canon's malloc heap, and a RAW burst held past a full buffer needs ~458 KB of it:
 * the heap went from 472 KB down to 13-17 KB (camera, v5.151-test3). So ML gives the heap one block of Canon's other pool
 * (AllocateMemory, ~0.9-1 MB free) at boot, with the ROM's own functions for that. The free list is sorted by address and
 * searched from the start, so Canon fills its own part first and the block only takes what does not fit.
 * Only safe with room in that pool: test4 lent 128 KB while ML's screen buffers were still in there, and the pool ran out
 * (Memory.c:216). With them moved out (bmp.c, r_screen_mem) the heap ran out instead (PackMem.c:261, test7).
 * The block is never given back: Canon's allocations live in it. mem.c does not count it as free for ML. */
#include "dryos.h"
#include "heapext_r.h"

#define HX_SIZE   (256 * 1024)
#define HX_KEEP   (1024 * 1024)     /* leave at least this much in the AllocateMemory pool */
#define HX_HEAP   0x2885C           /* +0 regions, +8 total, +0xC first free block, +0x10 header size, +0x1C used, +0x24 lock */
#define HX_RD(a)  (*(volatile uint32_t *)(a))

#define HX_PREPARE  ((uint32_t (*)(uint32_t ptr, uint32_t size))        0xE00F6C21)
#define HX_ADD      ((int      (*)(uint32_t heap, uint32_t region))     0xE00F6BE3)
#define HX_LOCK     ((int      (*)(uint32_t lock, int timeout))         0xE05493BF)
#define HX_UNLOCK   ((int      (*)(uint32_t lock))                      0xE0549389)

extern void *_AllocateMemory(size_t size);
extern void _FreeMemory(void *ptr);
extern int GetFreeMemForAllocateMemory(void);

int heapext_err;

void heapext_init(void)
{
    if (heapext_size || heapext_err) return;
    /* the heap and the two functions must look exactly as studied */
    if (HX_RD(HX_HEAP + 0x10) != 0x10 || !HX_RD(HX_HEAP + 0xC)
        || *(volatile uint16_t *)0xE00F6C20 != 0x2918 || *(volatile uint16_t *)0xE00F6BE2 != 0xB5F0) { heapext_err = 1; return; }
    if (GetFreeMemForAllocateMemory() < HX_SIZE + HX_KEEP) { heapext_err = 2; return; }
    uint32_t p = (uint32_t)_AllocateMemory(HX_SIZE);
    if (!p) { heapext_err = 3; return; }
    if (p < 0x800000 || p + HX_SIZE > 0x1100000) { _FreeMemory((void *)p); heapext_err = 4; return; }

    uint32_t lock = HX_RD(HX_HEAP + 0x24);
    if (HX_LOCK(lock, 0) == -1) { _FreeMemory((void *)p); heapext_err = 5; return; }
    uint32_t total = HX_RD(HX_HEAP + 8);
    HX_ADD(HX_HEAP, HX_PREPARE(p, HX_SIZE));
    heapext_size = HX_RD(HX_HEAP + 8) - total;
    HX_UNLOCK(lock);
}

static void heapext_task(void *unused) { heapext_init(); }
INIT_FUNC("heapext_r", heapext_task);

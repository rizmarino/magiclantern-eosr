/* M-Film: a block freed twice, caught before Magic Lantern sees it (eosr.37, the EOS R port's fos_port_free).
 *
 * Magic Lantern's allocator (src/mem.c, MEMCHECK_CHECK, on in every build) keeps a 16-byte zone in front of each
 * block it hands out: struct memcheck_hdr { u16 allocator; u16 flags; u32 length; u32 id; } and 4 bytes of 0xA5.
 * free() writes id = JUST_FREED (0xF12EEEED) before giving the block back. A second free of the same block then
 * finds JUST_FREED, refuses it (nothing is damaged) but stops on ASSERT(failed & 8) in memcheck_remove: an
 * ASSERTnn.LOG on the card and ML's console over the screen for the rest of the session (eosr.36, roll 030 frame
 * 10: task film_dev, the log's 'Canon drew over rows 370-433' 300 times after it was ML's console).
 *
 * Here: the id is read the way mem.c reads it (the flags through the caller's pointer, then the id through the
 * alias the allocator gave: UNCACHEABLE_FLAG), and a block that is already freed is not freed again. A history of
 * the port's last MG_HIST allocations and frees (pointer, caller, task, time) says who freed it first and whose
 * block it was: a block freed through a stale pointer by one caller after another had been given the same memory
 * shows as allocated by one caller and freed by another. Not found in the history: the first free was not one of
 * M-Film's (Magic Lantern's own code), or longer ago, or the header was written over.
 *
 * The includer defines MG_CACHEABLE(p) and MG_UNCACHEABLE(p) (the camera's CACHEABLE / UNCACHEABLE; identity on a
 * host test). The constants mirror mem.c: change them together. */
#ifndef FOS_MGUARD_H
#define FOS_MGUARD_H

#include <stdint.h>

#define MG_SEC_ZONE        16           /* mem.c MEM_SEC_ZONE */
#define MG_UNCACHEABLE_FLAG 0x8000      /* mem.c UNCACHEABLE_FLAG, in memcheck_hdr.flags */
#define MG_JUST_FREED      0xF12EEEEDu  /* mem.c JUST_FREED, in memcheck_hdr.id once freed */
#define MG_HIST            128          /* allocations and frees remembered */

struct mg_hdr { uint16_t allocator; uint16_t flags; uint32_t length; uint32_t id; };

struct mg_ev
{
    uintptr_t p;                /* the block, cached alias */
    uintptr_t caller;
    const char *task;           /* the task's name (a string that stays: a literal or Canon's) */
    int ms;
    int size;                   /* allocated bytes; -1 a free */
};

static struct mg_ev mg_hist[MG_HIST];
static volatile unsigned mg_pos;

/* 1 if Magic Lantern's header says the block is freed already */
static int mg_freed(void *p)
{
    if (!p) return 0;
    const struct mg_hdr *u = (const struct mg_hdr *) ((uintptr_t) p - MG_SEC_ZONE);
    uintptr_t v = (u->flags & MG_UNCACHEABLE_FLAG) ? (uintptr_t) MG_UNCACHEABLE(p) : (uintptr_t) MG_CACHEABLE(p);
    const volatile struct mg_hdr *h = (const volatile struct mg_hdr *) (v - MG_SEC_ZONE);
    return h->id == MG_JUST_FREED;
}

/* an allocation (size >= 0) or a free (size -1) into the history; tasks may race on mg_pos: a lost entry at worst */
static void mg_note(void *p, void *caller, const char *task, int ms, int size)
{
    if (!p) return;
    unsigned i = mg_pos++ % MG_HIST;
    mg_hist[i].p = (uintptr_t) MG_CACHEABLE(p);
    mg_hist[i].caller = (uintptr_t) caller;
    mg_hist[i].task = task;
    mg_hist[i].ms = ms;
    mg_hist[i].size = size;
}

/* the newest free (frees 1) or allocation (frees 0) of p in the history, 0 if none */
static const struct mg_ev *mg_find(void *p, int frees)
{
    uintptr_t c = (uintptr_t) MG_CACHEABLE(p);
    unsigned n = mg_pos;
    for (unsigned k = 1; k <= MG_HIST && k <= n; k++)
    {
        const struct mg_ev *e = &mg_hist[(n - k) % MG_HIST];
        if (e->p == c && (e->size < 0) == (frees != 0)) return e;
    }
    return 0;
}

#endif

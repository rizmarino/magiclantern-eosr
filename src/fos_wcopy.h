/* fos_wcopy.h: bytes out of memory that is slow to read, a word at a time.
 *
 * Canon reads a file by DMA into memory the CPU must read uncached (fork/src/filmroll.c), and every
 * load from uncached memory is a bus access of its own, a byte or a word alike. The C library's
 * memcpy copies words only when both ends are word-aligned and bytes otherwise, and a chunk of a RAW
 * lands after the bytes kept from the chunk before (fos_dev.c refill), so its copy read 18 MB a byte
 * at a time: 6 to 8.5 s of every frame on the EOS M (FILMROLL.LOG, 2026-12-19). Here the source is
 * always read in whole words, and the destination written in whole words once it is on a boundary.
 *
 * Little-endian, as the cameras and the simulator are. */

#ifndef _fos_wcopy_h_
#define _fos_wcopy_h_

#include <stdint.h>

typedef uint32_t __attribute__((may_alias)) fos_word;

/* n bytes from src, which is word-aligned and readable up to the end of its last word (a buffer
 * whose size is a multiple of 4), to dst, which is anywhere */
static inline void fos_wcopy(void *dst, const void *src, int n)
{
    uint8_t *d = dst;
    const fos_word *s = src;
    if (n <= 0) return;
    unsigned lead = (unsigned) (-(uintptr_t) d & 3);    /* bytes to the destination's next boundary */
    if (lead && n >= 8)
    {
        /* the first word fills the destination up to its boundary; what is left of each word waits
         * for the low bytes of the next */
        unsigned up = 8 * lead, down = 32 - up;
        uint32_t w = *s++;
        for (unsigned i = 0; i < lead; i++) *d++ = (uint8_t) (w >> (8 * i));
        uint32_t carry = w >> up;
        n -= 4;                                         /* bytes of src not yet loaded */
        fos_word *o = (fos_word *) d;
        for (; n >= 16; n -= 16, o += 4, s += 4)
        {
            uint32_t a = s[0], b = s[1], c = s[2], e = s[3];
            o[0] = carry | a << down;
            o[1] = a >> up | b << down;
            o[2] = b >> up | c << down;
            o[3] = c >> up | e << down;
            carry = e >> up;
        }
        for (; n >= 4; n -= 4)
        {
            w = *s++;
            *o++ = carry | w << down;
            carry = w >> up;
        }
        d = (uint8_t *) o;
        for (unsigned i = 0; i < 4 - lead; i++) *d++ = (uint8_t) (carry >> (8 * i));
    }
    else if (!lead)
    {
        fos_word *o = (fos_word *) d;
        for (; n >= 16; n -= 16, o += 4, s += 4)
        {
            uint32_t a = s[0], b = s[1], c = s[2], e = s[3];
            o[0] = a; o[1] = b; o[2] = c; o[3] = e;
        }
        for (; n >= 4; n -= 4) *o++ = *s++;
        d = (uint8_t *) o;
    }
    /* the end, or all of a short one: the bytes of one word at a time */
    while (n > 0)
    {
        uint32_t w = *s++;
        for (int i = 0; i < 4 && n > 0; i++, n--) *d++ = (uint8_t) (w >> (8 * i));
    }
}

#endif

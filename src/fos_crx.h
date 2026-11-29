/* fos_crx: row-by-row decoder for Canon CRX (CR3) "plain RAW" (imageLevels == 0)
 * images, as the EOS R writes them. No libc beyond memcpy/memset, no stdio,
 * no malloc (fos_port_alloc / fos_port_free only), no global state.
 *
 * Derived from LibRaw's src/decoders/crx.cpp (Copyright (C) 2018-2019 Alexey
 * Danilchenko, (C) 2019 Alex Tutubalin, LibRaw LLC; LGPL 2.1 / CDDL 1.0),
 * itself derived from Canon's CRX format as reverse engineered there. This
 * file is distributed under GPL-2.0 together with the rest of the repository.
 */
#ifndef _fos_crx_h_
#define _fos_crx_h_

#include <stdint.h>

struct fos_crx;

/* read n bytes at absolute file offset `off` into buf; return n on success, else <n */
typedef int (*fos_crx_read_fn)(void *ctx, unsigned off, void *buf, int n);

/* cmp1: the CMP1 box payload exactly as LibRaw's crxParseImageHeader takes it
 * (52 bytes). data_off/data_len: the image sample (the CRX bitstream, starting
 * with the mdat header: tile/plane/subband headers) at absolute file offset
 * data_off. Returns NULL on failure with *err set to a short static string
 * (e.g. "C-RAW: set Image quality RAW" for imageLevels>0, or any unsupported
 * feature). On success *w,*h = full raw frame size (e.g. 6888 x 4546), CFA
 * order exactly as LibRaw produces it. */
struct fos_crx *fos_crx_open(const uint8_t *cmp1, int cmp1_len, unsigned data_off, unsigned data_len,
                             fos_crx_read_fn rd, void *ctx, int *w, int *h, const char **err);

/* next raw row, top to bottom, *w uint16 samples (14-bit values as LibRaw
 * produces them). 0 ok, <0 error (and every later call also fails). */
int fos_crx_row(struct fos_crx *c, uint16_t *row);

void fos_crx_close(struct fos_crx *c);

void fos_crx_set_buf_kb(int kb);                 /* what each stream reads at a time, 32..256 KB (default 64) */
int fos_crx_bufsize(const struct fos_crx *c);   /* what each stream reads from the file at a time */
int fos_crx_bits(const struct fos_crx *c);   /* sample precision, e.g. 14 */

#endif

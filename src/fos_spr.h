/* fos_spr.h: sprites for Film OS 2 - pictures drawn once, then only copied.
 *
 * Anything costly to draw (a canister, a label, a block of text) is drawn once into a scratch canvas
 * over the backdrop it will sit on, and kept as runs of the pixels that differ from that backdrop.
 * Putting it on screen is then a few memcpy per row, whatever it took to draw. The backdrop behind a
 * sprite may change from row to row but not along a row, so a sprite can slide sideways over it and
 * still match: what it leaves out is the backdrop itself.
 *
 * A sprite is one block of memory (fos_port_alloc), nothing else to free. */

#ifndef _fos_spr_h_
#define _fos_spr_h_

#include <stdint.h>
#include "fos_gfx.h"

struct fos_spr
{
    int16_t w, h;               /* its box */
    int16_t ox, oy;             /* where the box's corner was in the canvas it was taken from */
    int size;                   /* bytes, this header included */
    uint32_t rows[];            /* h offsets from the start of the sprite to each row's runs */
    /* each row: runs of { uint16_t skip, uint16_t len, uint8_t px[len] }, ending with len 0 */
};

/* the pixels of cv's box (x, y, w, h) that differ from the backdrop bg (same pitch and layout as cv)
 * as a sprite; NULL if there is no memory or nothing differs */
struct fos_spr *fos_spr_take(const struct fos_canvas *cv, const uint8_t *bg, int x, int y, int w, int h);

/* the sprite with its box's corner at (x, y), inside cv's clip; remap (or NULL) changes every
 * pixel on the way, 256 entries: a dimmer light, say */
void fos_spr_put(struct fos_canvas *cv, const struct fos_spr *s, int x, int y, const uint8_t *remap);

/* the sprite at another size, about a point: the pixel that was at (px, py) in the canvas it was
 * taken from goes to (x, y), and the rest stands scale / 256 as far from it. Rows and columns are
 * picked, not blended, and each row keeps the backdrop it was drawn over: for something on its way,
 * not for something at rest. At 256 it is fos_spr_put */
void fos_spr_put_scaled(struct fos_canvas *cv, const struct fos_spr *s, int x, int y, int px, int py,
                        int scale, const uint8_t *remap);

void fos_spr_free(struct fos_spr *s);

#endif

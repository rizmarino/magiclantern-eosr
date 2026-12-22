/* fos_dev: developing film in the camera, a frame at a time.
 *
 * The frame's CR2 is read a chunk at a time and its lossless JPEG decoded;
 * every sample is added straight into the print pixel it falls in, so the
 * 18 million sample mosaic becomes a 720 x 480 picture without ever being
 * held: a box filter and the demosaic in one. The print then gets what
 * the desktop darkroom (Darkrooms) does: daylight balance, the camera's colours
 * to sRGB, the scanner's exposure, the film's balance, vignette and
 * halation, the film's colour (a 3D table built from the same film model),
 * and grain. Finally it is reduced to FOS_PRINT_COLOURS colours with error
 * diffusion, its own palette, for the 8-bit screen.
 *
 * Everything runs in steps that stop after a time budget, so the film OS
 * keeps animating on the same task: no threads, no locks.
 */

#include "fos.h"
#include "fos_dev.h"
#include "fos_jpeg.h"
#include <math.h>
#include <string.h>

#ifdef FOS_DEV_TEST
#include <stdlib.h>
void fos_dev_test_sample(int x, int y, int v);
#elif !defined(CONFIG_MAGICLANTERN)
#include <stdlib.h>                 /* getenv: FOS_SMALLRAW on a computer (fos_port_small_raw) */
#endif

static int u16le(const uint8_t *p) { return p[0] | p[1] << 8; }
static unsigned u32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned) p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8); p[2] = (uint8_t) (v >> 16); p[3] = (uint8_t) (v >> 24); }

const struct fos_look *fos_look_of(const char *key)
{
    for (int i = 0; i < fos_nlooks; i++)
        if (!strcmp(fos_looks[i].key, key)) return &fos_looks[i];
    for (int i = 0; i < fos_nmore_looks; i++)
        if (!strcmp(fos_more_looks[i].key, key)) return &fos_more_looks[i];
    return &fos_looks[0];
}

#ifdef FOS_DEV_TEST
/* ---------------------------------------------------------------- the film model
 * Only the build runs it, to mix a film's table from its look
 * (fos_dev_table, devtest -T). The camera reads the tables: #124. */

static const float LUMA[3] = { 0.2126f, 0.7152f, 0.0722f };
static const float REF[7][3] = {        /* red orange yellow green cyan blue magenta */
    { 1, 0, 0 }, { 1, 0.5f, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 1, 1 }, { 0, 0, 1 }, { 1, 0, 1 } };
#define PI_F 3.14159265f

static float dot3(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static float hue_angle(int i)
{
    static float angle[7];
    static int ready;
    if (!ready)
    {
        for (int k = 0; k < 7; k++)
        {
            float y = dot3(REF[k], LUMA);
            angle[k] = atan2f((REF[k][0] - y) / 1.5748f, (REF[k][2] - y) / 1.8556f);
        }
        ready = 1;
    }
    return angle[i];
}

static float wrap(float a)
{
    a = fmodf(a + PI_F, 2 * PI_F);
    if (a < 0) a += 2 * PI_F;
    return a - PI_F;
}

/* the characteristic curve: logistic in log2 exposure around mid grey */
static float curve(float x, float slope, float pivot, float black, float white)
{
    float xx = log2f((x > 1e-6f ? x : 1e-6f) / 0.18f) - pivot;
    float k = 4 * slope / (white - black);
    return black + (white - black) / (1 + expf(-k * xx));
}

static void shift_hues(const struct fos_look *f, float rgb[3])
{
    float y = dot3(rgb, LUMA);
    float cb = (rgb[2] - y) / 1.8556f, cr = (rgb[0] - y) / 1.5748f;
    float h = atan2f(cr, cb), c = sqrtf(cb * cb + cr * cr);
    float gate = c / 0.04f > 1 ? 1 : c / 0.04f;
    float dh = 0, cm = 1;
    const float sigma = 35 * PI_F / 180;
    for (int i = 0; i < f->nhues; i++)
    {
        const struct fos_hue_shift *s = &f->hues[i];
        float hs = hue_angle(s->from);
        float d = wrap(h - hs) / sigma;
        float w = expf(-0.5f * d * d) * gate;
        if (s->from != s->to) dh += w * s->amount * wrap(hue_angle(s->to) - hs);
        cm *= 1 + w * (s->chroma - 1);
    }
    h += dh;
    c *= cm;
    cb = c * cosf(h); cr = c * sinf(h);
    rgb[0] = y + 1.5748f * cr;
    rgb[2] = y + 1.8556f * cb;
    rgb[1] = (y - LUMA[0] * rgb[0] - LUMA[2] * rgb[2]) / LUMA[1];
}

void fos_film_color(const struct fos_look *f, const float in[3], float out[3])
{
    if (f->mono)
    {
        float v = curve(dot3(in, f->mono_mix), f->contrast[0], f->pivot[0], f->black[0], f->white[0]);
        out[0] = out[1] = out[2] = v;
        return;
    }
    float y = dot3(in, LUMA), lin[3];
    for (int c = 0; c < 3; c++)
    {
        lin[c] = y + (in[c] - y) * f->sat;
        if (lin[c] < 0) lin[c] = 0;
        out[c] = curve(lin[c], f->contrast[c], f->pivot[c], f->black[c], f->white[c]);
    }
    if (f->nhues) shift_hues(f, out);
}

#endif  /* FOS_DEV_TEST: the film model */

/* ---------------------------------------------------------------- the film's table */

/* The film's colour as a 3D table over Cineon log code (the density of a
 * film scan): the same thing `lut.py export` writes, and as close to the
 * lab's model. The camera does not make it. The build makes every film's
 * (tools/gentables.py), the card carries them in ML/DARKROOM, and the same
 * files go to the desktop darkroom, so the two give the same colour. */
#define GRID 33
#define NGRID (GRID * GRID * GRID)
#define LOOK_MODEL 1                    /* bump when fos_film_color changes */
#define CIN_BLACK 0.0108f               /* 10^((95 - 685) * 0.002 / 0.6) */

static struct
{
    uint8_t lut[NGRID][3];
    /* linear (4096 = 1.0) -> grid position (1/256) of its Cineon code:
     * 0..4095 one by one, then up to 65535 in steps of 16 */
    uint16_t cin[4096 + 3841];
} *tab;
static int lut_film = -1, lut_built;            /* lut_built: grid points done */
static char cache_dir[128];

void fos_dev_cache(const char *dir)
{
    snprintf(cache_dir, sizeof(cache_dir), "%s", dir ? dir : "");
}

void fos_dev_release()
{
    fos_port_free(tab);
    tab = 0;
    lut_film = -1;
}

#ifdef FOS_DEV_TEST
static float cineon_decode(float v)
{
    float x = powf(10, (v * 1023 - 685) / 300);
    return (x - CIN_BLACK) / (1 - CIN_BLACK);
}
#endif

static int cineon_encode(float lin)
{
    float x = (lin > 0 ? lin : 0) * (1 - CIN_BLACK) + CIN_BLACK;
    float v = (685 + 300 * log10f(x)) / 1023;
    return v < 0 ? 0 : v > 1 ? 65535 : (int) (v * 65535 + 0.5f);
}

static int tables_ready()
{
    if (tab) return 1;
    tab = fos_port_alloc(sizeof(*tab));
    if (!tab) return 0;
    for (int i = 0; i < 4096 + 3841; i++)
    {
        int code = cineon_encode((i < 4096 ? i : 4096 + (i - 4096) * 16) / 4096.0f);
        tab->cin[i] = (uint16_t) ((code * ((GRID - 1) * 256)) >> 16);
    }
    lut_film = -1;
    return 1;
}

/* linear 0..65535 (4096 = 1.0, up to 16) -> grid position in 1/256 */
FOS_INLINE int cin_pos(const uint16_t *cin, int lin)
{
    return cin[lin < 4096 ? lin : lin > 65535 ? 4096 + 3840 : 4096 + ((lin - 4096) >> 4)];
}

/* the look's numbers, so a table on the card is only used for the same look */
/* the look's numbers and its film, so a table on the card is only used
 * for the same look (tools/genfilms.py works it out the same way for the
 * tables it bakes from LUTs) */
static uint32_t look_hash(const struct fos_look *f)
{
    const uint8_t *p = (const uint8_t *) &f->balance;
    const uint8_t *e = (const uint8_t *) f->mono_mix + sizeof(f->mono_mix);
    uint32_t h = 2166136261u ^ (GRID * 256 + LOOK_MODEL);
    for (const char *k = f->key; *k; k++) h = (h ^ (uint8_t) *k) * 16777619u;
    for (; p < e; p++) h = (h ^ *p) * 16777619u;
    return h;
}

static void *lut_file(int film, int write)
{
    if (!cache_dir[0]) return 0;
    char path[160];
    snprintf(path, sizeof(path), "%s/LOOK%02d.LUT", cache_dir, film);
    return fos_port_open(path, write);
}

static int lut_load(const struct fos_look *f, int film)
{
    void *fp = lut_file(film, 0);
    if (!fp) return 0;
    uint8_t h[8];
    int ok = fos_port_read(fp, h, 8) == 8 && !memcmp(h, "FOL1", 4) && u32le(h + 4) == look_hash(f)
          && fos_port_read(fp, tab->lut, sizeof(tab->lut)) == (int) sizeof(tab->lut);
    fos_port_close(fp);
    return ok;
}

/* the film's table from the card into memory; 0 when the card has none
 * for this look */
static __attribute__((noinline)) int table_load(const struct fos_look *f, int film)
{
    if (lut_film == film && lut_built >= NGRID) return 1;
    lut_film = film;
    lut_built = lut_load(f, film) ? NGRID : 0;
    if (lut_built >= NGRID) return 1;
    lut_film = -1;
    return 0;
}

#ifdef FOS_DEV_TEST
static void lut_save(const struct fos_look *f, int film)
{
    void *fp = lut_file(film, 1);
    if (!fp) return;
    uint8_t h[8] = { 'F', 'O', 'L', '1' };
    put32(h + 4, look_hash(f));
    fos_port_write(fp, h, 8);
    fos_port_write(fp, tab->lut, sizeof(tab->lut));
    fos_port_close(fp);
}

/* The film's table mixed from its look, into memory and into the cache:
 * how the build makes the table of a film whose colour is its look
 * (devtest -T, for tools/gentables.py). */
int fos_dev_table(int film)
{
    if (!tables_ready()) return 0;
    film = fos_clamp(film, 0, fos_nfilms - 1);
    const struct fos_look *f = fos_look_of(fos_films[film].key);
    for (int i = 0; i < NGRID; i++)
    {
        int r = i % GRID, g = (i / GRID) % GRID, b = i / (GRID * GRID);
        float lin[3] = { cineon_decode(r / (float) (GRID - 1)), cineon_decode(g / (float) (GRID - 1)),
                         cineon_decode(b / (float) (GRID - 1)) }, out[3];
        fos_film_color(f, lin, out);
        for (int c = 0; c < 3; c++)
        {
            int v = (int) (out[c] * 255 + 0.5f);
            tab->lut[i][c] = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
    lut_film = film;
    lut_built = NGRID;
    lut_save(f, film);
    return 1;
}
#endif

/* tetrahedral lookup at grid positions in 1/256: the four corners of the
 * cell's tetrahedron the point is in, weighted */
FOS_INLINE void lut_apply(const uint8_t (*lut)[3], int pr, int pg, int pb, uint8_t out[3])
{
    int fr = pr & 255, fg = pg & 255, fb = pb & 255;
    const uint8_t *p = lut[((pb >> 8) * GRID + (pg >> 8)) * GRID + (pr >> 8)];
    const int R = 3, G = 3 * GRID, B = 3 * GRID * GRID;
    int o1, o2, w0, w1, w2, w3;
    if (fr >= fg)
    {
        if (fg >= fb)      { o1 = R; o2 = R + G; w0 = 256 - fr; w1 = fr - fg; w2 = fg - fb; w3 = fb; }
        else if (fr >= fb) { o1 = R; o2 = R + B; w0 = 256 - fr; w1 = fr - fb; w2 = fb - fg; w3 = fg; }
        else               { o1 = B; o2 = R + B; w0 = 256 - fb; w1 = fb - fr; w2 = fr - fg; w3 = fg; }
    }
    else
    {
        if (fb >= fg)      { o1 = B; o2 = G + B; w0 = 256 - fb; w1 = fb - fg; w2 = fg - fr; w3 = fr; }
        else if (fb >= fr) { o1 = G; o2 = G + B; w0 = 256 - fg; w1 = fg - fb; w2 = fb - fr; w3 = fr; }
        else               { o1 = G; o2 = R + G; w0 = 256 - fg; w1 = fg - fr; w2 = fr - fb; w3 = fb; }
    }
    const int o3 = R + G + B;
    for (int c = 0; c < 3; c++, p++)
        out[c] = (uint8_t) ((w0 * p[0] + w1 * p[o1] + w2 * p[o2] + w3 * p[o3] + 128) >> 8);
}

/* ---------------------------------------------------------------- the frame */

#define CHUNK       (192 * 1024)        /* read from the card at a time */
#define GW          (FOS_PRINT_W / 4)   /* the halation's grid */
#define GH          (FOS_PRINT_H / 4)
#define FAST_BITS   9
#define DIFF_BITS   11
#define UNPACK      2688                /* samples decoded at a time: an EOS M slice's row */
#define RAW_MAX     16384               /* the widest and tallest RAW frame taken (setup_maps) */
#define RAW_AREA    (64 << 20)          /* and the most samples, 67 million (the 5DS's are 53) */

enum { ST_OPEN, ST_DECODE, ST_KEY, ST_EXPOSE, ST_GLOW, ST_FINISH, ST_JPEG, ST_QUANT, ST_DITHER, ST_BIG, ST_WRITE, ST_DONE, ST_FAIL,
       ST_COUNT };

#define BIG_BANDS   64                  /* a big print's sums are kept in pieces of a megabyte */
#define BIG_ROWS    16                  /* its rows finished at a time: a row of JPEG blocks */
#ifndef FOS_BIG_PIECE
#define FOS_BIG_PIECE (1 << 20)         /* the most a piece takes; a computer's build (FOS_FULL) asks for more */
#endif

struct huff
{
    /* a code and its difference bits together, when they fit in
     * DIFF_BITS: difference << 4 | bits used; 0 = the slower way (small,
     * so it stays in the camera's data cache) */
    int16_t fastd[1 << DIFF_BITS];
    uint16_t fast[1 << FAST_BITS];      /* len << 8 | symbol, 0 = longer than FAST_BITS */
    int maxcode[18], valptr[17], mincode[17];
    uint8_t vals[256];
};

struct box { int lo[3], hi[3]; long count; };

struct fos_dev
{
    char cr2[128], print[128], when[20], fstop[8];
    char jpeg[160];                     /* the full-colour frame as a JPEG too, or "" */
    int film, frame;
    const struct fos_look *look;
    int stage, row;                     /* row: progress through a per-row stage */
    const char *err;
    char errbuf[48];
    void *f;

    /* the file, destuffed into whole bytes of entropy data */
    uint8_t *buf;
    const uint8_t *bp, *be, *safe, *ff; /* the next byte, the end, see fill() */
    int file_pos, file_end;
    uint32_t bitbuf;
    int vbits;

    /* the raw */
    int raw_w, raw_h, orient;
    int rphase;                         /* 1: the mosaic's red rows are the odd ones, see row_phase() */
    int crop_l, crop_t, crop_w, crop_h, ob_l, ob_r;
    int slices[3];
    int clrs, wide, high, bits, psv;
    struct huff *huff[4];
    struct huff tables[4];

    /* decoding */
    int jcol, comp, vpred[4];
    uint16_t samples[4 + UNPACK];
    int sl, sx, sy, sw, sx0;            /* where the next sample goes: slice, column in it, row */
    long done, total;

    /* the print being built */
    int ow, oh, ox0;                    /* picture size and its left edge on the print */
    int32_t *rowoff;                    /* raw row -> its place in the print's sums, or < 0 */
    uint16_t *seg_of, *seg_x0;          /* raw column -> its segment; a segment's first column */
    int32_t *seg_off;                   /* segment -> its place in the print's sums */
    uint8_t *seg_desc;                  /* a row's pieces: pairs (<= 4) | 0x40 a last even column | 0x80 an odd first */
    int32_t *desc_off;                  /* a piece's place in the print's sums */
    int32_t *seg_piece;                 /* a segment's first piece */
    uint8_t *rowob, *colob;             /* optical black */
    uint16_t *ne_r, *no_r, *ne_c, *no_c;    /* raw rows / columns per print line, even and odd */
    int rows_axis_x;                    /* raw rows run along the print's x (portrait) */
    uint32_t *sums;                     /* 3 per print pixel */
    int64_t black_sum;
    long black_n;
    int black16;                        /* black level, 1/16 raw units */
#define WBINS 1024
    uint32_t *whist;                    /* the brightest samples, counted: WBINS bins for each colour (white_clip) */
    int wbase, wshift;                  /* a bin's first raw value: wbase + (bin << wshift) */
    int clip;                           /* where this frame's samples clip, 4096 = WHITE_LEVEL */
    int white;                          /* the scale this frame's samples are divided by */
    const float (*xyz)[3];              /* the sensor's colours this frame's body has */
    int wb[3];                          /* the white balance the camera wrote into the frame: red, green, blue; 0s if none */
    struct fos_crx *crx;                /* a CR3 frame's decoder (parse_cr3); 0 for a CR2 */
    uint16_t *crxrow;                   /* its current raw row */
    float black_fixed;                  /* the black level the frame itself states (a CR3's), 0 if it doesn't */
    int crx_reads, crx_read_ms;         /* what the CR3 decoder asked of the card, for the log */
    int crx_buf;                        /* how much of the file each of its streams reads at a time */
    long us_row, us_scatter;            /* what the CR3 rows took to decode, and to go into the print, in us (for the log) */
    int pre[3];                         /* the frame's white balance and white level, raw/16 -> 1/4096, << 14 */
    int mat[3][3];                      /* camera -> linear sRGB, 1/4096 */
    int mul[3];                         /* exposure and film balance, 1/4096 */
    uint16_t *lin;                      /* in place of sums: linear sRGB, 4096 = 1.0 */
    int32_t *glow;                      /* halation, a quarter of the print each way */
    uint8_t *rgb;                       /* the finished print, RGB */
    uint8_t thumb[FOS_THUMB_W * FOS_THUMB_H * 3];
    int16_t vig_x[FOS_PRINT_W], vig_y[FOS_PRINT_H];
    uint8_t gx[FOS_PRINT_W], fx[FOS_PRINT_W];   /* glow cell and weight (1/8) per column */
    unsigned seed;                      /* the grain's, seeded per frame: the same frame develops alike */
    uint16_t pos[3 * FOS_PRINT_W];      /* a row's positions on the film's grid */

    /* palette */
    uint32_t *hist;
    uint8_t *inv;
    uint8_t pal[FOS_PRINT_COLOURS][3];
    int npal;
    struct box boxes[FOS_PRINT_COLOURS];
    uint8_t by_green[FOS_PRINT_COLOURS];   /* the palette in order of green */
    int16_t *err_rows;
    uint8_t *idx;

    /* the bigger print (fos_dev_big): the sensor binned big x big, summed
     * beside the screen's print as the RAW is read, finished a few rows at
     * a time into the JPEG and the zoom file once the screen's print has
     * given the exposure, the glow and the palette */
    int want_big;                       /* FOS_SIZE_M or _L asked for */
    char zoom[128];                     /* the zoom file, or "" */
    int jpeg_made, zoom_made;           /* this frame began writing them: taken off the card if it stops short */
    int big, bshift;                    /* raw pixels per print pixel each way (0: none); samples >> bshift are summed */
    int bstraight;                      /* the print's columns are the sensor's, in order (big_row) */
    int bsize;                          /* FOS_SIZE_* it comes to */
    int bw, bh;                         /* its size, upright */
    uint16_t **brow;                    /* each row's sums, 3 per pixel */
    uint16_t *bband[BIG_BANDS];
    int bband_bytes[BIG_BANDS];         /* each piece's size, its guard bytes after it */
    int bguard_bad;                     /* pieces whose guard bytes were found changed, logged once */
    uint8_t *barena;                    /* the block the tables below are in */
    uint16_t *bcmap, *brmap;            /* raw column / row -> its line of the print, 0xFFFF: none */
    uint16_t *bne_r, *bno_r, *bne_c, *bno_c;    /* as ne_r ..: raw rows / columns per line, even and odd */
    uint32_t *b32;                      /* a row at work: its sums, */
    uint16_t *bcam, *blin;              /* camera colour and positions, linear light */
    int16_t *bvig_x, *bvig_y;
    uint8_t *bgx, *bfx;
    uint8_t *brgb, *bidx;               /* BIG_ROWS rows finished: RGB for the JPEG, indices for the zoom file */
    /* a portrait big print's sums gathered a few print columns at a time while the RAW is read (big_row), in
     * brgb + bidx, which wait idle until enlarging: pband_n columns of bh pixels, the first pband_o0 (-1: none) */
    uint16_t *pband;
    int pband_n, pband_o0;
    int16_t *berr;
    struct fos_jpeg *bjpeg;
    void *bzoom;
    int bfail;                          /* 1: the JPEG couldn't all be written */

    /* the date in the corner (fos_dev_stamp): its mask at the screen's size and at the big print's */
    int stamp;
    uint8_t *smask[2];
    int sm_w[2], sm_h[2];

    /* where the time goes, for the log */
    int ms[ST_COUNT], t_mark, t_stage;

    /* Canon's own decoder, tried on a frame (hw_try): the bits it was asked for, 0 if it wasn't, and
     * what its samples came to against ours, read in its memory order and in the picture's */
    int hw_bpp, hw_read_ms, hw_dec_ms, strip_off, strip_end;
    int file_at;                        /* where the card's file stands, -1 if not known (refill) */
    long hw_n, hw_lin, hw_lin2, hw_ras, hw_ras2;
    int hw_sw[4], hw_l[4], hw_r[4];

    /* a Small print from the CR3's small raw (parse_cr3, eosr.33): 1 by the darkroom's own decoder,
     * 2 by Canon's (fos_dev_crxhw); 0: from the full raw */
    int small;
    int src_w, col0;                    /* the decoder's rows, and their first column in the picture (1: G R -> R G) */
    int gref_w, gref_h;                 /* the sensor's picture area, which the grain is scaled by, whichever raw is read */
    int sm_trak;                        /* the small raw's track + 1 (0: none); logged as crx_extract.py names it, trak<n> from 0 */
    unsigned sm_off, sm_size;           /* its sample in the file */
    uint8_t sm_cmp1[64];
    int sm_cmp1_len;
    int sm_read_ms, sm_dec_us;          /* Canon's decoder: its file read and its decode */
    int sm_held;                        /* Canon's decoder holds this frame's rows, small or full raw (released at the end) */
    /* the full raw's track (parse_cr3), for Canon's decoder of a Medium / Large / Full print (eosr.35): 1 when
     * its rows come from Canon's decoder, 0 from the darkroom's own */
    unsigned fr_off, fr_size;
    uint8_t fr_cmp1[64];
    int fr_cmp1_len;
    int full_hw;
};

/* Which raw rows are red-green: LibRaw has every Canon here RGGB from the
 * top left of the picture, and on these sensors the picture starts on raw
 * row 51 (LibRaw's identify.cpp, the canon[] table), so their red rows are
 * the odd ones; the others start on an even row (EOS M, 650D, 700D, 100D 52;
 * 6D, 70D 38; 5D Mark III 80; 500D 26; 1100D 18). Every left edge is even.
 * Read as even ones, a picture's colours came out pink or magenta (5D Mark II
 * #18, 60D #25). By the sensor's size, so a CR2 from any camera develops
 * right on any build. */
static int row_phase(int raw_w, int raw_h)
{
    static const uint16_t odd[][2] = {
        { 5792, 3804 },     /* 5D Mark II */
        { 5344, 3516 },     /* 550D, 600D, 60D */
        { 5360, 3516 },     /* 7D */
        { 4832, 3228 },     /* 50D */
    };
    for (unsigned i = 0; i < sizeof(odd) / sizeof(odd[0]); i++)
        if (raw_w == odd[i][0] && raw_h == odd[i][1]) return 1;
    return 0;
}

/* the bodies M-Film knows: the scale and the sensor's colours a frame's own body
 * takes it to, generated from ml-dev/cameras.txt (tools/gencams.py, #132) */
#include "fos_cams.h"
#include "fos_crx.h"
static const float RGB_XYZ[3][3] = { { 0.4124564f, 0.3575761f, 0.1804375f }, { 0.2126729f, 0.7151522f, 0.0721750f },
                                     { 0.0193339f, 0.1191920f, 0.9503041f } };



/* the row a frame's own name picks, -1 where the name is not one we know and
 * the build's own numbers stand */
static int body_index(const char *model)
{
    char b[64];
    int n = 0;
    while (model[n] && n < 63) { b[n] = model[n]; n++; }
    while (n > 0 && b[n - 1] == ' ') n--;                 /* the padding a body writes */
    b[n] = 0;
    if (n < 4) return -1;
    for (size_t i = 0; i < sizeof(BODIES) / sizeof(BODIES[0]); i++)
    {
        const char *t = BODIES[i].name;
        int j = 0;
        for (; b[j] && t[j]; j++)
        {
            int a = b[j] >= 'a' && b[j] <= 'z' ? b[j] - 32 : b[j];
            int c = t[j] >= 'a' && t[j] <= 'z' ? t[j] - 32 : t[j];
            if (a != c) break;
        }
        if (!b[j] && !t[j]) return (int) i;
    }
    return -1;
}

static int white_for_model(const char *model)
{
    int i = body_index(model);
    return i < 0 ? 0 : BODIES[i].white;
}

static const float (*xyz_for_model(const char *model))[3]
{
    int i = body_index(model);
    return i < 0 ? 0 : BODIES[i].xyz;
}

static int fail(struct fos_dev *d, const char *why)
{
    d->err = why;
    d->stage = ST_FAIL;
    return -1;
}

/* a buffer couldn't be had: which one, for the log */
static int fail_mem(struct fos_dev *d, int size)
{
    snprintf(d->errbuf, sizeof(d->errbuf), "out of memory (%d KB)", (size + 1023) / 1024);
    return fail(d, d->errbuf);
}

/* The per-pixel finishing at -O3 on the camera (the module is built -Os): the decoder gained a third from it (eosr.19/20),
 * and a Large print is 7.5 million pixels through these (eosr.20: 36 s). Not the whole file: the module would grow. */
#ifdef __ARM__
#define FOS_HOT __attribute__((optimize("O3")))
#else
#define FOS_HOT
#endif

/* ---- reading */

/* The furthest into a file anything is read from. The offsets in a file
 * are 32 bits, and a damaged one's can be anything: kept below this, an
 * offset fits an int, and so does one with a few kilobytes added to it
 * (an IFD's entries, the RAW's header). A CR2 is tens of megabytes. */
#define FILE_MAX 0x7fff0000u

static int read_at(struct fos_dev *d, unsigned offset, void *buf, int size)
{
    d->file_at = -1;
    if (offset > FILE_MAX || fos_port_seek(d->f, (int) offset) < 0) return 0;
    int got = fos_port_read(d->f, buf, size);
    if (got == size) d->file_at = (int) offset + got;
    return got == size;
}


/* the value of TIFF tag `tag` in the IFD at `ifd` (offset for anything
 * longer than 4 bytes), and its count; 0 when absent */
static unsigned tiff_tag(struct fos_dev *d, unsigned ifd, int tag, unsigned *count)
{
    uint8_t n2[2], e[12];
    if (!read_at(d, ifd, n2, 2)) return 0;
    int n = u16le(n2);
    for (int i = 0; i < n && i < 400; i++)
    {
        /* ifd is at most FILE_MAX here (read_at): this doesn't wrap */
        if (!read_at(d, ifd + 2 + 12 * i, e, 12)) return 0;
        if (u16le(e) != tag) continue;
        int type = u16le(e + 2);
        unsigned cnt = u32le(e + 4);
        if (count) *count = cnt;
        if (type == 3 && cnt <= 2) return u16le(e + 8);
        return u32le(e + 8);
    }
    return 0;
}

static int parse_tiff(struct fos_dev *d)
{
    uint8_t h[16];
    if (!read_at(d, 0, h, 16)) return fail(d, /* i18n: xs */ N_("can't read the file"));
    if (h[0] != 'I' || h[1] != 'I' || h[8] != 'C' || h[9] != 'R') return fail(d, /* i18n: xs */ N_("not a CR2 file"));
    unsigned ifd0 = u32le(h + 4), raw_ifd = u32le(h + 12);
    unsigned o = tiff_tag(d, ifd0, 0x0112, 0);
    d->orient = o >= 1 && o <= 8 ? (int) o : 1;

    /* the body that took the frame (Canon's name for it), which fixes the
     * scale below; the build's own number where it is not one we know */
    d->white = WHITE_LEVEL; d->xyz = XYZ_CAM;
    unsigned mc = 0, mo = tiff_tag(d, ifd0, 0x0110, &mc);
    if (mo && mc >= 4 && mc <= 64)
    {
        char nm[65];
        unsigned n = mc < sizeof(nm) ? mc : sizeof(nm) - 1;
        if (read_at(d, mo, nm, n))
        {
            const float (*x)[3];
            nm[n] = 0;
            int w = white_for_model(nm);
            if (w) d->white = w;
            if ((x = xyz_for_model(nm))) d->xyz = x;
        }
    }

    /* the sensor's picture area from the Canon maker note, if it says */
    d->crop_l = -1;
    unsigned exif = tiff_tag(d, ifd0, 0x8769, 0);
    unsigned mn = exif ? tiff_tag(d, exif, 0x927C, 0) : 0;
    unsigned cnt = 0;
    unsigned si = mn ? tiff_tag(d, mn, 0x00E0, &cnt) : 0;
    if (si && cnt >= 13)
    {
        uint8_t s[26];
        if (read_at(d, si, s, 26))
        {
            d->crop_l = u16le(s + 10); d->crop_t = u16le(s + 12);
            d->crop_w = u16le(s + 14) - d->crop_l + 1; d->crop_h = u16le(s + 16) - d->crop_t + 1;
            d->ob_l = u16le(s + 18); d->ob_r = u16le(s + 22);
        }
    }

    /* The white balance the camera was on, from Canon's colour data in the
     * maker note: red, green, green, blue from its 64th value on. That is
     * where every camera M-Film is built for keeps it (checked against
     * LibRaw on a frame from each: #123). Canon writes the greens as 1024,
     * which tells a block laid out some other way from one that is read
     * right; then the frame is developed with the matrix's daylight. */
    d->wb[0] = d->wb[1] = d->wb[2] = 0;
    unsigned cd = mn ? tiff_tag(d, mn, 0x4001, &cnt) : 0;
    if (cd && cd <= FILE_MAX && cnt >= 67)
    {
        uint8_t w[8];
        if (read_at(d, cd + 2 * 63, w, 8))
        {
            int r = u16le(w), g = u16le(w + 2), g2 = u16le(w + 4), b = u16le(w + 6);
            if (g == g2 && g >= 512 && g <= 4096 && r >= g / 4 && r <= g * 8 && b >= g / 4 && b <= g * 8)
            {
                d->wb[0] = r; d->wb[1] = g; d->wb[2] = b;
            }
        }
    }

    unsigned off = tiff_tag(d, raw_ifd, 0x0111, 0);
    if (!off) return fail(d, /* i18n: xs */ N_("no RAW in this file"));
    if (off > FILE_MAX) return fail(d, /* i18n: xs */ N_("can't read the RAW"));
    d->file_pos = (int) off;
    /* its length; none, or more than the file can hold: up to the file's end */
    unsigned len = tiff_tag(d, raw_ifd, 0x0117, 0);
    d->file_end = (int) (len && len <= FILE_MAX - off ? off + len : FILE_MAX);
    d->strip_off = d->file_pos; d->strip_end = d->file_end;      /* the JPEG whole, from its SOI */
    d->slices[0] = 0;
    unsigned sl = tiff_tag(d, raw_ifd, 0xC640, &cnt);
    if (sl && cnt == 3)
    {
        uint8_t s[6];
        if (read_at(d, sl, s, 6))
        {
            d->slices[0] = u16le(s); d->slices[1] = u16le(s + 2); d->slices[2] = u16le(s + 4);
        }
    }
    return 1;
}

/* ---- a CR3: ISO base media boxes, the camera's metadata in three of them and in the timed-metadata
 * track, and the picture as a CRX image (fos_crx.c). The EOS R's, the only body that writes them here. */

static unsigned be32(const uint8_t *p) { return (unsigned) p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* the box `type` among those in [from, end): where its payload starts and ends */
static int box_find(struct fos_dev *d, unsigned from, unsigned end, const char *type, unsigned *ps, unsigned *pe)
{
    uint8_t h[16];
    for (int n = 0; n < 64 && from + 8 <= end && end <= FILE_MAX; n++)
    {
        if (!read_at(d, from, h, 8)) return 0;
        unsigned sz = be32(h), hdr = 8;
        if (sz == 1)
        {
            if (!read_at(d, from + 8, h + 8, 8) || be32(h + 8)) return 0;     /* 64-bit size: files under 4 GB */
            sz = be32(h + 12); hdr = 16;
        }
        else if (sz == 0) sz = end - from;
        if (sz < hdr || sz > end - from) return 0;
        if (!memcmp(h + 4, type, 4)) { *ps = from + hdr; *pe = from + sz; return 1; }
        from += sz;
    }
    return 0;
}

/* tag `tag` of the TIFF at `base` (a box's payload, offsets inside it relative to it): its type, count, and
 * value (a short or long that fits) or its offset from base */
static int tiff_tag_at(struct fos_dev *d, unsigned base, int tag, int *type, unsigned *cnt, unsigned *val)
{
    uint8_t h[8], e[12];
    if (base > FILE_MAX || !read_at(d, base, h, 8) || h[0] != 'I' || h[1] != 'I') return 0;
    unsigned ifd = u32le(h + 4);
    uint8_t n2[2];
    if (ifd > 0x100000 || !read_at(d, base + ifd, n2, 2)) return 0;
    int n = u16le(n2);
    for (int i = 0; i < n && i < 400; i++)
    {
        if (!read_at(d, base + ifd + 2 + 12 * i, e, 12)) return 0;
        if (u16le(e) != tag) continue;
        *type = u16le(e + 2); *cnt = u32le(e + 4);
        *val = (*type == 3 && *cnt <= 2) ? (unsigned) u16le(e + 8) : u32le(e + 8);
        return 1;
    }
    return 0;
}

/* the sample (offset and size) of a track whose sample table is in `trak`, and its CMP1 box if it has one */
static int cr3_track(struct fos_dev *d, unsigned ts, unsigned te, unsigned *so, unsigned *ssz, uint8_t *cmp1, int *cmp1_len, int *vid)
{
    unsigned a, b, mdia_s, mdia_e, minf_s, minf_e, stbl_s, stbl_e, p, e;
    uint8_t t[16];
    if (!box_find(d, ts, te, "mdia", &mdia_s, &mdia_e) || !box_find(d, mdia_s, mdia_e, "minf", &minf_s, &minf_e)
        || !box_find(d, minf_s, minf_e, "stbl", &stbl_s, &stbl_e)) return 0;
    *vid = box_find(d, minf_s, minf_e, "vmhd", &a, &b);
    /* stsz: version and flags, then the one size of every sample or 0, the count, and each size */
    if (!box_find(d, stbl_s, stbl_e, "stsz", &p, &e) || !read_at(d, p + 4, t, 12)) return 0;
    *ssz = be32(t) ? be32(t) : be32(t + 4) ? be32(t + 8) : 0;
    if (!*ssz || *ssz > FILE_MAX) return 0;
    if (box_find(d, stbl_s, stbl_e, "co64", &p, &e))
    {
        if (!read_at(d, p + 8, t, 8) || be32(t)) return 0;
        *so = be32(t + 4);
    }
    else if (box_find(d, stbl_s, stbl_e, "stco", &p, &e))
    {
        if (!read_at(d, p + 8, t, 4)) return 0;
        *so = be32(t);
    }
    else return 0;
    *cmp1_len = 0;
    if (box_find(d, stbl_s, stbl_e, "stsd", &p, &e))
    {
        /* the sample entry (CRAW) after the table's version, flags and count; its own boxes after its 82-byte header */
        unsigned es = p + 8, cs, ce;
        if (box_find(d, es, e, "CRAW", &cs, &ce) && box_find(d, cs + 82, ce, "CMP1", &a, &b) && b - a <= 128)
        {
            if (!read_at(d, a, cmp1, (int) (b - a))) return 0;
            *cmp1_len = (int) (b - a);
        }
    }
    return 1;
}

static int crx_rd(void *ctx, unsigned off, void *buf, int n);

static int parse_cr3(struct fos_dev *d)
{
    unsigned moov_s, moov_e, uu_s, uu_e, cs, ce, a, b;
    uint8_t h[32];
    int type;
    unsigned cnt, val;
    if (!read_at(d, 0, h, 12) || memcmp(h + 4, "ftyp", 4) || memcmp(h + 8, "crx ", 4)) return fail(d, "not a CR3 file");
    unsigned size = 0;
    {
        /* the file's end: the last box's, found by walking: the top level is a handful of boxes */
        unsigned q = 0;
        for (int n = 0; n < 32 && read_at(d, q, h, 8); n++)
        {
            unsigned sz = be32(h);
            if (sz == 1) { if (!read_at(d, q + 8, h + 8, 8) || be32(h + 8)) break; sz = be32(h + 12); }
            if (sz < 8) break;
            if (q + sz < q) break;
            q += sz;
            size = q;
        }
        if (size < 1024 || size > FILE_MAX) size = FILE_MAX;
    }
    if (!box_find(d, 0, size, "moov", &moov_s, &moov_e)) return fail(d, "no moov in this CR3");
    if (!box_find(d, moov_s, moov_e, "uuid", &uu_s, &uu_e)) return fail(d, "no camera data in this CR3");

    /* IFD0: the body's name, the orientation */
    d->orient = 1;
    d->white = WHITE_LEVEL; d->xyz = XYZ_CAM;
    if (box_find(d, uu_s + 16, uu_e, "CMT1", &cs, &ce))
    {
        if (tiff_tag_at(d, cs, 0x0112, &type, &cnt, &val) && val >= 1 && val <= 8) d->orient = (int) val;
        if (tiff_tag_at(d, cs, 0x0110, &type, &cnt, &val) && cnt >= 4 && cnt <= 64)
        {
            char nm[65];
            unsigned n = cnt < sizeof(nm) ? cnt : sizeof(nm) - 1;
            if (read_at(d, cs + val, nm, n))
            {
                const float (*x)[3];
                nm[n] = 0;
                int w = white_for_model(nm);
                if (w) d->white = w;
                if ((x = xyz_for_model(nm))) d->xyz = x;
            }
        }
    }
    /* the sensor's picture area (Canon's SensorInfo, in the maker note) */
    d->crop_l = -1;
    if (box_find(d, uu_s + 16, uu_e, "CMT3", &cs, &ce) && tiff_tag_at(d, cs, 0x00E0, &type, &cnt, &val) && cnt >= 13)
    {
        uint8_t s[26];
        if (read_at(d, cs + val, s, 26))
        {
            d->crop_l = u16le(s + 10); d->crop_t = u16le(s + 12);
            d->crop_w = u16le(s + 14) - d->crop_l + 1; d->crop_h = u16le(s + 16) - d->crop_t + 1;
            d->ob_l = u16le(s + 18); d->ob_r = u16le(s + 22);
        }
    }

    /* the tracks: the biggest CRX image is the RAW; the one with no picture (nmhd) is the camera's per-frame
     * metadata, whose Canon colour data (version 17, the R's) has the white balance, the black and the white */
    d->wb[0] = d->wb[1] = d->wb[2] = 0;
    d->black_fixed = 0;
    uint8_t cmp1[128], best_cmp1[128];
    int best_len = 0, best_w = 0;
    unsigned best_off = 0, best_size = 0, meta_off = 0, meta_size = 0;
    unsigned from = moov_s;
    d->sm_trak = 0;
    for (int n = 0; n < 8 && box_find(d, from, moov_e, "trak", &a, &b); n++)
    {
        unsigned so = 0, ssz = 0;
        int len = 0, vid = 0;
        if (cr3_track(d, a, b, &so, &ssz, cmp1, &len, &vid))
        {
            if (len >= 16)
            {
                int w = (int) be32(cmp1 + 8);
                if (w > best_w) { best_w = w; best_off = so; best_size = ssz; best_len = len; memcpy(best_cmp1, cmp1, len); }
                /* the EOS R's small raw: 1624 x 1080, 14 bits, 4 planes, no wavelet levels (as Canon's decoder
                 * takes it too: filmroll.c gates the same) */
                if (w == 1624 && be32(cmp1 + 12) == 1080 && len >= 32 && len <= (int) sizeof(d->sm_cmp1) && cmp1[0x18] == 14
                    && cmp1[0x19] >> 4 == 4 && !(cmp1[0x1A] & 0xF) && !d->sm_trak)
                {
                    d->sm_trak = n + 1; d->sm_off = so; d->sm_size = ssz; d->sm_cmp1_len = len;
                    memcpy(d->sm_cmp1, cmp1, len);
                }
            }
            else if (!vid && ssz >= 64 && ssz < (1 << 20)) { meta_off = so; meta_size = ssz; }
        }
        from = b;
    }
    if (!best_len) return fail(d, "no RAW in this CR3");
    d->fr_cmp1_len = 0;
    if (best_len <= (int) sizeof(d->fr_cmp1))
    {
        d->fr_off = best_off; d->fr_size = best_size; d->fr_cmp1_len = best_len;
        memcpy(d->fr_cmp1, best_cmp1, best_len);
    }
    if (meta_off)
    {
        /* its records: size (4), type (2), 6 more; type 8 holds sub-records (size, tag, a TIFF), tag 0x927C the maker note */
        unsigned p = meta_off, end = meta_off + meta_size;
        for (int n = 0; n < 16 && p + 12 <= end; n++)
        {
            uint8_t r[8];
            if (!read_at(d, p, r, 6)) break;
            unsigned rsz = u32le(r), rt = u16le(r + 4);
            if (rsz < 12 || rsz > end - p) break;
            if (rt == 8)
            {
                for (unsigned q = p + 12; q + 8 <= p + rsz;)
                {
                    if (!read_at(d, q, r, 8)) break;
                    unsigned l = u32le(r), tag = u32le(r + 4);
                    if (l < 8 || l > p + rsz - q) break;
                    if (tag == 0x927C && tiff_tag_at(d, q + 8, 0x4001, &type, &cnt, &val) && type == 3 && cnt >= 800)
                    {
                        uint8_t w[16];
                        unsigned cd = q + 8 + val;
                        if (read_at(d, cd, w, 2) && u16le(w) == 17)
                        {
                            if (read_at(d, cd + 2 * 71, w, 8))
                            {
                                int r1 = u16le(w), g1 = u16le(w + 2), g2 = u16le(w + 4), b1 = u16le(w + 6);
                                if (g1 == g2 && g1 >= 512 && g1 <= 4096 && r1 >= g1 / 4 && r1 <= g1 * 8 && b1 >= g1 / 4 && b1 <= g1 * 8)
                                {
                                    d->wb[0] = r1; d->wb[1] = g1; d->wb[2] = b1;
                                }
                            }
                            if (read_at(d, cd + 2 * 329, w, 8))
                            {
                                int bl = (u16le(w) + u16le(w + 2) + u16le(w + 4) + u16le(w + 6) + 2) / 4;
                                if (bl > 64 && bl < 4096) d->black_fixed = (float) bl;
                            }
                            if (read_at(d, cd + 2 * 796, w, 2) && u16le(w) >= 8192 && u16le(w) <= 16383) d->white = u16le(w);
                        }
                    }
                    q += l;
                }
            }
            p += rsz;
        }
    }
    const char *err = 0;
    int w = 0, hh = 0;
    /* a Small print (no bigger one asked for) takes the small raw, where there is one and the sensor's
     * picture area is known (its grain is scaled by that, as from the full raw) */
    d->small = 0; d->col0 = 0; d->src_w = 0;
    if (d->want_big == FOS_SIZE_S && d->sm_trak && d->crop_l >= 0 && d->crop_w >= 64 && d->crop_h >= 64 && fos_port_small_raw())
    {
        d->crx = fos_crx_open(d->sm_cmp1, d->sm_cmp1_len, d->sm_off, d->sm_size, crx_rd, d, &w, &hh, &err);
        if (d->crx && w == 1624 && hh == 1080)
        {
            d->small = 1;
            d->gref_w = d->crop_w; d->gref_h = d->crop_h;
            /* the whole image is picture, no masked columns (the black is the frame's own, black_fixed); its
             * mosaic is G R / B G from the top left, so the picture starts a column in, on red, and is as wide
             * as the even number of columns left */
            d->src_w = w; d->col0 = 1;
            d->wide = w - 2; d->high = hh; d->clrs = 1; d->bits = fos_crx_bits(d->crx);
            d->crop_l = 0; d->crop_t = 0; d->crop_w = w - 2; d->crop_h = hh;
            d->ob_l = d->ob_r = 0;
            d->crx_buf = fos_crx_bufsize(d->crx);
            d->slices[0] = 0;
            return 1;
        }
        if (d->crx) fos_crx_close(d->crx);
        d->crx = 0; err = 0;
    }
    d->crx = fos_crx_open(best_cmp1, best_len, best_off, best_size, crx_rd, d, &w, &hh, &err);
    if (!d->crx) return fail(d, err ? err : "can't read this CR3");
    d->wide = w; d->high = hh; d->clrs = 1; d->bits = fos_crx_bits(d->crx);
    d->crx_buf = fos_crx_bufsize(d->crx);
    d->slices[0] = 0;
    return 1;
}

/* the decoder reads the file through this */
static int crx_rd(void *ctx, unsigned off, void *buf, int n)
{
    struct fos_dev *d = ctx;
    int t = fos_port_ms();
    int ok = read_at(d, off, buf, n);
    d->crx_reads++;
    d->crx_read_ms += fos_port_ms() - t;
    return ok ? n : 0;
}

/* a Huffman table from its counts (the codes of each length) and its values
 * (a difference's size in bits); 0 for a table no encoder writes, as a
 * damaged file can hold */
static int build_huff(struct huff *h, const uint8_t *counts, const uint8_t *vals, int nvals)
{
    memset(h, 0, sizeof(*h));
    /* no codes at all, more values than vals[] holds, or a size no difference has */
    if (nvals < 1 || nvals > 256) return 0;
    for (int i = 0; i < nvals; i++)
        if (vals[i] > 16) return 0;
    memcpy(h->vals, vals, nvals);
    int code = 0, k = 0;
    for (int len = 1; len <= 16; len++)
    {
        /* or more codes of a length than its bits can make after the shorter
         * ones': a short one's lookups would be written past fast[] */
        if (code + counts[len - 1] > 1 << len) return 0;
        h->valptr[len] = k;
        h->mincode[len] = code;
        for (int i = 0; i < counts[len - 1]; i++, k++, code++)
            if (len <= FAST_BITS)
            {
                int shift = FAST_BITS - len;
                for (int j = 0; j < 1 << shift; j++)
                    h->fast[(code << shift) | j] = (uint16_t) (len << 8 | vals[k]);
            }
        h->maxcode[len] = counts[len - 1] ? code - 1 : -1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7fffffff;
    /* the common short code and difference in one lookup */
    for (int i = 0; i < 1 << DIFF_BITS; i++)
    {
        int e = h->fast[i >> (DIFF_BITS - FAST_BITS)], len = e >> 8, s = e & 0xFF;
        if (!e || s == 16 || len + s > DIFF_BITS) continue;
        int diff = 0;
        if (s)
        {
            diff = (i >> (DIFF_BITS - len - s)) & ((1 << s) - 1);
            if (!(diff >> (s - 1))) diff -= (1 << s) - 1;
        }
        h->fastd[i] = (int16_t) (diff * 16 + len + s);
    }
    return 1;
}

/* the lossless JPEG's header, up to the scan */
static int parse_ljpeg_in(struct fos_dev *d, uint8_t *hdr, int size);

static int parse_ljpeg(struct fos_dev *d)
{
    const int HDR = 2048;
    uint8_t *hdr = fos_port_alloc(HDR);         /* not on the film OS task's small stack */
    if (!hdr) return fail_mem(d, HDR);
    int r = parse_ljpeg_in(d, hdr, HDR);
    fos_port_free(hdr);
    return r;
}

static int parse_ljpeg_in(struct fos_dev *d, uint8_t *hdr, int size)
{
    int n = d->file_end - d->file_pos < size ? d->file_end - d->file_pos : size;
    if (n < 64 || !read_at(d, d->file_pos, hdr, n)) return fail(d, /* i18n: xs */ N_("can't read the RAW"));
    if (hdr[0] != 0xFF || hdr[1] != 0xD8) return fail(d, "the RAW is not a lossless JPEG");
    int p = 2, have_sof = 0, ntab = 0, defined = 0;
    while (p + 4 <= n)
    {
        if (hdr[p] != 0xFF) return fail(d, "broken RAW header");
        int tag = hdr[p + 1], len = hdr[p + 2] << 8 | hdr[p + 3];
        if (len < 2) return fail(d, "broken RAW header");
        if (p + 2 + len > n) return fail(d, "RAW header too long");
        /* the segment (its length counts its own two bytes): a damaged
         * file's can be too short for what it says it holds, so nothing
         * past its end is read */
        const uint8_t *s = hdr + p + 4, *end = hdr + p + 2 + len;
        if (tag == 0xC3)
        {
            if (len < 10) return fail(d, "broken RAW header");     /* up to the first component's sampling, s[7] */
            d->bits = s[0];
            d->high = s[1] << 8 | s[2];
            d->wide = s[3] << 8 | s[4];
            d->clrs = s[5];
            if (((s[7] >> 4) * (s[7] & 15) - 1) & 3) return fail(d, /* i18n: xs */ N_("sRAW / mRAW: shoot full RAW"));
            have_sof = 1;
        }
        else if (tag == 0xC4)
        {
            /* tables: each its number, 16 counts and the values they count */
            for (const uint8_t *q = s; q < end;)
            {
                if (end - q < 17) return fail(d, "bad Huffman table");
                int id = *q++;
                if (id & ~3) return fail(d, "unexpected Huffman table");
                int total = 0;
                for (int i = 0; i < 16; i++) total += q[i];
                if (end - q < 16 + total || !build_huff(&d->tables[id], q, q + 16, total))
                    return fail(d, "bad Huffman table");
                defined |= 1 << id;
                if (id + 1 > ntab) ntab = id + 1;
                q += 16 + total;
            }
        }
        else if (tag == 0xDD)
        {
            if (len < 4) return fail(d, "broken RAW header");
            if (s[0] | s[1]) return fail(d, "unsupported RAW: restart markers");
        }
        else if (tag == 0xDA)
        {
            /* the components, 2 bytes each, between their number and 3 more */
            if (len < 6 || len < 6 + 2 * s[0]) return fail(d, "broken RAW header");
            d->psv = s[1 + s[0] * 2];
            d->bits -= s[3 + s[0] * 2] & 15;
            d->file_pos += p + 2 + len;
            if (!have_sof || !ntab) return fail(d, "RAW header incomplete");
            if (d->clrs < 1 || d->clrs > 4 || d->bits < 8 || d->bits > 16) return fail(d, "unsupported RAW layout");
            if (d->psv != 1) return fail(d, "unsupported RAW predictor");
            /* Component c takes table c, or the last one when there are
             * fewer. Where the file skips a number (tables 0 and 2, not 1)
             * LibRaw gives it the table below; here it fails, as damage. */
            for (int c = 0; c < 4; c++)
            {
                int t = c < ntab ? c : ntab - 1;
                if (c < d->clrs && !(defined >> t & 1)) return fail(d, "bad Huffman table");
                d->huff[c] = &d->tables[t];
            }
            /* the same table twice (the EOS M's): one copy, half the cache */
            for (int c = 1; c < 4; c++)
                if (d->huff[c] != d->huff[0] && !memcmp(d->huff[c], d->huff[0], sizeof(struct huff))) d->huff[c] = d->huff[0];
            return 1;
        }
        p += 2 + len;
    }
    return fail(d, "RAW header not found");
}

/* the next chunk of the file after the keep bytes not yet used (at bp);
 * past the end, zeros. The JPEG's byte stuffing stays in: the bit reader
 * takes it out as it goes, rather than in a pass of its own. Returns the
 * buffer's length. */
static int refill(struct fos_dev *d, const uint8_t *bp, int keep)
{
    memmove(d->buf, bp, keep);
    int n = d->file_end - d->file_pos;
    if (n > CHUNK) n = CHUNK;
    /* the card is asked to move only when the file is not already there: the RAW is read end to end,
     * so the seek before every chunk was one it did not need.  On the EOS M these reads ran at 1.7 MB
     * a second against 4.8 for a print read straight through (FILMROLL.LOG, 2026-12-19); the seek is
     * the suspect, not yet measured apart */
    int want = n;
    if (n > 0 && (d->file_pos == d->file_at || fos_port_seek(d->f, d->file_pos) >= 0)
        && (n = fos_port_read(d->f, d->buf + keep, n)) > 0)
    {
        d->file_pos += n;
        d->file_at = n == want ? d->file_pos : -1;
    }
    else
    {
        d->file_pos = d->file_end;
        n = 8;
        memset(d->buf + keep, 0, 8);
    }
    return keep + n;
}

static void big_free(struct fos_dev *d);
static int big_setup(struct fos_dev *d, int size);

/* ---- the print's geometry: which raw rows and columns land where */

static int setup_maps(struct fos_dev *d)
{
    d->raw_w = d->wide * d->clrs;
    d->raw_h = d->high;
    if (!(d->clrs & 1) && d->raw_w > 4 * d->raw_h)
    {
        /* some cameras store the sensor as a frame twice as wide and half
         * as high (as dcraw and LibRaw read it): the samples run the same */
        d->raw_w /= 2;
        d->raw_h *= 2;
    }
    /* No sensor is smaller, or bigger (the 5DS's is 8896 x 5920): a damaged
     * header's size can be anything, the maps below keep columns and rows in
     * 16 bits, and a frame of more samples than any sensor's would only keep
     * the camera decoding for minutes (the sides first: the product fits) */
    if (d->raw_w < 64 || d->raw_h < 64 || d->raw_w > RAW_MAX || d->raw_h > RAW_MAX || d->raw_w * d->raw_h > RAW_AREA)
        return fail(d, "unsupported RAW size");
    /* the slices as wide as the frame (a slice no wider than it first, so
     * the sum can't overflow); and none of no width, which the decoder
     * would go round forever */
    if (d->slices[0] && (d->slices[1] > d->raw_w || d->slices[0] * d->slices[1] + d->slices[2] != d->raw_w))
        return fail(d, "RAW slices don't add up");
    if (d->slices[0] && !d->slices[1]) return fail(d, "RAW slices of width 0");
    if (d->crop_l < 0 || d->crop_l + d->crop_w > d->raw_w || d->crop_t + d->crop_h > d->raw_h || d->crop_w < 64 || d->crop_h < 64)
    {
        /* no sensor info: the EOS M's picture area, scaled to this sensor */
        d->crop_l = d->raw_w * 84 / 5280; d->crop_t = d->raw_h * 64 / 3528;
        d->crop_w = d->raw_w - d->crop_l - d->raw_w * 12 / 5280;
        d->crop_h = d->raw_h - d->crop_t - d->raw_h * 8 / 3528;
        d->ob_l = 0; d->ob_r = d->crop_l - 12;
    }
    if (d->ob_r - d->ob_l < 16)
    {
        /* No black mask given (the EOS M gives none): the masked columns
         * left of the picture, well clear of it. The picture area Canon
         * names starts at 84, but light already reaches column 72. */
        d->ob_l = 0; d->ob_r = d->crop_l - 1;
    }
    if (d->ob_r > d->crop_l - 20) d->ob_r = d->crop_l - 20;
    if (!d->small) { d->gref_w = d->crop_w; d->gref_h = d->crop_h; }    /* the small raw's: parse_cr3 */
    d->rphase = row_phase(d->raw_w, d->raw_h);
    int portrait = d->orient == 6 || d->orient == 8;
    d->rows_axis_x = portrait;
    d->oh = FOS_PRINT_H;
    d->ow = portrait ? FOS_PRINT_H * FOS_PRINT_H / FOS_PRINT_W : FOS_PRINT_W;
    d->ox0 = (FOS_PRINT_W - d->ow) / 2;

    d->rowoff = fos_port_alloc(d->raw_h * 4);
    d->seg_of = fos_port_alloc(d->raw_w * 2);
    d->seg_x0 = fos_port_alloc((FOS_PRINT_W + 1) * 2);
    d->seg_off = fos_port_alloc(FOS_PRINT_W * 4);
    d->rowob = fos_port_alloc(d->raw_h);
    d->colob = fos_port_alloc(d->raw_w);
    d->ne_r = fos_port_alloc(FOS_PRINT_W * 2 * 2);
    d->ne_c = fos_port_alloc(FOS_PRINT_W * 2 * 2);
    if (!d->rowoff || !d->seg_of || !d->seg_x0 || !d->seg_off || !d->rowob || !d->colob || !d->ne_r || !d->ne_c)
        return fail_mem(d, d->raw_w * 10 + d->raw_h * 5);
    d->no_r = d->ne_r + FOS_PRINT_W;
    d->no_c = d->ne_c + FOS_PRINT_W;
    memset(d->ne_r, 0, FOS_PRINT_W * 4);
    memset(d->ne_c, 0, FOS_PRINT_W * 4);

    /* raw rows: across the picture's height (landscape) or width (portrait) */
    int rlen = portrait ? d->ow : d->oh, clen = portrait ? d->oh : d->ow;
    int rflip = d->orient == 6 || d->orient == 3, cflip = d->orient == 8 || d->orient == 3;
    const int32_t OUT = -1;
    for (int y = 0; y < d->raw_h; y++)
    {
        int a = y - d->crop_t;
        d->rowob[y] = a >= 0 && a < d->crop_h;
        if (a < 0 || a >= d->crop_h) { d->rowoff[y] = OUT; continue; }
        int o = (int) ((long) a * rlen / d->crop_h);
        if (rflip) o = rlen - 1 - o;
        if ((y ^ d->rphase) & 1) d->no_r[o]++; else d->ne_r[o]++;
        d->rowoff[y] = 3 * (portrait ? d->ox0 + o : o * FOS_PRINT_W);
    }
    /* raw columns: segment k of them (in raw order) makes print line o */
    for (int k = 0; k <= clen; k++) d->seg_x0[k] = (uint16_t) d->crop_w;
    for (int x = 0; x < d->raw_w; x++)
    {
        int a = x - d->crop_l;
        d->colob[x] = x >= d->ob_l + 4 && x <= d->ob_r - 4;
        d->seg_of[x] = 0;
        if (a < 0 || a >= d->crop_w) continue;
        int k = (int) ((long) a * clen / d->crop_w);
        if (d->seg_x0[k] > a) d->seg_x0[k] = (uint16_t) a;
        d->seg_of[x] = (uint16_t) k;
        int o = cflip ? clen - 1 - k : k;
        if (x & 1) d->no_c[o]++; else d->ne_c[o]++;
        d->seg_off[k] = 3 * (portrait ? o * FOS_PRINT_W : d->ox0 + o);
    }
    for (int k = 0; k <= clen; k++) d->seg_x0[k] = (uint16_t) (d->seg_x0[k] + d->crop_l);
    if (d->small)
    {
        /* the small raw is demosaiced as it is binned (small_bin): every sample gives its print pixel all
         * three colours, red and blue x4 and green x8, so each line's even and odd counts are made twice
         * the samples it takes (expose_cam's means: red 4 n, green 8 n, blue 4 n of n samples) */
        for (int o = 0; o < FOS_PRINT_W; o++)
        {
            d->ne_r[o] = d->no_r[o] = (uint16_t) (2 * (d->ne_r[o] + d->no_r[o]));
            d->ne_c[o] = d->no_c[o] = (uint16_t) (2 * (d->ne_c[o] + d->no_c[o]));
        }
    }
    /* the segments' shapes, the same on every row, for sum_row: when the
     * samples fit word halves four times and every segment has two */
    if (d->bits <= 14 && d->crop_w >= 2 * clen && d->crop_w <= 32 * clen)
    {
        d->seg_desc = fos_port_alloc(4 * clen);
        d->desc_off = fos_port_alloc(4 * clen * 4);
        d->seg_piece = fos_port_alloc((clen + 1) * 4);
        if (!d->seg_desc || !d->desc_off || !d->seg_piece) return fail_mem(d, 24 * clen);
        int n = 0;
        for (int k = 0; k < clen; k++)
        {
            d->seg_piece[k] = n;
            int s0 = d->seg_x0[k], len = d->seg_x0[k + 1] - s0, odd = s0 & 1, pairs = (len - odd) >> 1;
            /* the even column after the pairs: worked out before odd is
             * cleared below, or a segment that starts on an odd column and
             * takes more than one piece (portrait) gets a column too many,
             * and the row's later pieces read one column off (on the camera,
             * words not on a word boundary: lines across the picture) */
            int tail = (len - odd) & 1;
            /* four pairs at most a piece; a longer segment (portrait) in more */
            do
            {
                int p = pairs < 4 ? pairs : 4;
                pairs -= p;
                d->seg_desc[n] = (uint8_t) (p | (!pairs && tail) << 6 | odd << 7);
                d->desc_off[n++] = d->seg_off[k];
                odd = 0;
            }
            while (pairs > 0);
        }
        d->seg_piece[clen] = n;
    }

    d->sums = fos_port_alloc(FOS_PRINT_W * FOS_PRINT_H * 3 * 4);
    if (!d->sums) return fail_mem(d, FOS_PRINT_W * FOS_PRINT_H * 3 * 4);
    memset(d->sums, 0, FOS_PRINT_W * FOS_PRINT_H * 3 * 4);
    /* the top half of the raw range in WBINS bins (8 raw values each at 14
     * bits); without the memory for it the frame clips at WHITE_LEVEL */
    d->wbase = 1 << (d->bits - 1);
    d->wshift = d->bits > 11 ? d->bits - 11 : 0;
    d->whist = fos_port_alloc(3 * WBINS * 4);
    if (d->whist) memset(d->whist, 0, 3 * WBINS * 4);
    /* the bigger print, the size asked for or the next one down that the
     * camera has the memory for; none of them, and the screen's print alone */
    for (int size = d->want_big; size > FOS_SIZE_S && !d->big; size--)
        if (!big_setup(d, size)) big_free(d);
    d->total = (long) d->raw_w * d->raw_h;
    d->sl = 0; d->sx = 0; d->sy = 0; d->sx0 = 0;
    d->sw = d->slices[0] ? d->slices[1] : d->raw_w;
    for (int c = 0; c < 4; c++) d->vpred[c] = 1 << (d->bits - 1);
    return 1;
}

/* ---- breadcrumbs (eosr.24): what the darkroom is about to do, and the memory left, in the log as
 * it goes, so a frame that takes the camera down names its step; the port says what memory is free */
__attribute__((weak)) void fos_port_memdesc(char *s, int n) { if (n > 0) s[0] = 0; }
void fos_port_yield(void);                  /* below: the camera's other tasks get their moment */

static void crumb(const struct fos_dev *d, const char *what)
{
    char mem[96], msg[200];
    fos_port_memdesc(mem, sizeof(mem));
    snprintf(msg, sizeof(msg), "dev: step: %s%s%s", what, mem[0] ? "; free " : "", mem);
    fos_port_log(msg);
}

/* bytes after each piece of the big print's sums, set to a pattern: changed, something wrote past it */
#define BIG_GUARD 64
static int big_guards(struct fos_dev *d, const char *when)
{
    int bad = 0, first = -1;
    for (int i = 0; i < BIG_BANDS; i++)
    {
        if (!d->bband[i]) continue;
        const uint8_t *g = (const uint8_t *) d->bband[i] + d->bband_bytes[i];
        for (int k = 0; k < BIG_GUARD; k++)
            if (g[k] != 0xA5) { bad++; if (first < 0) first = i; break; }
    }
    char msg[160];
    snprintf(msg, sizeof(msg), "dev: guard check %s: %d of the pieces written past%s", when, bad,
             bad ? "" : " (none)");
    if (bad) snprintf(msg + strlen(msg), sizeof(msg) - strlen(msg), ", the first piece %d", first);
    fos_port_log(msg);
    d->bguard_bad = bad;
    return bad;
}

/* ---- the bigger print's geometry */

static void big_free(struct fos_dev *d)
{
    for (int i = 0; i < BIG_BANDS; i++) { fos_port_free(d->bband[i]); d->bband[i] = 0; }
    fos_port_free(d->barena);
    d->barena = 0;
    d->brow = 0;
    d->big = 0;
}

/* FOS_SIZE_L: the sensor's pixels two by two (one of red, two of green,
 * one of blue to a print pixel: nothing to interpolate); _M: three by
 * three. 1 when its memory is there. */
/* the sensor's pixels per print pixel each way at a size */
#ifdef FOS_FULL
/* FOS_SIZE_F (a computer's build only): every sensor pixel, its two missing colours demosaiced */
static int big_bin(int size) { return size == FOS_SIZE_F ? 1 : size == FOS_SIZE_L ? 2 : 3; }
#else
static int big_bin(int size) { return size == FOS_SIZE_L ? 2 : 3; }
#endif

/* the width of the big print the sensor's pixels f by f come to, in the print's own orientation:
 * what the grain's strength is measured against, so the two are read from one expression (#188) */
static int big_print_w(int crop_w, int crop_h, int portrait, int f)
{
    return (portrait ? crop_h : crop_w) / f;
}

static int big_setup(struct fos_dev *d, int size)
{
    const int f = big_bin(size);
    const int pw = d->crop_w / f, ph = d->crop_h / f;       /* the picture, as the sensor lies */
    const int portrait = d->rows_axis_x;
    const int bw = big_print_w(d->crop_w, d->crop_h, portrait, f), bh = portrait ? pw : ph;
    char msg[160];
    if (bw <= FOS_PRINT_W && bh <= FOS_PRINT_H) return 0;   /* no bigger than the screen's print */
    /* green takes up to (f * f + 1) / 2 samples of 14 bits: shifted to fit 16 */
    int sh = 0;
    while ((((f * f + 1) / 2) * ((1 << d->bits) - 1)) >> sh > 65535) sh++;
    /* The sums in pieces of a megabyte at most: Magic Lantern gives those
     * straight from the camera's picture memory, where for a bigger block
     * it first takes all of that memory to see what is there. */
    int per = (FOS_BIG_PIECE - 64) / (bw * 6);              /* rows in a piece */
    if (per < 1) per = 1;
    int nb = (bh + per - 1) / per;
    if (nb > BIG_BANDS) return 0;
    int line = bw > bh ? bw : bh;
    /* everything else it needs in one block (word-sized things first), so
     * the camera's small heaps, which Canon lives on too, aren't asked */
    const int n_row = bh * (int) sizeof(uint16_t *), n_32 = bw * 3 * 4, n_err = (bw + 2) * 3 * 2 * 2;
    const int n_cmap = (d->raw_w * 2 + 3) & ~3, n_rmap = (d->raw_h * 2 + 3) & ~3, n_cnt = line * 2 * 4;
    const int n_cam = bw * 3 * 2 * 2, n_vig = ((bw + bh) * 2 + 3) & ~3;
    const int n_rgb = (BIG_ROWS * bw * 3 + 3) & ~3, n_idx = (BIG_ROWS * bw + 3) & ~3, n_g = bw * 2;
    const int total = n_row + n_32 + n_err + n_cmap + n_rmap + n_cnt + n_cam + n_vig + n_rgb + n_idx + n_g;
    uint8_t *a = d->barena = fos_port_alloc(total);
    int ok = a != 0;
    if (ok)
    {
        d->brow = (uint16_t **) a; a += n_row;
        d->b32 = (uint32_t *) a; a += n_32;
        d->berr = (int16_t *) a; a += n_err;
        d->bcmap = (uint16_t *) a; a += n_cmap;
        d->brmap = (uint16_t *) a; a += n_rmap;
        d->bne_r = (uint16_t *) a; a += n_cnt;
        d->bcam = (uint16_t *) a; a += n_cam;
        d->bvig_x = (int16_t *) a; a += n_vig;
        d->brgb = a; a += n_rgb;
        d->bidx = a; a += n_idx;
        d->bgx = a;
    }
    for (int i = 0; ok && i < nb; i++)
    {
        int rows = i == nb - 1 ? bh - i * per : per;
        d->bband[i] = fos_port_alloc(rows * bw * 6 + BIG_GUARD);
        if (!d->bband[i]) { ok = 0; break; }
        d->bband_bytes[i] = rows * bw * 6;
        memset(d->bband[i], 0, rows * bw * 6);
        memset((uint8_t *) d->bband[i] + rows * bw * 6, 0xA5, BIG_GUARD);
        for (int r = 0; r < rows; r++) d->brow[i * per + r] = d->bband[i] + r * bw * 3;
    }
    /* and room left for what the screen's print still has to take once the
     * RAW is read (its RGB, the palette's tables): a megabyte and a half,
     * tried now, so the frame doesn't fail later for the sake of its size */
    if (ok)
    {
        void *spare = fos_port_alloc(FOS_PRINT_W * FOS_PRINT_H * 3 + (512 << 10));
        ok = spare != 0;
        fos_port_free(spare);
    }
    if (!ok)
    {
        snprintf(msg, sizeof(msg), "dev: no memory for a %d x %d print (%d KB in %d pieces, and %d KB), trying smaller", bw, bh,
                 bw * bh * 6 / 1024, nb, total / 1024);
        fos_port_log(msg);
        return 0;
    }
    d->bno_r = d->bne_r + line; d->bne_c = d->bno_r + line; d->bno_c = d->bne_c + line;
    memset(d->bne_r, 0, line * 2 * 4);
    d->blin = d->bcam + bw * 3;
    d->bvig_y = d->bvig_x + bw;
    d->bfx = d->bgx + bw;
    memset(d->berr, 0, (bw + 2) * 3 * 2 * 2);

    /* as setup_maps: raw rows across the picture's height (landscape) or width (portrait) */
    const int rflip = d->orient == 6 || d->orient == 3, cflip = d->orient == 8 || d->orient == 3;
    for (int y = 0; y < d->raw_h; y++)
    {
        int a = y - d->crop_t;
        d->brmap[y] = 0xFFFF;
        if (a < 0 || a >= ph * f) continue;
        int o = a / f;
        if (rflip) o = ph - 1 - o;
        if ((y ^ d->rphase) & 1) d->bno_r[o]++; else d->bne_r[o]++;
        d->brmap[y] = (uint16_t) o;
    }
    for (int x = 0; x < d->raw_w; x++)
    {
        int a = x - d->crop_l;
        d->bcmap[x] = 0xFFFF;
        if (a < 0 || a >= pw * f) continue;
        int k = a / f;
        if (cflip) k = pw - 1 - k;
        if (x & 1) d->bno_c[k]++; else d->bne_c[k]++;
        d->bcmap[x] = (uint16_t) k;
    }
    d->big = f; d->bshift = sh; d->bsize = size;
    d->bw = bw; d->bh = bh;
    d->bstraight = !portrait && !cflip;
    /* portrait: a raw row is a column of the print, one sample or two in each of its bh rows, so summed straight in
     * it touched a cache line in every row of the print for each raw row (on the R ~4x the landscape time, eosr.35:
     * ~13 s a Large frame against ~2.6). Instead a few print columns are summed in a band laid out by column (each
     * raw row runs along one of the band's columns in order, as a landscape row does along a print row), and the
     * band is added into the print a column group at a time (big_flush). Sums wrap at 16 bits either way, so the
     * print comes out the same. The band lives in the enlarging rows' memory (brgb, bidx), idle until then. */
    d->pband = 0; d->pband_n = 0; d->pband_o0 = -1;
    if (portrait)
    {
        int n = (n_rgb + n_idx) / (bh * 6);
        if (n > 16) n = 16;
        if (n >= 2)
        {
            d->pband = (uint16_t *) d->brgb;
            d->pband_n = n;
            memset(d->pband, 0, (size_t) n * bh * 6);
        }
    }
    snprintf(msg, sizeof(msg), "dev: a %d x %d print too (the sensor %d x %d to a pixel, %d KB in %d pieces)", bw, bh, f, f,
             bw * bh * 6 / 1024, nb);
    fos_port_log(msg);
    {
        uintptr_t lo = (uintptr_t) -1, hi = 0;
        for (int i = 0; i < nb; i++)
        {
            uintptr_t a0 = (uintptr_t) d->bband[i], a1 = a0 + d->bband_bytes[i];
            if (a0 < lo) lo = a0;
            if (a1 > hi) hi = a1;
        }
        snprintf(msg, sizeof(msg), "dev: big print pieces %lx..%lx, the last %d KB, tables %lx (%d KB)", (unsigned long) lo,
                 (unsigned long) hi, d->bband_bytes[nb - 1] / 1024, (unsigned long) (uintptr_t) d->barena, total / 1024);
        fos_port_log(msg);
    }
    crumb(d, "big print memory taken");
    return 1;
}

#ifdef FOS_FULL
/* FOS_SIZE_F: the big print's sums hold one sample a pixel, in its own colour's place (big_row at
 * one to one). The two colours each pixel lacks are filled in here, once the RAW is read, with
 * Malvar, He and Cutler's gradient-corrected linear demosaic (ICASSP 2004: 5 x 5 kernels, weights
 * below x 16), the frame's edges mirrored. Green goes in twice over, as the binned prints hold two
 * greens a pixel, and every count is made 1, so expose_cam's means (n0 1, n1 2, n2 1) stay as
 * they are for the other sizes. A sensor's grid stays a 2 x 2 one through the print's flips and
 * turns, so its colours are read off the print's first four pixels. */
static int big_cfa_raw(const uint16_t *map, int n, int v)
{
    for (int i = 0; i < n; i++)
        if (map[i] == v) return i;
    return 0;
}

static void big_demosaic(struct fos_dev *d)
{
    const int W = d->bw, H = d->bh, P = W + 4;
    if (W < 4 || H < 4) return;
    int t0 = fos_port_ms();
    int cfa[2][2];
    for (int py = 0; py < 2; py++)
        for (int px = 0; px < 2; px++)
        {
            int ry, rx;
            if (d->rows_axis_x) { ry = big_cfa_raw(d->brmap, d->raw_h, px); rx = big_cfa_raw(d->bcmap, d->raw_w, py); }
            else { ry = big_cfa_raw(d->brmap, d->raw_h, py); rx = big_cfa_raw(d->bcmap, d->raw_w, px); }
            cfa[py][px] = ((ry ^ d->rphase) & 1) + (rx & 1);
        }
    uint16_t *ring = fos_port_alloc(5 * P * 2);
    if (!ring) { fos_port_log("dev: no memory to demosaic the full print"); return; }
    /* row r's own samples into its ring row, two mirrored pixels at each end */
    #define DM_LOAD(r) do { uint16_t *q_ = ring + ((r) % 5) * P + 2; const uint16_t *s_ = d->brow[r]; \
        const int *c_ = cfa[(r) & 1]; for (int x_ = 0; x_ < W; x_++) q_[x_] = s_[3 * x_ + c_[x_ & 1]]; \
        q_[-1] = q_[1]; q_[-2] = q_[2]; q_[W] = q_[W - 2]; q_[W + 1] = q_[W - 3]; } while (0)
    #define DM_ROW(r) (ring + ((r) < 0 ? -(r) : (r) >= H ? 2 * (H - 1) - (r) : (r)) % 5 * P + 2)
    DM_LOAD(0); DM_LOAD(1);
    const int top = ((1 << d->bits) - 1) >> d->bshift;
    for (int y = 0; y < H; y++)
    {
        if (y + 2 < H) DM_LOAD(y + 2);
        const uint16_t *m2 = DM_ROW(y - 2), *m1 = DM_ROW(y - 1), *m0 = DM_ROW(y), *p1 = DM_ROW(y + 1), *p2 = DM_ROW(y + 2);
        uint16_t *o = d->brow[y];
        const int *c = cfa[y & 1];
        for (int x = 0; x < W; x++, o += 3)
        {
            const int own = c[x & 1], v = m0[x];
            const int orth1 = m0[x - 1] + m0[x + 1] + m1[x] + p1[x];
            const int orth2 = m0[x - 2] + m0[x + 2] + m2[x] + p2[x];
            const int diag = m1[x - 1] + m1[x + 1] + p1[x - 1] + p1[x + 1];
            int ch[3];
            ch[own] = v;
            if (own == 1)
            {
                /* green: the colour beside it along the row, and the one above and below */
                const int hc = c[(x + 1) & 1], vc = 2 - hc;
                const int h1 = m0[x - 1] + m0[x + 1], v1 = m1[x] + p1[x];
                const int h2 = m0[x - 2] + m0[x + 2], v2 = m2[x] + p2[x];
                ch[hc] = (10 * v + 8 * h1 - 2 * h2 - 2 * diag + v2 + 8) >> 4;
                ch[vc] = (10 * v + 8 * v1 - 2 * v2 - 2 * diag + h2 + 8) >> 4;
            }
            else
            {
                ch[1] = (8 * v + 4 * orth1 - 2 * orth2 + 8) >> 4;
                ch[2 - own] = (12 * v + 4 * diag - 3 * orth2 + 8) >> 4;
            }
            for (int k = 0; k < 3; k++) ch[k] = ch[k] < 0 ? 0 : ch[k] > top ? top : ch[k];
            o[0] = (uint16_t) ch[0];
            o[1] = (uint16_t) (2 * ch[1] > 65535 ? 65535 : 2 * ch[1]);
            o[2] = (uint16_t) ch[2];
        }
    }
    #undef DM_LOAD
    #undef DM_ROW
    fos_port_free(ring);
    const int line = W > H ? W : H;
    for (int i = 0; i < line; i++) d->bne_r[i] = d->bno_r[i] = d->bne_c[i] = d->bno_c[i] = 1;
    char msg[96];
    snprintf(msg, sizeof(msg), "dev: demosaiced %d x %d (grid %d%d%d%d) in %d ms", W, H, cfa[0][0], cfa[0][1], cfa[1][0],
             cfa[1][1], fos_port_ms() - t0);
    fos_port_log(msg);
}
#endif

/* ---- decoding */

/* a code longer than FAST_BITS, a bit at a time (vbits >= 16):
 * len << 8 | symbol, or 0 for a code that doesn't exist */
static int slow_symbol(const struct huff *h, uint32_t bitbuf, int vbits)
{
    int len = FAST_BITS;
    int code = (int) ((bitbuf >> (vbits - len)) & ((1 << len) - 1));
    while (len < 16 && code > h->maxcode[len])
    {
        len++;
        code = (int) ((bitbuf >> (vbits - len)) & ((1u << len) - 1));
    }
    if (code > h->maxcode[len]) return 0;
    return len << 8 | h->vals[h->valptr[len] + code - h->mincode[len]];
}

typedef uint32_t __attribute__((may_alias)) word;
#ifdef FOS_ARM_UNALIGNED
/* devtest -DFOS_ARM_UNALIGNED: a word load the way ARMv5 does one off its
 * boundary (the aligned word, rotated), to find reads the PC gets right by luck */
static uint32_t arm_load(const word *p)
{
    uintptr_t a = (uintptr_t) p;
    uint32_t v = *(const word *) (a & ~(uintptr_t) 3);
    int r = (int) (a & 3) * 8;
    return r ? v >> r | v << (32 - r) : v;
}
#define LOADW(q, i) arm_load((q) + (i))
#else
#define LOADW(q, i) ((q)[i])
#endif

/* a byte of w is 0xFF: a zero byte of ~w, (~w - 0x01010101) & w & 0x80808080,
 * and ~w - k is ~(w + k) */
#define FF_IN(w) ((w) & ~((w) + 0x01010101u))

/* the first 0xFF at or after p, or be: the bytes before it are taken
 * without looking at each, sixteen at a time here */
static __attribute__((noinline)) const uint8_t *next_ff(const uint8_t *p, const uint8_t *be)
{
    for (; p < be && ((uintptr_t) p & 3); p++)
        if (*p == 0xFF) return p;
    for (; be - p >= 16; p += 16)
    {
        const word *q = (const word *) p;
        if ((FF_IN(q[0]) | FF_IN(q[1]) | FF_IN(q[2]) | FF_IN(q[3])) & 0x80808080u) break;
    }
    while (p < be && *p != 0xFF) p++;
    return p;
}

/* The bit reader keeps its state in d between the decoder's calls, and in
 * registers in its loop, which hands it over to these for what is rare:
 * the buffer's end, the 0xFF bytes, codes longer than the one lookup. */

/* at least 25 bits, the careful way: a stuffed 0xFF 0x00 is one 0xFF; any
 * other marker ends the data, and zeros follow. Then where the next 0xFF
 * is: below safe, the next three bytes are data in the buffer and no 0xFF. */
static __attribute__((noinline)) void fill(struct fos_dev *d)
{
    uint32_t bitbuf = d->bitbuf;
    int vbits = d->vbits;
    const uint8_t *bp = d->bp, *be = d->be, *ff = d->ff;
    while (vbits <= 24)
    {
        if (be - bp < 2)
        {
            int len = refill(d, bp, (int) (be - bp));
            /* a single byte, the RAW's last: the zeros after it too, or a
             * 0xFF there has no next byte in the buffer to look at */
            if (len < 2) len = refill(d, d->buf, len);
            bp = d->buf; be = bp + len;
            ff = 0;
        }
        uint32_t c = *bp++;
        if (c == 0xFF)
        {
            if (!*bp) bp++;
            else { c = 0; bp = be; d->file_pos = d->file_end; }
        }
        bitbuf = bitbuf << 8 | c;
        vbits += 8;
    }
    d->bitbuf = bitbuf; d->vbits = vbits;
    d->bp = bp; d->be = be;
    if (!ff || bp > ff)
    {
        d->ff = next_ff(bp, be);
        d->safe = d->ff - 2;
    }
}

/* a difference the one lookup doesn't cover: the code, then its bits */
static __attribute__((noinline)) int slow_diff(struct fos_dev *d, const struct huff *h)
{
    fill(d);
    int e = h->fast[(d->bitbuf >> (d->vbits - FAST_BITS)) & ((1 << FAST_BITS) - 1)];
    if (!e) e = slow_symbol(h, d->bitbuf, d->vbits);
    d->vbits -= e >> 8;
    int s = e & 0xFF, diff = 0;
    if (s == 16) diff = -32768;
    else if (s)
    {
        if (d->vbits < s) fill(d);
        d->vbits -= s;
        diff = (int) ((d->bitbuf >> d->vbits) & ((1u << s) - 1));
        if (!(diff >> (s - 1))) diff -= (1 << s) - 1;
    }
    fill(d);
    return diff;
}

#define LOAD() (bitbuf = d->bitbuf, vbits = d->vbits, bp = d->bp, safe = d->safe)
#define SAVE() (d->bitbuf = bitbuf, d->vbits = vbits, d->bp = bp)

/* at least 24 bits: two short codes' worth */
#define FILL() \
    do \
    { \
        if (__builtin_expect(bp < safe, 1)) \
        { \
            if (vbits <= 16) { bitbuf = bitbuf << 16 | (uint32_t) bp[0] << 8 | bp[1]; bp += 2; vbits += 16; } \
            if (vbits <= 24) { bitbuf = bitbuf << 8 | *bp++; vbits += 8; } \
        } \
        else { SAVE(); fill(d); LOAD(); } \
    } while (0)

/* a difference from table h (its lookup t, read at the byte offset the
 * mask leaves); bitbuf must hold DIFF_BITS + 1:
 * the code and its bits in one lookup, as nearly always (99.8 % on the
 * EOS M's files) */
#define DIFF_OR(t, h, diff, also) \
    do \
    { \
        diff = *(const int16_t *) ((const uint8_t *) (t) + ((bitbuf >> (vbits - DIFF_BITS - 1)) & ((2 << DIFF_BITS) - 2))); \
        if (__builtin_expect(diff & 15, 1)) { vbits -= diff & 15; diff >>= 4; } \
        else { SAVE(); diff = slow_diff(d, h); LOAD(); also; } \
    } while (0)
#define DIFF(t, h, diff) DIFF_OR(t, h, diff, (void) 0)

/* n pairs of the two components (the EOS M's layout), each from the one
 * to its left: on its own, so all it works with stays in registers */
static __attribute__((noinline)) void pairs(struct fos_dev *d, uint16_t *out, int n)
{
    const struct huff *h0 = d->huff[0], *h1 = d->huff[1];
    const int16_t *t0 = h0->fastd, *t1 = h1->fastd;
    uint32_t bitbuf;
    int vbits;
    const uint8_t *bp, *safe;
    LOAD();
    int p0 = out[-2], p1 = out[-1], diff;
    uint16_t *stop = out + 2 * n;
    while (out < stop)
    {
        /* a pair takes three bytes at most: as many as safe leaves room
         * for, without looking (until a long code, which reads on) */
        int room = (int) (safe - bp) >> 2, left = (int) (stop - out) >> 1;
        if (room <= 0)
        {
            FILL();
            DIFF(t0, h0, diff); p0 += diff; out[0] = (uint16_t) p0;
            DIFF(t1, h1, diff); p1 += diff; out[1] = (uint16_t) p1;
            out += 2;
            continue;
        }
        uint16_t *block = out + 2 * (room < left ? room : left);
        for (; out < block; out += 2)
        {
            if (vbits <= 16) { bitbuf = bitbuf << 16 | (uint32_t) bp[0] << 8 | bp[1]; bp += 2; vbits += 16; }
            if (vbits <= 24) { bitbuf = bitbuf << 8 | *bp++; vbits += 8; }
            DIFF_OR(t0, h0, diff, block = out + 2); p0 += diff; out[0] = (uint16_t) p0;
            DIFF_OR(t1, h1, diff, block = out + 2); p1 += diff; out[1] = (uint16_t) p1;
        }
    }
    SAVE();
}

/* the next count samples of the lossless JPEG into out[0..count-1];
 * out[-clrs..-1] hold the ones before */
/* The per-sample work of decoding (unpack to decode) at -O2: the module is built -Os, and on the camera, where the
 * processor is ~25 times slower than a PC's, a frame spends most of its time here. */
#ifdef __ARM__
#pragma GCC push_options
#pragma GCC optimize("O2")
#endif
static __attribute__((noinline)) void unpack(struct fos_dev *d, uint16_t *out, int count)
{
    const int clrs = d->clrs, wide = d->wide;
    uint32_t bitbuf;
    int vbits;
    const uint8_t *bp, *safe;
    int comp = d->comp, jcol = d->jcol;
    uint16_t *end = out + count;
    while (out < end)
    {
        int diff;
        if (jcol && !comp && end - out >= clrs && (clrs == 2 || clrs == 4))
        {
            /* whole groups of the components, each from the one to its
             * left, kept in registers */
            int n = wide - jcol;
            if (n > (int) (end - out) / clrs) n = (int) (end - out) / clrs;
            jcol += n;
            if (jcol == wide) jcol = 0;
            if (clrs == 2)
            {
                pairs(d, out, n);
                out += 2 * n;
            }
            else
            {
                const struct huff *h0 = d->huff[0], *h1 = d->huff[1], *h2 = d->huff[2], *h3 = d->huff[3];
                uint16_t *stop = out + 4 * n;
                int p0 = out[-4], p1 = out[-3], p2 = out[-2], p3 = out[-1];
                LOAD();
                for (; out < stop; out += 4)
                {
                    FILL();
                    DIFF(h0->fastd, h0, diff); p0 += diff; out[0] = (uint16_t) p0;
                    DIFF(h1->fastd, h1, diff); p1 += diff; out[1] = (uint16_t) p1;
                    FILL();
                    DIFF(h2->fastd, h2, diff); p2 += diff; out[2] = (uint16_t) p2;
                    DIFF(h3->fastd, h3, diff); p3 += diff; out[3] = (uint16_t) p3;
                }
                SAVE();
            }
            continue;
        }
        /* one at a time: a row's first group (predicted from above), odd
         * layouts, the ends of the count */
        const struct huff *h = d->huff[comp];
        LOAD();
        FILL();
        DIFF(h->fastd, h, diff);
        SAVE();
        if (jcol) *out = (uint16_t) (out[-clrs] + diff);
        else *out = (uint16_t) (d->vpred[comp] += diff);
        out++;
        if (++comp == clrs)
        {
            comp = 0;
            if (++jcol == wide) jcol = 0;
        }
    }
    d->comp = comp; d->jcol = jcol;
}

/* a raw row's samples v..vend-1 into its print pixels: segment by segment
 * (next: where the next starts, at[] the sample of a column; off: where
 * the segment goes in row), its even and odd columns apart */
static __attribute__((noinline)) void sum_samples(const uint16_t *at, const uint16_t *v, const uint16_t *vend,
                                                  const uint16_t *next, const int32_t *off, uint32_t *row)
{
    while (v < vend)
    {
        const uint16_t *ve = at + *next++;
        if (ve > vend) ve = vend;
        uint32_t a = 0, b = 0;
        if ((v - at) & 1) b = *v++;
        for (; ve - v >= 2; v += 2) { a += v[0]; b += v[1]; }
        if (v < ve) a += *v++;
        uint32_t *p = row + *off++;
        p[0] += a;
        p[1] += b;
    }
}

/* a whole row of the picture the same way, in the pieces seg_desc gives
 * (n of them; off: where each goes in row), with the even columns 4-byte
 * aligned: a pair of samples as one word, and up to four pairs of 14 bits
 * summed in its halves */
static __attribute__((noinline)) void sum_row(const uint16_t *v, const uint8_t *desc, int n, const int32_t *off, uint32_t *row)
{
    for (const uint8_t *e = desc + n; desc < e; desc++, off++)
    {
        int k = *desc;
        uint32_t b = 0;
        if (k & 0x80) b = *v++;
        const word *q = (const word *) v;
        uint32_t w = 0;
        switch (k & 7)
        {
            case 4: w += LOADW(q, 3);   /* fall through */
            case 3: w += LOADW(q, 2);   /* fall through */
            case 2: w += LOADW(q, 1);   /* fall through */
            case 1: w += LOADW(q, 0);   /* fall through */
            default: break;
        }
        v += 2 * (k & 7);
        uint32_t a = w & 0xFFFF;
        if (k & 0x40) a += *v++;
        uint32_t *p = row + *off;
        p[0] += a;
        p[1] += b + (w >> 16);
    }
}

/* a portrait print's band (big_setup) added into the print's rows, and emptied: for each row of the print, the
 * band's few columns in one short run (where summing straight in took a cache line of every row for each raw row) */
static __attribute__((noinline)) void big_flush(struct fos_dev *d)
{
    if (!d->pband || d->pband_o0 < 0) return;
    const int bh = d->bh, o0 = d->pband_o0, step = bh * 3;
    int n = d->bw - o0;
    if (n > d->pband_n) n = d->pband_n;
    uint16_t **rows = d->brow;
    for (int k = 0; k < bh; k++)
    {
        uint16_t *p = rows[k] + 3 * o0, *q = d->pband + 3 * k;
        for (int j = 0; j < n; j++, p += 3, q += step)
        {
            p[0] = (uint16_t) (p[0] + q[0]); p[1] = (uint16_t) (p[1] + q[1]); p[2] = (uint16_t) (p[2] + q[2]);
            q[0] = q[1] = q[2] = 0;
        }
    }
    d->pband_o0 = -1;
}

/* The same samples into the big print: raw row sy's columns pa .. pb - 1
 * (at[x]: the sample of column x). One at a time: a print pixel takes only
 * two or three of them a row, so there are no runs to sum in registers,
 * and against decoding a sample this is little. */
static __attribute__((noinline)) void big_row(struct fos_dev *d, const uint16_t *at, int pa, int pb, int sy)
{
    const unsigned o = d->brmap[sy];
    if (o == 0xFFFF) return;
    const uint16_t *cm = d->bcmap;
    const int sh = d->bshift, rs = (sy ^ d->rphase) & 1;
    if (d->bstraight)
    {
        /* the picture as the sensor lies (most frames): its columns go along
         * the row in step, so the place is counted, not looked up */
        const int f = d->big, lo = d->crop_l, hi = lo + d->bw * f;
        const int x0 = pa > lo ? pa : lo, x1 = pb < hi ? pb : hi;
        if (x0 >= x1) return;
        const int k = (x0 - lo) / f;
        int r = x0 - lo - k * f, par = x0 & 1;
        uint16_t *p = d->brow[o] + rs + 3 * k;
        for (const uint16_t *v = at + x0, *ve = at + x1; v < ve; v++, par ^= 1)
        {
            p[par] = (uint16_t) (p[par] + (*v >> sh));
            if (++r == f) { r = 0; p += 3; }
        }
    }
    else if (!d->rows_axis_x)
    {
        uint16_t *row = d->brow[o] + rs;
        for (int x = pa; x < pb; x++)
        {
            const unsigned k = cm[x];
            if (k == 0xFFFF) continue;
            uint16_t *p = row + 3 * k + (x & 1);
            *p = (uint16_t) (*p + (at[x] >> sh));
        }
    }
    else
    {
        if (d->pband)
        {
            /* into the band (big_setup): its column o - pband_o0, laid out as a print row is */
            if (d->pband_o0 < 0 || (int) o < d->pband_o0 || (int) o - d->pband_o0 >= d->pband_n)
            {
                big_flush(d);
                d->pband_o0 = (int) o - (int) o % d->pband_n;
            }
            uint16_t *row = d->pband + (size_t) ((int) o - d->pband_o0) * d->bh * 3 + rs;
            for (int x = pa; x < pb; x++)
            {
                const unsigned k = cm[x];
                if (k == 0xFFFF) continue;
                uint16_t *p = row + 3 * k + (x & 1);
                *p = (uint16_t) (*p + (at[x] >> sh));
            }
            return;
        }
        uint16_t **rows = d->brow;
        const int base = 3 * (int) o + rs;
        for (int x = pa; x < pb; x++)
        {
            const unsigned k = cm[x];
            if (k == 0xFFFF) continue;
            uint16_t *p = rows[k] + base + (x & 1);
            *p = (uint16_t) (*p + (at[x] >> sh));
        }
    }
}

/* ---- where the frame clips
 *
 * WHITE_LEVEL is one number for a camera, and a Canon's samples stop at a
 * different raw value from one ISO to another (a 100D: 13583 at ISO 100,
 * about 15304 at ISO 400). Where it is too high, a blown pixel's green stops
 * short of white while red and blue, which the balance multiplies, are cut
 * off at it: pink highlights. Where it is too low, highlights are cut off
 * that the sensor still held. (#114, measured for #98.)
 *
 * WHITE_LEVEL stays the scale: metering puts a grey at the same raw value at
 * every ISO, so a frame is as bright as it was exposed whatever is in it.
 * What comes from the frame is where it clips: blown samples pile up within
 * a few raw values of each other, which nothing unclipped does (noise at
 * that level is a hundred times wider), so the brightest samples are counted
 * as they are decoded and the pile found. */

/* samples v..ve of a row into the counts of their colours, h0 the first one's */
static __attribute__((noinline)) void white_row(const uint16_t *v, const uint16_t *ve, uint32_t *h0, uint32_t *h1,
                                                int base, int shift)
{
    for (; v < ve; v++)
    {
        int k = *v - base;
        if (k >= 0 && (k >>= shift) < WBINS) h0[k]++;
        uint32_t *t = h0; h0 = h1; h1 = t;
    }
}

/* One colour's counts: the bin its blown samples pile up in, or -1; *top the
 * highest bin that isn't a stray sample or two, -1 if there is none. A pile
 * is the top four bins (32 raw values at 14 bits) holding WPILE samples or
 * more, and twice what the eight bins under them hold: a sky that is only
 * bright thins out towards its top, a blown one ends in a wall. */
#define WPILE 16
static int white_pile(const uint32_t *h, int *top)
{
    int t = WBINS - 1;
    while (t >= 0 && h[t] < 3) t--;
    *top = t;
    if (t < 0) return -1;
    uint32_t pile = 0, under = 0;
    for (int b = t; b > t - 4 && b >= 0; b--) pile += h[b];
    for (int b = t - 4; b > t - 12 && b >= 0; b--) under += h[b];
    if (pile < WPILE || pile < 2 * under) return -1;
    /* the middle of the pile: half its samples are at or above it */
    uint32_t acc = 0;
    int b = t;
    while (b > t - 3 && b > 0 && (acc += h[b]) * 2 < pile) b--;
    return b;
}

/* Where the frame clips, 4096 = WHITE_LEVEL. The lowest pile of the three
 * colours, so that a blown pixel has all three at the clip and is neutral.
 * With no pile nothing is blown: then WHITE_LEVEL, or the brightest samples
 * if they are above it, since they are plainly not clipped. */
static int white_clip(const struct fos_dev *d, float black)
{
    if (!d->whist) return 4096;
    int pile = -1, top = -1;
    for (int c = 0; c < 3; c++)
    {
        int t, p = white_pile(d->whist + WBINS * c, &t);
        if (p >= 0 && (pile < 0 || p < pile)) pile = p;
        if (t > top) top = t;
    }
    int bin = pile >= 0 ? pile : top + 1;           /* top + 1: above every sample of the top bin */
    if (bin < 0) return 4096;
    int clip = (int) (((float) (d->wbase + (bin << d->wshift)) - black) * 4096 / ((float) d->white - black) + 0.5f);
    if (pile < 0 && clip < 4096) clip = 4096;
    /* a frame can't clip far from where its camera does: beyond this the counts are not to be believed */
    return clip < 2048 || clip > 6144 ? 4096 : clip;
}

/* count samples to where they fall in the print, slice by slice, top to
 * bottom: a print pixel's run of samples along a raw row is summed in
 * registers, even and odd columns (two colours of the mosaic) apart, and
 * added once. The masked columns left of the picture give the black. */
static __attribute__((noinline)) void scatter(struct fos_dev *d, const uint16_t *src, int n)
{
    uint32_t *sums = d->sums;
    const uint16_t *seg_x0 = d->seg_x0, *seg_of = d->seg_of;
    const int32_t *seg_off = d->seg_off;
    const uint8_t *colob = d->colob;
    const int pic0 = d->crop_l, pic1 = d->crop_l + d->crop_w;
    const uint8_t *desc = d->seg_desc;
    int sx = d->sx, sy = d->sy, sw = d->sw, sx0 = d->sx0;
    const int rphase = d->rphase;
    int64_t black_sum = d->black_sum;
    long black_n = d->black_n;
    while (n > 0)
    {
        int run = sw - sx < n ? sw - sx : n;
        n -= run;
        const int ro = d->rowoff[sy];
#ifdef FOS_DEV_TEST
        for (int k = 0; k < run; k++) fos_dev_test_sample(sx0 + sx + k, sy, src[k]);
#endif
        if (ro >= 0)
        {
            const int x0 = sx0 + sx, x1 = x0 + run;
            const int pa = x0 > pic0 ? x0 : pic0, pb = x1 < pic1 ? x1 : pic1;
            for (int x = x0; x < x1 && x < pa; x++)
                if (colob[x]) { black_sum += src[x - x0]; black_n++; }
            if (pa < pb)
            {
                /* sample of raw column x at at[x]; RG rows then GB rows
                 * (row_phase), the even columns' colour then the odd ones' */
                const uint16_t *at = src - x0;
                if (d->big) big_row(d, at, pa, pb, sy);
                /* two rows in sixteen, one of each kind: enough to find where the frame clips */
                if ((sy & 15) < 2 && d->whist)
                    white_row(at + pa, at + pb, d->whist + WBINS * (((sy ^ rphase) & 1) + (pa & 1)),
                              d->whist + WBINS * (((sy ^ rphase) & 1) + (~pa & 1)), d->wbase, d->wshift);
                uint32_t *row = sums + ro + ((sy ^ rphase) & 1);
                /* the segments it touches, and those it has whole (a row
                 * of the picture is in two of Canon's slices) */
                int k0 = seg_of[pa], k1 = seg_of[pb - 1] + 1;
                int w0 = seg_x0[k0] < pa ? k0 + 1 : k0, w1 = seg_x0[k1] > pb ? k1 - 1 : k1;
                if (!desc || ((uintptr_t) at & 3) || w0 >= w1)
                    sum_samples(at, at + pa, at + pb, seg_x0 + k0 + 1, seg_off + k0, row);
                else
                {
                    if (w0 > k0) sum_samples(at, at + pa, at + seg_x0[w0], seg_x0 + k0 + 1, seg_off + k0, row);
                    const int i0 = d->seg_piece[w0];
                    sum_row(at + seg_x0[w0], desc + i0, d->seg_piece[w1] - i0, d->desc_off + i0, row);
                    if (w1 < k1) sum_samples(at, at + seg_x0[w1], at + pb, seg_x0 + w1 + 1, seg_off + w1, row);
                }
            }
        }
        src += run;
        sx += run;
        if (sx == sw)
        {
            sx = 0;
            if (++sy == d->raw_h)
            {
                sy = 0;
                sx0 += sw;
                d->sl++;
                sw = d->sl < d->slices[0] ? d->slices[1] : d->slices[2];
            }
        }
    }
    d->sx = sx; d->sy = sy; d->sw = sw; d->sx0 = sx0;
    d->black_sum = black_sum; d->black_n = black_n;
}

/* Canon's lossless JPEG decoder, where a port has one (M-Film Core's EOS M, a test; fos_dev_hwdec).
 * The darkroom tries it on the first two frames it develops after the camera
 * starts (14 bits, then 16), compares what it wrote with this decode one sample in sixteen, and logs
 * the answer; the print is made from this decode all the same. */
static const struct fos_hwdec *hwdec;   /* none, unless the port says it has one */
void fos_dev_hwdec(const struct fos_hwdec *h) { hwdec = h; }

static int hw_tries;                    /* frames it was tried on since the camera started */

static void hw_try(struct fos_dev *d)
{
    if (!hwdec || hw_tries >= 2) return;
    int bpp = hw_tries++ ? 16 : 14;
    if (hwdec->decode(d->cr2, d->strip_off, d->strip_end - d->strip_off, d->raw_w, d->raw_h, bpp,
                       &d->hw_read_ms, &d->hw_dec_ms) == 0)
        d->hw_bpp = bpp;
}

/* the picture's own place of sample j of the JPEG: Canon's slices, each the full height, side by side */
static long hw_raster(const struct fos_dev *d, long j)
{
    if (!d->slices[0]) return j;
    long a = (long) d->slices[1] * d->raw_h;
    int x0, sw;
    if (j < a * d->slices[0]) { int s = (int) (j / a); x0 = s * d->slices[1]; sw = d->slices[1]; j -= a * s; }
    else { x0 = d->slices[0] * d->slices[1]; sw = d->slices[2]; j -= a * d->slices[0]; }
    return (j / sw) * d->raw_w + x0 + j % sw;
}

static __attribute__((noinline)) void hw_check(struct fos_dev *d, const uint16_t *s, int k)
{
    for (long j = (d->done + 15) & ~15L; j < d->done + k; j += 16)
    {
        int sw = s[j - d->done];
        int l = hwdec->px((int) j), r = hwdec->px((int) hw_raster(d, j));
        if (d->hw_n < 4) { d->hw_sw[d->hw_n] = sw; d->hw_l[d->hw_n] = l; d->hw_r[d->hw_n] = r; }
        d->hw_n++;
        d->hw_lin += l == sw; d->hw_lin2 += l == sw << 2;
        d->hw_ras += r == sw; d->hw_ras2 += r == sw << 2;
    }
}

static void hw_end(struct fos_dev *d)
{
    if (!d->hw_bpp) return;
    char msg[300];
    snprintf(msg, sizeof(msg), "dev: Canon's decoder at %d bits: read %d ms, decode %d ms; of %ld samples the same: "
             "%ld in its order, %ld x4, %ld in the picture's, %ld x4 (ours %d %d %d %d; its %d %d %d %d; picture's %d %d %d %d)",
             d->hw_bpp, d->hw_read_ms, d->hw_dec_ms, d->hw_n, d->hw_lin, d->hw_lin2, d->hw_ras, d->hw_ras2,
             d->hw_sw[0], d->hw_sw[1], d->hw_sw[2], d->hw_sw[3], d->hw_l[0], d->hw_l[1], d->hw_l[2], d->hw_l[3],
             d->hw_r[0], d->hw_r[1], d->hw_r[2], d->hw_r[3]);
    fos_port_log(msg);
    hwdec->release();
    d->hw_bpp = 0;
}

/* Canon's CRX decoder for a CR3's small raw (fos_dev_crxhw), and whether the small raw may be used */
static const struct fos_crxhw *crxhw;
void fos_dev_crxhw(const struct fos_crxhw *h) { crxhw = h; }

__attribute__((weak)) int fos_port_small_raw(void)
{
#ifdef CONFIG_MAGICLANTERN            /* a camera's build: its port says (the R: NOSMALL.TXT) */
    return 1;
#else
    const char *e = getenv("FOS_SMALLRAW");
    return !e || atoi(e) != 0;
#endif
}

void fos_dev_unpack14(const uint8_t *s, uint16_t *out, int n)
{
    int i = 0;
    for (; i + 4 <= n; i += 4, s += 7)
    {
        out[i]     = (uint16_t) (s[0] | (s[1] & 0x3F) << 8);
        out[i + 1] = (uint16_t) (s[1] >> 6 | s[2] << 2 | (s[3] & 0x0F) << 10);
        out[i + 2] = (uint16_t) (s[3] >> 4 | s[4] << 4 | (s[5] & 0x03) << 12);
        out[i + 3] = (uint16_t) (s[5] >> 2 | s[6] << 6);
    }
    for (int b = 0; i < n; i++, b += 14)
    {
        unsigned v = 0;
        for (int k = 0; k < 14; k++) v |= (unsigned) (s[(b + k) >> 3] >> ((b + k) & 7) & 1) << k;
        out[i] = (uint16_t) v;
    }
}

/* the small raw's rows from Canon's decoder, where the port has it: tried once a frame, the darkroom's own
 * decoder (already open) doing the work if it says no */
static void small_hw(struct fos_dev *d)
{
    char msg[256], why[64];
    const char *name = strrchr(d->cr2, '/');
    name = name ? name + 1 : d->cr2;
    why[0] = 0;
    if (crxhw)
    {
        int t0 = fos_port_ms();
        int rc = crxhw->decode(d->f, d->sm_off, d->sm_size, d->sm_cmp1, d->sm_cmp1_len, d->src_w, d->high,
                               &d->sm_read_ms, &d->sm_dec_us, why, sizeof(why));
        d->file_at = -1;                        /* it read the file: our next read seeks */
        if (rc == 0)
        {
            d->small = 2;
            d->sm_held = 1;
            snprintf(msg, sizeof(msg), "dev: %s: Small print from the small raw (trak%d, %d x %d, %d KB): Canon's decoder, "
                     "read %d ms, decode %d us, %d ms in all", name, d->sm_trak - 1, d->src_w, d->high, (int) (d->sm_size / 1024),
                     d->sm_read_ms, d->sm_dec_us, fos_port_ms() - t0);
            fos_port_log(msg);
            return;
        }
        why[sizeof(why) - 1] = 0;
    }
    snprintf(msg, sizeof(msg), "dev: %s: Small print from the small raw (trak%d, %d x %d, %d KB): M-Film's decoder%s%s%s",
             name, d->sm_trak - 1, d->src_w, d->high, (int) (d->sm_size / 1024), crxhw ? " (Canon's said no: " : "",
             crxhw ? why : "", crxhw ? ")" : "");
    fos_port_log(msg);
}

/* The full raw's rows from Canon's decoder (eosr.35), for a Medium, Large or Full print: tried once a frame,
 * before setup_maps takes the big print's memory, so the port's room for the track's sample (~33 MB on the
 * R, given back as soon as it is decoded) doesn't compete with it; the darkroom's own decoder (open already)
 * does the work if it says no */
static void full_hw(struct fos_dev *d)
{
    char msg[256], why[96];
    const char *name = strrchr(d->cr2, '/');
    name = name ? name + 1 : d->cr2;
    if (!crxhw || d->want_big <= FOS_SIZE_S || !d->fr_cmp1_len) return;
    why[0] = 0;
    int t0 = fos_port_ms();
    int rc = crxhw->decode(d->f, d->fr_off, d->fr_size, d->fr_cmp1, d->fr_cmp1_len, d->wide, d->high,
                           &d->sm_read_ms, &d->sm_dec_us, why, sizeof(why));
    d->file_at = -1;                            /* it read the file: our next read seeks */
    why[sizeof(why) - 1] = 0;
    if (rc == 0)
    {
        d->full_hw = 1;
        d->sm_held = 1;
        snprintf(msg, sizeof(msg), "dev: %s: the full raw (%d x %d, %d KB): Canon's decoder, read %d ms, decode %d us, %d ms in all",
                 name, d->wide, d->high, (int) (d->fr_size / 1024), d->sm_read_ms, d->sm_dec_us, fos_port_ms() - t0);
    }
    else
        snprintf(msg, sizeof(msg), "dev: %s: the full raw (%d x %d, %d KB): M-Film's decoder (Canon's said no: %s)",
                 name, d->wide, d->high, (int) (d->fr_size / 1024), why);
    fos_port_log(msg);
}

/* the frame's rows are in: Canon's decoder lets its memory go */
static void small_release(struct fos_dev *d)
{
    if (d->sm_held && crxhw) crxhw->release();
    d->sm_held = 0;
}

/* The small raw (eosr.34): binned as a mosaic, a print pixel takes only ~2.25 x 2.25 of its samples, and
 * its red and its blue then come from places up to a sample apart, which drew thin red / blue fringes along
 * hard edges (the full raw's ~9 x 9 samples a pixel hide that). So each sample's two missing colours are
 * filled in first, bilinear from its row and the rows above and below (a ring of three rows in crxrow),
 * and the print pixel takes all three colours of every sample it covers: red, green and blue come from
 * the same area. Sums of neighbours, not means, so nothing is rounded: red and blue x4, green x8, the
 * counts set to match in setup_maps. The frame's first and last rows take the row inside as their
 * missing neighbour; the columns either side of the picture are the small raw's own (col0 = 1). */
static FOS_HOT __attribute__((noinline)) void small_bin(struct fos_dev *d, int y)
{
    const int W = d->src_w, H = d->raw_h, ro = d->rowoff[y];
    if (ro < 0) return;
    const int ya = y > 0 ? y - 1 : 1, yb = y + 1 < H ? y + 1 : H - 2;
    const uint16_t *v = d->crxrow + (y % 3) * W + d->col0;
    const uint16_t *m = d->crxrow + (ya % 3) * W + d->col0, *p = d->crxrow + (yb % 3) * W + d->col0;
    /* rs 0: red's row (R G R G ..), its colour on the even columns, blue in the rows either side;
     * 1: blue's (G B G B ..), on the odd ones, red either side */
    const int rs = (y ^ d->rphase) & 1, ci = rs ? 2 : 0, oi = 2 - ci;
    uint32_t *sums = d->sums + ro;
    const uint16_t *seg_x0 = d->seg_x0;
    const int32_t *seg_off = d->seg_off;
    const int clen = d->rows_axis_x ? d->oh : d->ow;
    int x = seg_x0[0];
    for (int k = 0; k < clen; k++)
    {
        const int e = seg_x0[k + 1];
        /* the row's own colour, green and the other colour, x4 */
        uint32_t c = 0, g = 0, o = 0;
        if ((x & 1) != rs)
        {
            /* a green sample first */
            g += 4 * v[x]; c += 2 * (v[x - 1] + v[x + 1]); o += 2 * (m[x] + p[x]);
            x++;
        }
        for (; x + 1 < e; x += 2)
        {
            /* the colour's sample at x, a green one at x + 1 */
            c += 6 * v[x] + 2 * v[x + 2];
            g += v[x - 1] + 5 * v[x + 1] + m[x] + p[x];
            o += m[x - 1] + p[x - 1] + 3 * (m[x + 1] + p[x + 1]);
        }
        if (x < e)
        {
            c += 4 * v[x]; g += v[x - 1] + v[x + 1] + m[x] + p[x]; o += m[x - 1] + m[x + 1] + p[x - 1] + p[x + 1];
            x++;
        }
        uint32_t *q = sums + seg_off[k];
        q[ci] += c;
        q[1] += 2 * g;
        q[oi] += o;
    }
}

/* a row of the small raw (the picture's: col0 applied) is in, at d->sy: where the frame clips counted
 * from its samples as scatter does, and the row before it (the frame's last: this one too) binned */
static void small_row(struct fos_dev *d, const uint16_t *src)
{
    const int y = d->sy, n = d->raw_w;
#ifdef FOS_DEV_TEST
    for (int k = 0; k < n; k++) fos_dev_test_sample(k, y, src[k]);
#endif
    if (d->rowoff[y] >= 0 && (y & 15) < 2 && d->whist)
        white_row(src, src + n, d->whist + WBINS * ((y ^ d->rphase) & 1), d->whist + WBINS * (((y ^ d->rphase) & 1) + 1),
                  d->wbase, d->wshift);
    if (y > 0) small_bin(d, y - 1);
    if (y == d->raw_h - 1) small_bin(d, y);
    if (++d->sy == d->raw_h) { d->sy = 0; d->sx0 += d->sw; d->sl++; }
}

/* decode about n samples straight into the print's sums */
static void decode(struct fos_dev *d, long n)
{
    if (d->crx)
    {
        /* a CR3: whole rows, each straight from the decoder into the print's sums (the small raw: from
         * Canon's decoder's memory when it decoded the frame, and a column in, col0, through small_row) */
        while (n > 0 && d->done < d->total)
        {
            if (d->sx != 0) { fail(d, "CR3 row out of step"); return; }
            const int y = (int) (d->done / d->raw_w);
            uint16_t *row = d->small ? d->crxrow + (y % 3) * d->src_w : d->crxrow;
            int u0 = fos_port_us();
            if (d->small == 2 || d->full_hw ? crxhw->row(y, row) < 0 : fos_crx_row(d->crx, row) < 0)
            { fail(d, "can't decode this CR3 (damaged?)"); return; }
            int u1 = fos_port_us();
            if (d->small) small_row(d, row + d->col0);
            else scatter(d, row, d->raw_w);
            d->us_row += u1 - u0;
            d->us_scatter += fos_port_us() - u1;
            d->done += d->raw_w;
            n -= d->raw_w;
        }
        return;
    }
    uint16_t *s = d->samples + 4;
    while (n > 0 && d->done < d->total)
    {
        /* to the end of a raw row, so scatter has it whole */
        int k = d->sw - d->sx;
        /* setup_maps lets through no slice of no width but a last one, which
         * comes only once every sample is in; were one to come sooner, the
         * frame fails here rather than the camera going round forever */
        if (k <= 0) { fail(d, "RAW slices don't add up"); return; }
        if (k > UNPACK) k = UNPACK;
        if (k > d->total - d->done) k = (int) (d->total - d->done);
        unpack(d, s, k);
        if (d->hw_bpp) hw_check(d, s, k);
        scatter(d, s, k);
        /* the last of each component, for the next ones' prediction */
        memmove(s - d->clrs, s + k - d->clrs, d->clrs * 2);
        d->done += k;
        n -= k;
    }
}

#ifdef __ARM__
#pragma GCC pop_options
#endif

/* ---- finishing */

/* 65536 / n for the samples a print pixel's channel got. A portrait print
 * pixel takes about 12 x 12 raw samples on a full-frame sensor (5D Mark III,
 * 6D, 5D Mark II), so green gets up to 98 of them: with room for only 63
 * here green came out black and the print purple. (sums <= 65535 n, and
 * 65536 / n of them still fits 32 bits for any n.) */
#define NMAX 256
static uint32_t recip[NMAX];

/* scene-linear sRGB of print pixel i (4096 = 1.0), clipped as the lab's
 * RAW converter does, at where this frame's samples clip (d->clip), times
 * d->mul; 0 where the picture isn't */
FOS_INLINE void pixel_linear(const struct fos_dev *d, int x, int y, int lin[3])
{
    int i = y * FOS_PRINT_W + x;
    int xr, xc;                         /* print line fed by raw rows / columns */
    if (d->rows_axis_x) { xr = x - d->ox0; xc = y; if (xr < 0 || xr >= d->ow) { lin[0] = lin[1] = lin[2] = 0; return; } }
    else { xr = y; xc = x; }
    int er = d->ne_r[xr], or_ = d->no_r[xr], ec = d->ne_c[xc], oc = d->no_c[xc];
    int n[3] = { er * ec, er * oc + or_ * ec, or_ * oc };
    int cam[3];
    for (int c = 0; c < 3; c++)
    {
        /* the mean (sums <= 65535 n, so this fits), less black, balanced */
        int m = n[c] < NMAX ? (int) (d->sums[3 * i + c] * recip[n[c]] >> 12) - d->black16 : 0;
        int v = m > 0 ? (int) (((int64_t) m * d->pre[c]) >> 14) : 0;
        cam[c] = v < 0 ? 0 : v > d->clip ? d->clip : v;
    }
    for (int c = 0; c < 3; c++)
    {
        int v = (d->mat[c][0] * cam[0] + d->mat[c][1] * cam[1] + d->mat[c][2] * cam[2]) >> 12;
        v = v < 0 ? 0 : v > d->clip ? d->clip : v;
        v = (v * d->mul[c]) >> 12;
        lin[c] = v > 65535 ? 65535 : v;
    }
}

#ifdef FOS_DEV_TEST
/* whether one of print pixel (x, y)'s three colours, balanced as in
 * pixel_linear, reached the clip (FOS_DUMP_CUT) */
static int pixel_cut(const struct fos_dev *d, int x, int y)
{
    int i = y * FOS_PRINT_W + x;
    int xr, xc;
    if (d->rows_axis_x) { xr = x - d->ox0; xc = y; if (xr < 0 || xr >= d->ow) return 0; }
    else { xr = y; xc = x; }
    int er = d->ne_r[xr], or_ = d->no_r[xr], ec = d->ne_c[xc], oc = d->no_c[xc];
    int n[3] = { er * ec, er * oc + or_ * ec, or_ * oc };
    for (int c = 0; c < 3; c++)
    {
        int m = n[c] < NMAX ? (int) (d->sums[3 * i + c] * recip[n[c]] >> 12) - d->black16 : 0;
        if (m > 0 && (int) (((int64_t) m * d->pre[c]) >> 14) >= d->clip) return 1;
    }
    return 0;
}
#endif

/* camera -> sRGB, the frame's white balance, and the black and white levels */
static void setup_colour(struct fos_dev *d)
{
    float cam_rgb[3][3], pre[3];
    for (int i = 0; i < 3; i++)
    {
        float sum = 0;
        for (int j = 0; j < 3; j++)
        {
            cam_rgb[i][j] = 0;
            for (int k = 0; k < 3; k++) cam_rgb[i][j] += d->xyz[i][k] * RGB_XYZ[k][j];
            sum += cam_rgb[i][j];
        }
        for (int j = 0; j < 3; j++) cam_rgb[i][j] /= sum;
        pre[i] = 1 / sum;
    }
    /* pre is now the balance that makes the matrix's D65 neutral. The
     * frame's own takes its place: what the camera was on, which loading a
     * roll set to the film stock's (#115). The matrix stays as it is, as in
     * any RAW developer. */
    if (d->wb[1])
        for (int i = 0; i < 3; i++) pre[i] = (float) d->wb[i];
    else
        fos_port_log("dev: no white balance in the frame, developed as daylight");
    float green = pre[1];
    for (int i = 0; i < 3; i++) pre[i] /= green;
    /* rgb_cam = inverse(cam_rgb) */
    float (*m)[3] = cam_rgb, inv[3][3];
    float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
              + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
    inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
    inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
    inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
    inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
    inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
    inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;

    float black = d->black_fixed > 0 ? d->black_fixed : d->black_n ? (float) d->black_sum / (float) d->black_n : 2048;
    if (black < 0 || black > d->white / 2) black = 2048;     /* a damaged file */
    d->black16 = (int) (black * 16 + 0.5f);
    /* a blown pixel is neutral when every colour is cut at what the least
     * multiplied one reaches: green, unless a balance turns one down below it */
    float least = pre[0] < pre[2] ? pre[0] : pre[2];
    d->clip = white_clip(d, black);
    if (least < 1) d->clip = (int) ((float) d->clip * least);
    /* raw/16 above black -> 4096 at the white level, balanced, << 14 */
    for (int c = 0; c < 3; c++)
    {
        d->pre[c] = (int) (pre[c] * 4096 * 16384 / ((d->white - black) * 16) + 0.5f);
        d->mul[c] = 4096;
        for (int j = 0; j < 3; j++) d->mat[c][j] = (int) (inv[c][j] * 4096 + (inv[c][j] < 0 ? -0.5f : 0.5f));
    }
    for (int k = 1; k < NMAX; k++) recip[k] = 65536 / k;
}

/* small, fast noise: the draw at one point (i, j) of the grain's lattice (#104), for
 * field c, from the frame's seed. Any point can be drawn on its own, so a row of the
 * print asks for the clumps about it and nothing has to be kept between rows. */
FOS_INLINE int draw(unsigned seed, int i, int j, int c)
{
    unsigned h = seed ^ (unsigned) i * 0x9e3779b1u ^ (unsigned) j * 0x85ebca77u ^ (unsigned) c * 0xc2b2ae3du;
    h ^= h >> 15;
    h *= 0x2545f491u;
    h ^= h >> 13;
    h *= 0x9e3779b1u;
    h ^= h >> 16;
    return (int) (h >> 16) - 32768;
}

/* ---------------------------------------------------------------- palette */

/* median cut over a 5-5-5 histogram (struct box: with struct fos_dev) */

static void box_shrink(const uint32_t *hist, struct box *b)
{
    int lo[3] = { 31, 31, 31 }, hi[3] = { 0, 0, 0 };
    long count = 0;
    for (int r = b->lo[0]; r <= b->hi[0]; r++)
        for (int g = b->lo[1]; g <= b->hi[1]; g++)
            for (int bl = b->lo[2]; bl <= b->hi[2]; bl++)
            {
                uint32_t n = hist[r << 10 | g << 5 | bl];
                if (!n) continue;
                count += n;
                if (r < lo[0]) lo[0] = r;
                if (r > hi[0]) hi[0] = r;
                if (g < lo[1]) lo[1] = g;
                if (g > hi[1]) hi[1] = g;
                if (bl < lo[2]) lo[2] = bl;
                if (bl > hi[2]) hi[2] = bl;
            }
    if (count) { memcpy(b->lo, lo, sizeof(lo)); memcpy(b->hi, hi, sizeof(hi)); }
    b->count = count;
}

static void median_cut(struct fos_dev *d)
{
    struct box *boxes = d->boxes;
    int n = 1;
    boxes[0].lo[0] = boxes[0].lo[1] = boxes[0].lo[2] = 0;
    boxes[0].hi[0] = boxes[0].hi[1] = boxes[0].hi[2] = 31;
    box_shrink(d->hist, &boxes[0]);
    while (n < FOS_PRINT_COLOURS)
    {
        /* the box with the most pixels that can still be split, weighted
         * by its size so big smooth areas get their share */
        int best = -1;
        long best_score = 0;
        for (int i = 0; i < n; i++)
        {
            struct box *b = &boxes[i];
            int span = 0;
            for (int c = 0; c < 3; c++) if (b->hi[c] - b->lo[c] > span) span = b->hi[c] - b->lo[c];
            if (!span) continue;
            long score = b->count * (span + 1);
            if (score > best_score) { best_score = score; best = i; }
        }
        if (best < 0) break;
        struct box *b = &boxes[best];
        int axis = 0, span = -1;
        for (int c = 0; c < 3; c++) if (b->hi[c] - b->lo[c] > span) { span = b->hi[c] - b->lo[c]; axis = c; }
        /* the median along that axis */
        long half = b->count / 2, acc = 0;
        int cut = b->lo[axis];
        for (int v = b->lo[axis]; v < b->hi[axis]; v++)
        {
            int lo[3] = { b->lo[0], b->lo[1], b->lo[2] }, hi[3] = { b->hi[0], b->hi[1], b->hi[2] };
            lo[axis] = hi[axis] = v;
            for (int r = lo[0]; r <= hi[0]; r++)
                for (int g = lo[1]; g <= hi[1]; g++)
                    for (int bl = lo[2]; bl <= hi[2]; bl++)
                        acc += d->hist[r << 10 | g << 5 | bl];
            cut = v;
            if (acc >= half) break;
        }
        struct box nb = *b;
        b->hi[axis] = cut;
        nb.lo[axis] = cut + 1;
        box_shrink(d->hist, b);
        box_shrink(d->hist, &nb);
        boxes[n++] = nb;
    }
    /* each box's colour: the mean of its pixels */
    d->npal = n;
    for (int i = 0; i < n; i++)
    {
        const struct box *b = &boxes[i];
        int64_t s[3] = { 0, 0, 0 }, cnt = 0;
        for (int r = b->lo[0]; r <= b->hi[0]; r++)
            for (int g = b->lo[1]; g <= b->hi[1]; g++)
                for (int bl = b->lo[2]; bl <= b->hi[2]; bl++)
                {
                    uint32_t k = d->hist[r << 10 | g << 5 | bl];
                    s[0] += (int64_t) k * (r * 8 + 4); s[1] += (int64_t) k * (g * 8 + 4); s[2] += (int64_t) k * (bl * 8 + 4);
                    cnt += k;
                }
        for (int c = 0; c < 3; c++)
            d->pal[i][c] = (uint8_t) (cnt ? (s[c] + cnt / 2) / cnt : 0);
    }
}

/* the palette in order of green, to search outwards from the nearest
 * green and stop once green alone is further than the best so far */
static void sort_palette(struct fos_dev *d)
{
    uint8_t *by_green = d->by_green;
    for (int i = 0; i < d->npal; i++)
    {
        int j = i;
        for (; j > 0 && d->pal[by_green[j - 1]][1] > d->pal[i][1]; j--) by_green[j] = by_green[j - 1];
        by_green[j] = (uint8_t) i;
    }
}

/* the nearest palette entry for a 5-5-5 cell, worked out when first needed */
static __attribute__((noinline)) int nearest(struct fos_dev *d, int cell)
{
    int v = d->inv[cell];
    if (v) return v - 1;
    int r = (cell >> 10) * 8 + 4, g = (cell >> 5 & 31) * 8 + 4, b = (cell & 31) * 8 + 4;
    const uint8_t *by_green = d->by_green;
    int lo = 0, hi = d->npal;
    while (lo < hi)
    {
        int mid = (lo + hi) >> 1;
        if (d->pal[by_green[mid]][1] < g) lo = mid + 1; else hi = mid;
    }
    int best = by_green[lo < d->npal ? lo : d->npal - 1], bd = 1 << 30;
    for (int up = lo, down = lo - 1; up < d->npal || down >= 0; )
    {
        int done = 1;
        if (up < d->npal)
        {
            const uint8_t *p = d->pal[by_green[up]];
            int dg = p[1] - g;
            if (4 * dg * dg < bd)
            {
                int dr = r - p[0], db = b - p[2], dd = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
                if (dd < bd) { bd = dd; best = by_green[up]; }
                up++;
                done = 0;
            }
            else up = d->npal;
        }
        if (down >= 0)
        {
            const uint8_t *p = d->pal[by_green[down]];
            int dg = g - p[1];
            if (4 * dg * dg < bd)
            {
                int dr = r - p[0], db = b - p[2], dd = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
                if (dd < bd) { bd = dd; best = by_green[down]; }
                down--;
                done = 0;
            }
            else down = -1;
        }
        if (done) break;
    }
    d->inv[cell] = (uint8_t) (best + 1);
    return best;
}

/* ---------------------------------------------------------------- files */


static int write_print(const char *path, int film, int frame, const char *when, const char *fstop,
                       const uint8_t pal[][3], int npal, const uint8_t *px, const uint8_t *thumb, int x0, int w)
{
    uint8_t *h = fos_bmp_head;
    memset(h, 0, FOS_BMP_PIXELS);
    h[0] = 'B'; h[1] = 'M';
    put32(h + 2, FOS_BMP_SIZE);
    put32(h + 10, FOS_BMP_PIXELS);
    put32(h + 14, 40);
    put32(h + 18, FOS_PRINT_W);
    put32(h + 22, (uint32_t) -FOS_PRINT_H);         /* top-down */
    h[26] = 1; h[28] = 8;
    put32(h + 34, FOS_PRINT_W * FOS_PRINT_H);
    put32(h + 38, 2835); put32(h + 42, 2835);       /* 72 dpi */
    put32(h + 46, 256);
    for (int i = 0; i < npal && i < FOS_PRINT_COLOURS; i++)
    {
        uint8_t *q = h + FOS_BMP_PAL + 4 * (i + 1);
        q[0] = pal[i][2]; q[1] = pal[i][1]; q[2] = pal[i][0];
    }
    uint8_t *m = h + FOS_BMP_META;
    memcpy(m, "FOP2", 4);
    m[4] = (uint8_t) film;
    m[6] = (uint8_t) frame; m[7] = (uint8_t) (frame >> 8);
    if (when) memcpy(m + 8, when, strlen(when) < 19 ? strlen(when) : 19);
    if (fstop) memcpy(m + 28, fstop, strlen(fstop) < 7 ? strlen(fstop) : 7);
    m[36] = (uint8_t) x0; m[37] = (uint8_t) (x0 >> 8);         /* the picture's columns */
    m[38] = (uint8_t) w; m[39] = (uint8_t) (w >> 8);

    void *f = fos_port_open(path, 1);
    if (!f) return 0;
    int ok = fos_port_write(f, h, FOS_BMP_PIXELS) == FOS_BMP_PIXELS
          && fos_port_write(f, px, FOS_PRINT_W * FOS_PRINT_H) == FOS_PRINT_W * FOS_PRINT_H
          && fos_port_write(f, thumb, FOS_THUMB_SIZE) == FOS_THUMB_SIZE;
    fos_port_close(f);
    return ok;
}

/* ---------------------------------------------------------------- quantize an RGB print */

/* histogram, palette, error diffusion: rows y0..y1-1 of the dithering per
 * call (the histogram and palette when y0 == 0) */
static int quant_alloc(struct fos_dev *d)
{
    d->hist = fos_port_alloc(32768 * 4);
    d->inv = fos_port_alloc(32768);
    d->err_rows = fos_port_alloc((FOS_PRINT_W + 2) * 3 * 2 * 2);
    if (!d->idx) d->idx = fos_port_alloc(FOS_PRINT_W * FOS_PRINT_H);
    if (!d->hist || !d->inv || !d->err_rows || !d->idx) return 0;
    memset(d->hist, 0, 32768 * 4);
    memset(d->inv, 0, 32768);
    memset(d->err_rows, 0, (FOS_PRINT_W + 2) * 3 * 2 * 2);
    for (int i = 0; i < FOS_PRINT_W * FOS_PRINT_H; i++)
    {
        const uint8_t *p = d->rgb + 3 * i;
        d->hist[(p[0] >> 3) << 10 | (p[1] >> 3) << 5 | p[2] >> 3]++;
    }
    median_cut(d);
    sort_palette(d);
    return 1;
}

static FOS_HOT __attribute__((noinline)) void dither_rows(struct fos_dev *d, int y0, int y1)
{
    const int W = FOS_PRINT_W;
    const uint8_t *inv = d->inv;
    const uint8_t (*pal)[3] = d->pal;
    for (int y = y0; y < y1; y++)
    {
        /* serpentine: every other row right to left */
        const int dir = y & 1 ? -1 : 1, st = 3 * dir;
        int16_t *cur = d->err_rows + ((y & 1) ? (W + 2) * 3 : 0);
        int16_t *nxt = d->err_rows + ((y & 1) ? 0 : (W + 2) * 3);
        memset(nxt, 0, (W + 2) * 3 * 2);
        const int x = dir > 0 ? 0 : W - 1;
        const uint8_t *p = d->rgb + 3 * (y * W + x);
        uint8_t *o = d->idx + y * W + x;
        int16_t *c = cur + (x + 1) * 3, *n = nxt + (x + 1) * 3;
        for (int k = 0; k < W; k++, p += st, o += dir, c += st, n += st)
        {
            int r = p[0] + (c[0] >> 4), g = p[1] + (c[1] >> 4), b = p[2] + (c[2] >> 4);
            r = r < 0 ? 0 : r > 255 ? 255 : r;
            g = g < 0 ? 0 : g > 255 ? 255 : g;
            b = b < 0 ? 0 : b > 255 ? 255 : b;
            int cell = (r >> 3) << 10 | (g >> 3) << 5 | b >> 3;
            int i = inv[cell] ? inv[cell] - 1 : nearest(d, cell);
            *o = (uint8_t) (i + 1);
            const uint8_t *q = pal[i];
            /* Floyd-Steinberg, in 1/16 */
            int e = r - q[0];
            c[st] = (int16_t) (c[st] + e * 7); n[-st] = (int16_t) (n[-st] + e * 3); n[0] = (int16_t) (n[0] + e * 5); n[st] = (int16_t) (n[st] + e);
            e = g - q[1];
            c[st + 1] = (int16_t) (c[st + 1] + e * 7); n[1 - st] = (int16_t) (n[1 - st] + e * 3); n[1] = (int16_t) (n[1] + e * 5); n[st + 1] = (int16_t) (n[st + 1] + e);
            e = b - q[2];
            c[st + 2] = (int16_t) (c[st + 2] + e * 7); n[2 - st] = (int16_t) (n[2 - st] + e * 3); n[2] = (int16_t) (n[2] + e * 5); n[st + 2] = (int16_t) (n[st + 2] + e);
        }
    }
}

/* ---------------------------------------------------------------- one frame */

struct fos_dev *fos_dev_start(const char *cr2, const char *print, int film, int frame,
                              const char *when, const char *fstop)
{
    struct fos_dev *d = fos_port_alloc(sizeof(struct fos_dev));
    if (!d) return 0;
    memset(d, 0, sizeof(*d));
    d->clip = 4096;
    snprintf(d->cr2, sizeof(d->cr2), "%s", cr2);
    snprintf(d->print, sizeof(d->print), "%s", print);
    snprintf(d->when, sizeof(d->when), "%s", when ? when : "");
    snprintf(d->fstop, sizeof(d->fstop), "%s", fstop ? fstop : "");
    d->film = fos_clamp(film, 0, fos_nfilms - 1);
    d->frame = frame;
    d->look = fos_look_of(fos_films[d->film].key);
    d->seed = 12345u + (unsigned) frame * 7919u;
    d->stage = ST_OPEN;
    return d;
}

void fos_dev_jpeg(struct fos_dev *d, const char *path)
{
    if (d) snprintf(d->jpeg, sizeof(d->jpeg), "%s", path ? path : "");
}

void fos_dev_big(struct fos_dev *d, int size, const char *zoom)
{
    if (!d) return;
#ifdef FOS_FULL
    d->want_big = size < FOS_SIZE_S ? FOS_SIZE_S : size > FOS_SIZE_F ? FOS_SIZE_F : size;
#else
    d->want_big = size < FOS_SIZE_S ? FOS_SIZE_S : size > FOS_SIZE_L ? FOS_SIZE_L : size;
#endif
    snprintf(d->zoom, sizeof(d->zoom), "%s", zoom ? zoom : "");
}

void fos_dev_stamp(struct fos_dev *d, int on)
{
    if (d) d->stamp = on;
}

int fos_dev_made(const struct fos_dev *d, int *w, int *h)
{
    int pw = d && d->rows_axis_x ? d->ow : FOS_PRINT_W;
    if (w) *w = d && d->big ? d->bw : pw;
    if (h) *h = d && d->big ? d->bh : FOS_PRINT_H;
    return d && d->big ? d->bsize : FOS_SIZE_S;
}

static void plate_drop(void);               /* the pair is the develop's memory too */

void fos_dev_free(struct fos_dev *d)
{
    plate_drop();
    if (!d) return;
    if (d->hw_bpp) hwdec->release();
    small_release(d);
    if (d->f) fos_port_close(d->f);
    if (d->crx) fos_crx_close(d->crx);
    fos_port_free(d->crxrow);
    fos_port_free(d->buf); fos_port_free(d->rowoff); fos_port_free(d->seg_of);
    fos_port_free(d->seg_x0); fos_port_free(d->seg_off); fos_port_free(d->seg_desc); fos_port_free(d->desc_off); fos_port_free(d->seg_piece);
    fos_port_free(d->rowob); fos_port_free(d->colob); fos_port_free(d->ne_r); fos_port_free(d->ne_c);
    fos_port_free(d->sums); fos_port_free(d->glow); fos_port_free(d->rgb); fos_port_free(d->whist);
    fos_port_free(d->hist); fos_port_free(d->inv); fos_port_free(d->err_rows); fos_port_free(d->idx);
    /* stopped in the middle of the big print (MENU, or the darkroom left as the battery ran out): its
     * files aren't whole, and go, so the frame is developed again (#270) */
    if (d->bjpeg || d->bzoom)
    {
        char msg[96];
        snprintf(msg, sizeof(msg), "dev: frame %d stopped while enlarging: its JPEG and zoom file removed", d->frame);
        fos_port_log(msg);
    }
    if (d->bjpeg) fos_jpeg_end(d->bjpeg);
    if (d->bzoom) fos_port_close(d->bzoom);
    /* and taken off the card: a JPEG stopped part way looked like a print, its bottom black
     * (eosr.23, roll 015). The frame has no print yet, so the darkroom develops it again. */
    if (d->stage != ST_DONE && (d->jpeg_made || d->zoom_made))
    {
        char msg[200];
        int j = d->jpeg_made && d->jpeg[0] && fos_port_remove(d->jpeg) == 0;
        int z = d->zoom_made && d->zoom[0] && fos_port_remove(d->zoom) == 0;
        snprintf(msg, sizeof(msg), "dev: stopped short: %s%s%s taken off the card", j ? d->jpeg : "",
                 j && z ? " and " : "", z ? d->zoom : (j ? "" : "nothing"));
        fos_port_log(msg);
    }
    big_free(d);
    fos_port_free(d->smask[0]); fos_port_free(d->smask[1]);
    fos_port_free(d);
}

const uint8_t *fos_dev_thumb(const struct fos_dev *d)
{
    return d && d->stage == ST_DONE ? d->thumb : 0;
}

const char *fos_dev_error(const struct fos_dev *d)
{
    return d ? d->err : "out of memory";
}

int fos_dev_doing(const struct fos_dev *d)
{
    if (!d) return FOS_DEV_FAILED;
    switch (d->stage)
    {
        case ST_OPEN: return FOS_DEV_MIXING;
        case ST_DECODE: return lut_film == d->film && lut_built >= NGRID ? FOS_DEV_DEVELOPING : FOS_DEV_MIXING;
        case ST_KEY: case ST_EXPOSE: case ST_GLOW: case ST_FINISH: return FOS_DEV_FIXING;
        case ST_JPEG: case ST_QUANT: case ST_DITHER: case ST_WRITE: return FOS_DEV_DRYING;
        case ST_BIG: return FOS_DEV_ENLARGING;
        case ST_DONE: return FOS_DEV_DONE;
    }
    return FOS_DEV_FAILED;
}

/* how far along, 0..1000: decoding is most of the work */
static int progress_small(const struct fos_dev *d);

static int progress(const struct fos_dev *d)
{
    /* with a bigger print to make, that is about a third of the work */
    if (!d->big) return progress_small(d);
    if (d->stage == ST_BIG) return 660 + (int) ((int64_t) d->row * 335 / d->bh);
    if (d->stage == ST_WRITE || d->stage == ST_DONE || d->stage == ST_FAIL) return progress_small(d);
    return progress_small(d) * 660 / 1000;
}

static int progress_small(const struct fos_dev *d)
{
    const int H = FOS_PRINT_H;
    switch (d->stage)
    {
        case ST_OPEN: return 0;
        case ST_DECODE: return d->total ? (int) ((int64_t) d->done * 800 / d->total) : 0;   /* 64 bits: long is 32 on the camera */
        case ST_KEY: return 800;
        case ST_EXPOSE: return 805 + d->row * 60 / H;
        case ST_GLOW: return 865;
        case ST_FINISH: return 870 + d->row * 64 / H;
        case ST_JPEG: return 934;
        case ST_QUANT: return 940;
        case ST_DITHER: return 950 + d->row * 45 / H;
        case ST_BIG: return 995;
        case ST_WRITE: return 995;
        case ST_DONE: return 1000;
    }
    return -1;
}

void fos_dev_picture(const struct fos_dev *d, int *x0, int *w)
{
    *x0 = d && d->rows_axis_x ? d->ox0 : 0;
    *w = d && d->rows_axis_x ? d->ow : FOS_PRINT_W;
}

int fos_dev_progress(const struct fos_dev *d)
{
    return d ? progress(d) : -1;
}

/* the lab scanner: the log-average luminance to a fixed key (negatives),
 * or what was exposed (slides) */
static void stage_key(struct fos_dev *d)
{
    const int W = FOS_PRINT_W, H = FOS_PRINT_H;
    float ev = 1.0f;
#ifdef FOS_DEV_TEST
    /* FOS_DUMP_LIN: the picture as it stands here, before the scanner and
     * the film, for sim/colourtest.py to set beside a RAW developer's:
     * three ints a pixel, scene-linear sRGB, 4096 = 1.0. The line that goes
     * with it says what the frame was scaled by. */
    if (getenv("FOS_DUMP_LIN"))
    {
        FILE *f = fopen(getenv("FOS_DUMP_LIN"), "wb");
        if (f)
        {
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++)
                {
                    int lin[3];
                    pixel_linear(d, x, y, lin);
                    fwrite(lin, sizeof(int), 3, f);
                }
            fclose(f);
        }
        fprintf(stderr, "dump: black %d/16, white %d, clip %d, pre %d %d %d, balance %d %d %d\n", d->black16, d->white, d->clip,
                d->pre[0], d->pre[1], d->pre[2], d->wb[0], d->wb[1], d->wb[2]);
    }
    /* FOS_DUMP_CUT: a byte for each print pixel, 1 where one of its three
     * colours reached this frame's clip and was cut there. The picture does
     * not show it: a cut patch comes out of the film stock's table as a pale
     * colour, not as white. The measuring command leaves such patches out
     * (films/measure.py, #128). */
    if (getenv("FOS_DUMP_CUT"))
    {
        FILE *f = fopen(getenv("FOS_DUMP_CUT"), "wb");
        if (f)
        {
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++)
                    fputc(pixel_cut(d, x, y), f);
            fclose(f);
        }
    }
#endif
    if (!d->look->slide)
    {
        /* counted in a histogram so the logs are few */
        uint32_t *hist = (uint32_t *) d->rgb;       /* free until ST_FINISH */
        memset(hist, 0, 4097 * 4);
        int n = 0;
        for (int y = 0; y < H; y += 4)                /* as the lab: every fourth pixel */
            for (int x = 0; x < W; x += 4)
            {
                int lin[3];
                if (d->rows_axis_x && (x < d->ox0 || x >= d->ox0 + d->ow)) continue;
                pixel_linear(d, x, y, lin);
                int l = (871 * lin[0] + 2929 * lin[1] + 296 * lin[2]) >> 12;
                hist[l > 4096 ? 4096 : l]++;         /* (a frame can clip above WHITE_LEVEL) */
                n++;
            }
        float acc = 0;
        for (int v = 0; v <= 4096; v++)
            if (hist[v]) acc += (float) hist[v] * logf(v / 4096.0f + 1e-4f);
        float key = n ? expf(acc / (float) n) : 0.11f;
        ev = log2f(0.11f / key);
        ev = ev < -2 ? -2 : ev > 3.5f ? 3.5f : ev;
#ifdef FOS_DEV_TEST
        fprintf(stderr, "scanner: key %.4f, %.3f EV; black %d/16, pre %d %d %d\n", (double) key, (double) ev, d->black16, d->pre[0], d->pre[1], d->pre[2]);
#endif
    }
    /* The film stock's balance is not applied here any more: the frame comes
     * balanced as the camera was, and loading a roll put the camera on the
     * film stock's Kelvin. Shifting again would count it twice (#115). */
    float k = exp2f(ev + d->look->ev);
#ifdef FOS_DEV_TEST
    /* FOS_EV: the scanner's exposure held from outside, in stops: the whole
     * of what the picture is multiplied by before the film stock, the film
     * stock's own offset included. The measuring command sets it once on a
     * roll's chart frame and keeps it for every frame, as a locked scan
     * does; what the scanner would have picked is still printed above
     * (films/measure.py, #101, #128). */
    if (getenv("FOS_EV"))
    {
        k = exp2f((float) atof(getenv("FOS_EV")));
        fprintf(stderr, "scanner: held at %.3f EV\n", atof(getenv("FOS_EV")));
    }
#endif
    for (int c = 0; c < 3; c++) d->mul[c] = (int) (k * 4096 + 0.5f);
#ifdef FOS_DEV_TEST
    fprintf(stderr, "film: %s, mul %d %d %d\n", fos_films[d->film].key, d->mul[0], d->mul[1], d->mul[2]);
#endif
}

/* Exposing a row goes in two passes, each small enough for the
 * registers: the camera's colours, then linear sRGB. */

/* n pixels' sums to camera colour (4096 = white): the means (of counts
 * fixed a, b times along x ra[], rb[]: the even and odd raw rows and
 * columns), less black, balanced */
static FOS_HOT __attribute__((noinline)) void expose_cam(const struct fos_dev *d, const uint32_t *sm, uint16_t *cam, int n,
                                                 int a, int b, const uint16_t *ra, const uint16_t *rb)
{
    const int black = d->black16, p0 = d->pre[0], p1 = d->pre[1], p2 = d->pre[2], clip = d->clip;
    for (const uint16_t *e = ra + n; ra < e; ra++, rb++, sm += 3, cam += 3)
    {
        int n0 = a * *ra, n1 = a * *rb + b * *ra, n2 = b * *rb;
        int c0 = 0, c1 = 0, c2 = 0;
        /* (sums <= 65535 n, so the mean fits; times the balance, in 64 bits
         * as pixel_linear has it: a damaged RAW's samples can wrap round all
         * 16 of their bits, and its white balance be up to 8 times green.
         * On the camera that costs 6 instructions a pixel, of 60; a 32-bit
         * way, the mean held under where the product passes the clip, cost
         * 14, as it needs three more registers than the loop has.) */
        if (n0 < NMAX) { int m = (int) (sm[0] * recip[n0] >> 12) - black; if (m > 0) { c0 = (int) (((int64_t) m * p0) >> 14); if (c0 > clip) c0 = clip; } }
        if (n1 < NMAX) { int m = (int) (sm[1] * recip[n1] >> 12) - black; if (m > 0) { c1 = (int) (((int64_t) m * p1) >> 14); if (c1 > clip) c1 = clip; } }
        if (n2 < NMAX) { int m = (int) (sm[2] * recip[n2] >> 12) - black; if (m > 0) { c2 = (int) (((int64_t) m * p2) >> 14); if (c2 > clip) c2 = clip; } }
        cam[0] = (uint16_t) c0; cam[1] = (uint16_t) c1; cam[2] = (uint16_t) c2;
    }
}

/* n pixels' camera colour to linear sRGB (4096 = 1.0) at o, exposed and
 * balanced for the film; the highlights into the glow row g from x */
static FOS_HOT __attribute__((noinline)) void expose_lin(const struct fos_dev *d, const uint16_t *cam, uint16_t *o, int n,
                                                 int32_t *g, int x)
{
    const int m00 = d->mat[0][0], m01 = d->mat[0][1], m02 = d->mat[0][2];
    const int m10 = d->mat[1][0], m11 = d->mat[1][1], m12 = d->mat[1][2];
    const int m20 = d->mat[2][0], m21 = d->mat[2][1], m22 = d->mat[2][2];
    const int u0 = d->mul[0], u1 = d->mul[1], u2 = d->mul[2];
    const int thr = (int) (d->look->hal_thr * 4096), clip = d->clip;
    for (const uint16_t *e = cam + 3 * n; cam < e; cam += 3, o += 3, x++)
    {
        int c0 = cam[0], c1 = cam[1], c2 = cam[2];
        int r = (m00 * c0 + m01 * c1 + m02 * c2) >> 12;
        int gg = (m10 * c0 + m11 * c1 + m12 * c2) >> 12;
        int bb = (m20 * c0 + m21 * c1 + m22 * c2) >> 12;
        r = r < 0 ? 0 : r > clip ? clip : r;
        gg = gg < 0 ? 0 : gg > clip ? clip : gg;
        bb = bb < 0 ? 0 : bb > clip ? clip : bb;
        r = (r * u0) >> 12; gg = (gg * u1) >> 12; bb = (bb * u2) >> 12;
        if (r > 65535) r = 65535;
        if (gg > 65535) gg = 65535;
        if (bb > 65535) bb = 65535;
        o[0] = (uint16_t) r; o[1] = (uint16_t) gg; o[2] = (uint16_t) bb;
        if (g)
        {
            int l = (871 * r + 2929 * gg + 296 * bb) >> 12;
            if (l > thr) g[x >> 2] += l - thr;
        }
    }
}

/* rows y0..y1-1 to linear sRGB, in place over the sums (a row's sums are
 * read before it is written, and its values only ever overwrite sums
 * already read); the highlights go into the halation grid on the way. The
 * same sums as pixel_linear, walked along the row. */
static FOS_HOT __attribute__((noinline)) void stage_expose(struct fos_dev *d, int y0, int y1)
{
    const int W = FOS_PRINT_W;
    uint16_t *lin = (uint16_t *) d->sums;
    for (int y = y0; y < y1; y++)
    {
        int32_t *g = d->glow ? d->glow + (y >> 2) * GW : 0;
        int xa = 0, xb = W;
        /* the counts of the samples summed: rows fixed and columns along the
         * row (landscape), or the other way round (portrait) */
        int a, b;
        const uint16_t *ra, *rb;
        if (d->rows_axis_x)
        {
            xa = d->ox0; xb = d->ox0 + d->ow;
            a = d->ne_c[y]; b = d->no_c[y]; ra = d->ne_r; rb = d->no_r;
        }
        else { a = d->ne_r[y]; b = d->no_r[y]; ra = d->ne_c; rb = d->no_c; }
        expose_cam(d, d->sums + 3 * (y * W + xa), d->pos, xb - xa, a, b, ra, rb);
        memset(lin + 3 * y * W, 0, 6 * xa);
        memset(lin + 3 * (y * W + xb), 0, 6 * (W - xb));
        expose_lin(d, d->pos, lin + 3 * (y * W + xa), xb - xa, g, xa);
    }
    d->lin = lin;
}

/* halation: the highlights' glow, spread about as the lab's gaussian
 * (0.6 % of the frame) by two [1 2 1] passes each way on the grid */
static void stage_glow(struct fos_dev *d)
{
    int32_t *g = d->glow, tmp[GW > GH ? GW : GH];
    for (int i = 0; i < GW * GH; i++) g[i] >>= 4;   /* the cell's mean */
    for (int pass = 0; pass < 2; pass++)
    {
        for (int y = 0; y < GH; y++)
        {
            int32_t *r = g + y * GW;
            for (int x = 0; x < GW; x++)
                tmp[x] = (r[x > 0 ? x - 1 : 0] + 2 * r[x] + r[x < GW - 1 ? x + 1 : GW - 1]) >> 2;
            memcpy(r, tmp, sizeof(tmp[0]) * GW);    /* a cell of the grid, not a plate's: sizeof the type, whatever it is */
        }
        for (int x = 0; x < GW; x++)
        {
            for (int y = 0; y < GH; y++)
                tmp[y] = (g[(y > 0 ? y - 1 : 0) * GW + x] + 2 * g[y * GW + x] + g[(y < GH - 1 ? y + 1 : GH - 1) * GW + x]) >> 2;
            for (int y = 0; y < GH; y++) g[y * GW + x] = tmp[y];
        }
    }
}

/* a cell of the glow grid and the weight of the next, in 1/8, for print
 * line p: cell centres sit at 4j + 1.5 */
static void glow_pos(int p, int n, uint8_t *cell, uint8_t *frac)
{
    int t = 2 * p - 3;
    if (t < 0) { *cell = 0; *frac = 0; return; }
    int j = t >> 3;
    if (j >= n - 1) { *cell = (uint8_t) (n - 2); *frac = 8; return; }
    *cell = (uint8_t) j;
    *frac = (uint8_t) (t & 7);
}

/* Finishing a row of the print goes in three passes, each small enough
 * for the registers: where its pixels fall on the film's table, the
 * table, the grain. */

/* n pixels from lin: the vignette (vig[x] for pixel x, in 1/4096) and the
 * halation (the glow row grow mixed along it by gx, fx; hal: its colour;
 * thr: the luminance the glow was gathered above) on the linear light,
 * then its place on the grid. A pixel is lit by what the highlights about
 * it send over what it sends itself: a highlight's own light is in the
 * film's table already, so a bright wall or a white patch of a chart keeps
 * the table's colour, and the glow falls on what lies beside it. */
static FOS_HOT __attribute__((noinline)) void finish_pos(const uint16_t *lin, uint16_t *pos, int n, int vy, const int16_t *vx,
                                                 const int32_t *grow, const uint8_t *gx, const uint8_t *fx, const int *hal,
                                                 int thr)
{
    const uint16_t *cin = tab->cin;
    if (!grow)
    {
        for (const uint16_t *e = lin + 3 * n; lin < e; lin += 3, pos += 3, vx++)
        {
            int vig = vy - *vx;
            pos[0] = cin_pos(cin, (lin[0] * vig) >> 12);
            pos[1] = cin_pos(cin, (lin[1] * vig) >> 12);
            pos[2] = cin_pos(cin, (lin[2] * vig) >> 12);
        }
        return;
    }
    const int h0 = hal[0], h1 = hal[1], h2 = hal[2];
    for (const uint16_t *e = lin + 3 * n; lin < e; lin += 3, pos += 3, vx++, gx++, fx++)
    {
        int vig = vy - *vx;
        int a = *gx, f = *fx;
        int glow = (grow[a] * (8 - f) + grow[a + 1] * f) >> 6;
        int own = ((871 * lin[0] + 2929 * lin[1] + 296 * lin[2]) >> 12) - thr;     /* as expose_lin gathered it */
        if (own > 0) { glow -= own; if (glow < 0) glow = 0; }
        pos[0] = cin_pos(cin, ((lin[0] * vig) >> 12) + ((glow * h0) >> 8));
        pos[1] = cin_pos(cin, ((lin[1] * vig) >> 12) + ((glow * h1) >> 8));
        pos[2] = cin_pos(cin, ((lin[2] * vig) >> 12) + ((glow * h2) >> 8));
    }
}

static FOS_HOT __attribute__((noinline)) void finish_lut(const uint16_t *pos, uint8_t *o, int n)
{
    const uint8_t (*lut)[3] = tab->lut;
    for (const uint16_t *e = pos + 3 * n; pos < e; pos += 3, o += 3)
        lut_apply(lut, pos[0], pos[1], pos[2], o);
}

/* The grain is drawn the way Darkrooms draws it: a draw at every print pixel, spread over its
 * neighbours, and added strongest in the mid tones, by l(255-l)/64 as Darkrooms adds it -- a film
 * stock's grain times 255, weighted, and at every print size the same, Darkrooms normalising its
 * grain after the spread and the camera paying back what the spread takes (grain_blur). Two things
 * about the drawing were read off Darkrooms' own prints of the same frames, one film stock and one
 * print size at a time, its grain and the camera's developed from one CR2:
 *
 *   the clump   Darkrooms' clump is grain_size * w / 3648 on a print w pixels wide. 3648 is the 6D
 *               frame's short side, so grain_size is in short-side pixels and a print half the
 *               frame's width draws clumps half as wide. The camera read it against the frame's
 *               *width* instead, leaving every clump 1.5 times too narrow, and then spread it by a
 *               sigma this code meant as a correlation rather than a clump, taking another sqrt 2
 *               off it: the camera's grain came out 2.1 times too fine, gritty where Darkrooms has
 *               soft clumps (#104, #186).
 *
 *   the shape   Darkrooms' clump is not a Gaussian. Read at u = lag / clump its profile is the same
 *               for every film stock and every print size -- 0.65 at u = 1, 0.24 at 2, 0.09 at 3,
 *               0.04 at 4 -- with a tail that runs further than a Gaussian's, which five taps a
 *               pixel apart cannot hold: their correlation dies at three pixels. Seven do.
 *
 * GRAIN_GAIN: the lab draws a standard normal and divides it by its own deviation, so its draw's
 * deviation is 1. The camera's draw is flat between -1 and 1, whose deviation is 1/sqrt(3) of a
 * normal's. That is the only factor between the two chains: the film stock's grain times 255, the
 * weight above and the spread are the same on both sides.
 *
 * Measured on 2736 x 1824 prints of one frame -- Darkrooms' "half", which is the camera's Large --
 * against the camera's own development of the same CR2, Darkrooms' grain taken as its half print less
 * its full print brought down to half (nothing of the camera's in it) and the camera's as its grained
 * print less its bare one: the two strengths came out within 5% (HP5 Plus 400: 7.6 levels against
 * 7.3), with the tone weight matching band by band, and the clump's agreement with the pixel beside
 * it 0.66 against the camera's 0.29. The strength was right; the clump was not. */
#define GRAIN_CLUMP_MAX 1.5f        /* as far as the tap table reaches, a 1/32 of a pixel a step: the
                                     * camera's Large print asks for 1.13 at the widest stock */
#define GRAIN_GAIN      1.7320508f  /* sqrt 3: the lab's normalised normal from the flat draw */

/* the frame's short side: Darkrooms scales a print's clump by the print's width over this, not over
 * the frame's width -- 3648 on a 6D, its 5472 x 3648 frame's short side (#104, #186) */
FOS_INLINE int grain_ref(const struct fos_dev *d)
{
    return d->gref_w < d->gref_h ? d->gref_w : d->gref_h;
}

/* the clump's sigma on a print w pixels wide, 1/256 of a pixel: the film stock's grain_size
 * against the frame's short side, which is how Darkrooms reads it */
static int grain_clump(const struct fos_look *L, int w, int ref)
{
    float sigma = L->grain_size * (float) w / (float) ref;
    if (sigma > GRAIN_CLUMP_MAX) sigma = GRAIN_CLUMP_MAX;
    return (int) (256.0f * sigma + 0.5f);
}

/* The width of the print the sensor's pixels two by two comes to, in the print's own orientation:
 * Darkrooms' own smallest size, which is the camera's Large. A print that wide or wider shows the
 * grain as the stock has it */
static int grain_half_w(int crop_w, int crop_h, int portrait)
{
    return big_print_w(crop_w, crop_h, portrait, big_bin(FOS_SIZE_L));
}

/* What a print's size leaves of the grain's strength, 1/256: a print pixel that covers more than one
 * clump averages them away, so below the size Darkrooms' smallest print comes to, a print carries the
 * grain in proportion to its width -- what the same frame's Large shows when it is looked at that
 * size (#104, #186) */
static int grain_resolve(int w, int w_half)
{
    /* A print at the reference or wider shows the grain as the stock has it. That comparison is also
     * what keeps a malformed crop out of the divide: the crop's height is not range-checked where its
     * width is, so w_half can come out zero or negative, and w is never below the screen print's own
     * 320. No print the camera draws comes near 1/256 of the reference, so there is no floor under
     * the scale (#188, review). */
    if (w >= w_half) return 256;
    return w * 256 / w_half;
}

/* The taps that draw Darkrooms' clump, 1/256, at clumps of 0, 1/32, 2/32 ... 1.5 pixels: the
 * centre, the one beside it, and the two and the three away. Each set is fitted so the drawn
 * clump's correlation at lags one to six is Darkrooms' own, which reads off its prints as one
 * self-similar shape: at u = lag / clump, 0.65 at u = 1, 0.24 at 2, 0.09 at 3, 0.04 at 4. Five taps
 * a pixel apart cannot hold that tail -- their correlation dies at three pixels -- so seven do, and
 * what the fit costs is at worst 0.026 of the correlation, against the 0.03 the measurement itself
 * scatters by. A clump below a fifth of a pixel wants only its centre, so a print pixel there costs
 * one draw a row rather than seven; at the widths the film stocks ask for, finish_grain blends up to
 * seven rows of up to seven draws, over one field on a black-and-white film stock and four on a
 * colour one -- up to 49 draws a print pixel, or 196, less the taps the outer widths round to
 * nothing (Velvia 50's own clump takes 100). */
static const uint16_t GRAIN_TAP[4][49] = {
   {
    256, 256, 256, 256, 256, 256, 254, 252, 246, 242, 238, 236, 232, 228, 216, 206,
    200, 200, 192, 190, 182, 174, 172, 170, 166, 162, 156, 150, 144, 138, 134, 132,
    130, 130, 128, 126, 126, 126, 124, 122, 120, 118, 116, 112, 112, 108, 108, 104,
    102
   },
   {
      0,   0,   0,   0,   0,   0,   1,   2,   5,   7,   9,  10,  12,  13,  19,  24,
     25,  25,  27,  29,  32,  36,  37,  37,  39,  42,  44,  45,  46,  47,  48,  48,
     50,  50,  50,  49,  49,  48,  48,  47,  46,  45,  45,  45,  45,  45,  45,  46,
     47
   },
   {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   1,   1,   1,
      3,   3,   4,   4,   4,   5,   5,   5,   5,   5,   6,   7,   9,  10,  11,  12,
     11,  11,  12,  13,  13,  14,  14,  15,  16,  17,  18,  19,  19,  20,  20,  21,
     21
   },
   {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   1,   0,   1,   0,   0,   1,   1,   0,   0,   1,   1,   2,   2,   2,
      2,   2,   2,   3,   3,   3,   4,   5,   6,   7,   7,   8,   8,   9,   9,   9,
      9
   }
};

/* the taps at one clump's sigma, 1/256 of a pixel */
static void grain_taps(int sigma, int *q3, int *q2, int *q1, int *q0)
{
    int k = (sigma + 4) >> 3;                   /* to the nearest 1/32 of a pixel */
    if (k < 0) k = 0;
    if (k > 48) k = 48;
    *q3 = GRAIN_TAP[0][k]; *q2 = GRAIN_TAP[1][k];
    *q1 = GRAIN_TAP[2][k]; *q0 = GRAIN_TAP[3][k];
}

/* what the spread takes off the grain's strength: the taps' squares, along the row and down it */
static float grain_blur(int q3, int q2, int q1, int q0)
{
    return 65536.0f / (float) (q3 * q3 + 2 * (q2 * q2 + q1 * q1 + q0 * q0));
}

/* the strength the grain is drawn at: the stock's own, the camera's scaling, the spread's payback for
 * the variance it takes out (grain_blur), and what this print's size can resolve of it */
FOS_INLINE int grain_strength(float grain, int w, int w_half, int q3, int q2, int q1, int q0)
{
    int s = (int) (grain * 255 * GRAIN_GAIN * 256 * grain_blur(q3, q2, q1, q0));
    return s * grain_resolve(w, w_half) >> 8;
}

/* The weight the grain is added by, 1/256, at the print's luma 0, 32, 64 ... 224 and 255: the lab's
 * l(255-l)/64 over the mid tones, and the ends lifted by what four 6D frames developed by both said
 * -- a sixth stronger over black, a twentieth to a fifteenth over the highlights. Read end to end,
 * each of those frames from its own CR2 at the camera's print size against the lab's print of it,
 * the camera's grain is 1.00 of the lab's over the tones (0.97-1.02 band by band). */
static const uint8_t GRAIN_W[9] = { 0, 139, 223, 247, 253, 246, 203, 116, 0 };

/* the weight at one print pixel's luma */
FOS_INLINE int grain_weight(int l)
{
    int i = l >> 5, f = l & 31, w0 = GRAIN_W[i], w1 = GRAIN_W[i + 1];
    return w1 >= w0 ? w0 + ((w1 - w0) * f >> 5) : w0 - ((w0 - w1) * f >> 5);
}

/* a row's blend about x, 1/256, from the draws already about the pixel: the one, the three, the
 * five or the seven taps, by the weights grain_taps gave. w is the row's eight slots, the column
 * the pixel wants at the column index and seven. */
FOS_INLINE int grain_row(const int16_t *w, int x, int q3, int q2, int q1, int q0)
{
    int h = q3 * w[x & 7];
    if (q2) h += q2 * (w[(x - 1) & 7] + w[(x + 1) & 7]);
    if (q1) h += q1 * (w[(x - 2) & 7] + w[(x + 2) & 7]);
    if (q0) h += q0 * (w[(x - 3) & 7] + w[(x + 3) & 7]);
    return h >> 8;
}


/* --- the texture plate, for the assessment of #188's cost.  The grain is spread once into a
 * texture and then sampled, so a print pixel costs a lookup instead of the spread.  The draws a
 * plate holds are wrapped at its own edges: it is a torus, so the sample that runs off one edge
 * blends with the draws of the other and meets itself without a seam (#188, review).  This frame
 * reads it from its own origin, taken from the frame's seed, so that two frames do not show the
 * grain in the same places (#188).
 *
 * A plate is periodic and so carries a period, and a period shorter than the print shows as a fixed
 * structure on a featureless surface.  At the 1,784 KB the camera has, four fields at 16 bits buy
 * about 228,000 cells, which is a plate 478 a side: it cannot reach past a 720 wide screen print or
 * a 2736 wide large one, and two tiles stacked still leave half the grain's variance coming back at
 * their own periods, which a wall then shows (#188, the tester's frames).
 *
 * So the plate is as wide as the print, rounded up to a multiple of 256, and no lag inside the width
 * lands on it twice: the horizontal period is gone rather than made longer.  Its height is the
 * band's: the memory takes it in powers of two, and every band of rows starts the texture at another
 * place.  A band is a translation of the whole texture, so a band pair agrees where the shift between
 * them lands, one weak copy to a pair, and the row where two bands meet is the one place the clump
 * breaks.  Both are measured in graintest rather than argued here (#236, review).  The simulator's knob is FOS_PLATE, and the sizes follow the print and the memory, so a
 * check measures what the camera does with the same print.  It builds again for each print of a
 * frame -- the seed, the print's width and the taps are the key, so a change of any builds again --
 * and lets it go before the next print's arena is asked for, and when the develop ends, so the
 * megabyte is not held against the frame. --- */
#define NPLATE 1
#define PLATE_CELL 256       /* the width is a multiple of this, so its fold is a shift */
#define PLATE_BYTES (1720 * 1024)   /* what the camera has free, less a little room round it */
#define PLATE_MAX_H 256      /* the tallest the memory takes: the height is a band size, and a copy can
                              * only come back a band away, so a shorter plate brings the copies nearer.
                              * 128 rows was built and measured and the tester saw the copies on a wall,
                              * so the height stays at what the memory will hold (#188) */
#define PLATE_MIN_H 32       /* and none shorter than the taps and their wrap want */
/* A plate holds its spread sums at 16 bits.  What the blend of the taps about a pixel comes to is a
 * draw's range wide, +-32,768, and a 16-bit cell holds that only because every set of taps is fitted
 * to sum to 256: a table fitted to anything else would leave the sum outside the cell, and a sum
 * that wrapped is a corruption of the grain, not a weakening of it.  So the cell keeps the sum
 * shifted down by PLATE_SHIFT and the read shifts it back up, which leaves the sums half the cell at
 * any fit of the taps, and costs the sum's low bit, about three thousandths of a print level. */
#define PLATE_SHIFT 1
static int16_t *plate[NPLATE];      /* the plate, at 16 bits so it fits the 1,784 KB */
static int plate_w[NPLATE], plate_h[NPLATE];
static int plate_k, plate_hm;       /* the width over 256, and the height less one */
static int plate_hlg;               /* and the height's power of two, for the bands */
static unsigned plate_seed;
static int plate_nf, plate_pw, plate_q3, plate_q2, plate_q1, plate_q0;
static int plate_ox, plate_oy;
static unsigned plate_tried;                /* the seed a build was attempted for, made or not */

/* Let the plate go when the develop ends: it is a megabyte that the next frame's arena would
 * otherwise be asked for around, and a reconstruction of it is cheap next to a print.  The key and
 * the attempt go with it, so the next print builds again rather than drawing on a spent attempt.
 * Nothing inside a develop drops it: the arena is older than any plate of that frame (#188). */
static void plate_drop(void)
{
    for (int i = 0; i < NPLATE; i++)
    {
        fos_port_free(plate[i]);
        plate[i] = NULL;
        plate_w[i] = plate_h[i] = 0;
    }
    plate_seed = 0; plate_nf = 0; plate_pw = 0; plate_tried = 0;
    plate_q3 = plate_q2 = plate_q1 = plate_q0 = 0;
    plate_k = 0; plate_hm = 0;
}
static int plate_lg = -1;

/* the knob: the camera always plates, the simulator asks */
static void plate_sizes(void)
{
    if (plate_lg >= 0) return;
#ifdef FOS_DEV_TEST
    plate_lg = getenv("FOS_PLATE") ? 1 : 0;
#else
    plate_lg = 1;
#endif
}

static int plate_on(void) { plate_sizes(); return plate_lg; }

/* the plate this print asks for, from the print's width and the fields: as wide as the print rounded
 * up to a multiple of 256, and as tall as the memory takes, in powers of two */
static void plate_size_for(int pw, int nf, int *w, int *h)
{
    int ww = (pw + PLATE_CELL - 1) & ~(PLATE_CELL - 1);
    long cells = PLATE_BYTES / (nf * (long) sizeof(int16_t));
    int hh = PLATE_MAX_H;
    if (ww < PLATE_CELL) ww = PLATE_CELL;
    while (hh > PLATE_MIN_H && (long) ww * hh > cells) hh >>= 1;
    *w = ww; *h = hh;
}

/* A coordinate folded into a plate: xx by a width that is a multiple of 256, and yy by a height that
 * is a power of two.  Neither divides, and the loop the width takes runs once for the coordinates a
 * print asks for: a constant modulo at -Os becomes a call to __aeabi_uidivmod, and armv5te has no
 * divide (#188, review). */
FOS_INLINE int fold_x(int x, int w)
{
    int k = w >> 8;
    if (x < 0) x += w;
    int q = x >> 8;
    while (q >= k) q -= k;
    return (q << 8) | (x & (PLATE_CELL - 1));
}

FOS_INLINE int fold_y(int y, int h) { return y & (h - 1); }

/* a sum into its cell, at the scale above, rounded so the plate's zero does not walk with the
 * truncation: the cell holds the sum, and plate_at puts it back.  A scale of none is the bare sum */
FOS_INLINE int plate_cell(int v)
{
    return PLATE_SHIFT ? (v + (1 << (PLATE_SHIFT - 1))) >> PLATE_SHIFT : v;
}

/* A sum into its cell, and the widest one kept: graintest has to see that a sum fits the cell it
 * goes into, and the stored value cannot tell it.  With the shift, a stored value only leaves the
 * cell's own range at the far end, exactly 32,768 in the cell, so a check on it fails at one value
 * and passes everything else, wrapped or not (#236, review) */
#ifdef FOS_DEV_TEST
static long plate_raw;                      /* the widest sum the build made, for graintest alone */
#endif
FOS_INLINE int16_t plate_store(int sum)
{
#ifdef FOS_DEV_TEST
    long v = sum < 0 ? -(long) sum : (long) sum;
    if (v > plate_raw) plate_raw = v;
#endif
    return (int16_t) plate_cell(sum);
}
#ifdef FOS_DEV_TEST     /* the cell-by-cell build: graintest's reference for plate_fast */
/* a draw at the plate's own coordinates, the folded one where it would fall off the plate.  One
 * arithmetic for the camera and the simulator both, so a check measures what the camera does */
FOS_INLINE int plate_draw(unsigned seed, int x, int y, int f, int w, int h, int wrap)
{
    if (!wrap) return (int16_t) draw(seed, x, y, f);
    return (int16_t) draw(seed, fold_x(x, w), fold_y(y, h), f);
}

/* one row of the blend about (x, y), 1/256, from the plate's draws: the same taps grain_row blends
 * along a row of the drawn grain, so the plate holds what the drawn grain would hold there */
static FOS_HOT int plate_row_at(unsigned seed, int x, int y, int f, int w, int h, int wrap,
                        int q3, int q2, int q1, int q0)
{
    int v = q3 * plate_draw(seed, x, y, f, w, h, wrap);
    if (q2) v += q2 * (plate_draw(seed, x - 1, y, f, w, h, wrap)
                     + plate_draw(seed, x + 1, y, f, w, h, wrap));
    if (q1) v += q1 * (plate_draw(seed, x - 2, y, f, w, h, wrap)
                     + plate_draw(seed, x + 2, y, f, w, h, wrap));
    if (q0) v += q0 * (plate_draw(seed, x - 3, y, f, w, h, wrap)
                     + plate_draw(seed, x + 3, y, f, w, h, wrap));
    return v >> 8;
}

/* one plate pixel's value at the index the sample reads: the same sum finish_grain makes for a
 * print pixel, with the plate's draws instead of the print's.  The blend alone: the pair's 1/sqrt 2
 * belongs where the two are added, at the read */
static int plate_px(unsigned seed, int i, int j, int f, int w, int h, int wrap,
                    int q3, int q2, int q1, int q0)
{
    int x = i - 3, y = j - 3;
    int v = q3 * plate_row_at(seed, x, y, f, w, h, wrap, q3, q2, q1, q0);
    if (q2) v += q2 * (plate_row_at(seed, x, y - 1, f, w, h, wrap, q3, q2, q1, q0)
                     + plate_row_at(seed, x, y + 1, f, w, h, wrap, q3, q2, q1, q0));
    if (q1) v += q1 * (plate_row_at(seed, x, y - 2, f, w, h, wrap, q3, q2, q1, q0)
                     + plate_row_at(seed, x, y + 2, f, w, h, wrap, q3, q2, q1, q0));
    if (q0) v += q0 * (plate_row_at(seed, x, y - 3, f, w, h, wrap, q3, q2, q1, q0)
                     + plate_row_at(seed, x, y + 3, f, w, h, wrap, q3, q2, q1, q0));
    return v >> 8;
}

#endif

/* The plate's sums made in two passes: a row of draws, blended along the row once per column, and
 * then seven of those rows blended down each column.  plate_px makes every cell from its own 49
 * draws; this makes it from one draw and fourteen taps, the same integers in the same order, so the
 * plate holds the same values to the bit (graintest and the prints check that).  The draws are folded
 * at the plate's edges for every cell, which for a cell away from the edges is no fold at all, so the
 * middle and the edges come out of one loop.  It wants seven rows of sums, about 50 KB at a Medium
 * print's width; without them the plate is built the slow way (#188). */
FOS_INLINE int plate_hsum(const int16_t *d, int q3, int q2, int q1, int q0)
{
    int v = q3 * d[0];
    if (q2) v += q2 * (d[-1] + d[1]);
    if (q1) v += q1 * (d[-2] + d[2]);
    if (q0) v += q0 * (d[-3] + d[3]);
    return v >> 8;
}

static __attribute__((noinline)) void plate_fast(int16_t *out, int32_t *ring, unsigned seed, int nf,
                                                 int w, int h, int q3, int q2, int q1, int q0)
{
    int16_t *dr = (int16_t *) (ring + 7 * w);
    int t_yield = fos_port_ms();
    for (int f = 0; f < nf; f++)
    {
        /* row r of sums, r from -6: the blend along the row about column x, x from -3, in slot x + 3 */
        for (int r = -6; r < h; r++)
        {
            /* the EOS R's other tasks get their moment every 40 ms: a build seconds long without one
             * froze it or had it restart (eosr.23-25) */
            if (fos_port_ms() - t_yield >= 40) { fos_port_yield(); t_yield = fos_port_ms(); }
            int yf = fold_y(r, h);
            for (int c = -6; c < w; c++) dr[c + 6] = (int16_t) draw(seed, fold_x(c, w), yf, f);
            int32_t *hr = ring + ((r + 6) % 7) * w;
            for (int i = 0; i < w; i++) hr[i] = plate_hsum(dr + i + 3, q3, q2, q1, q0);
            if (r < 0) continue;
            /* plate row j = r is centred on row r - 3 and reads rows r - 6 .. r */
            const int32_t *h0 = ring + ((r + 3) % 7) * w;
            const int32_t *m1 = ring + ((r + 2) % 7) * w, *p1 = ring + ((r + 4) % 7) * w;
            const int32_t *m2 = ring + ((r + 1) % 7) * w, *p2 = ring + ((r + 5) % 7) * w;
            const int32_t *m3 = ring + ((r + 0) % 7) * w, *p3 = ring + ((r + 6) % 7) * w;
            int16_t *o = out + ((size_t) f * h + r) * w;
            for (int i = 0; i < w; i++)
            {
                int v = q3 * h0[i];
                if (q2) v += q2 * (m1[i] + p1[i]);
                if (q1) v += q1 * (m2[i] + p2[i]);
                if (q0) v += q0 * (m3[i] + p3[i]);
                o[i] = plate_store(v >> 8);
            }
        }
    }
}

static FOS_HOT int plate_make(int which, unsigned seed, int nf, int w, int h, int q3, int q2, int q1, int q0)
{
    /* A plate is built in one go, up to 49 draws a pixel at a wide clump (a Large portrait print:
     * taps 192 27 4 1), seconds on the camera: in the darkroom's own task, at a priority above
     * Canon's, that long without a break froze the EOS R or had it restart (eosr.23-25). So it
     * gives the camera's other tasks their moment every 40 ms, as the decoding does (plate_fast). */
    const int t_start = fos_port_ms();
    fos_port_free(plate[which]);
    plate[which] = NULL;
    /* the seven rows of sums first: a build that cannot have them has no plate, the same as one
     * the plate itself is refused for, so the grain is drawn and nothing is kept */
    int slow = 0;
#ifdef FOS_DEV_TEST
    plate_raw = 0;
    slow = getenv("FOS_PLATE_SLOW") != NULL;     /* plate_px's own cell by cell, for graintest */
#endif
    int32_t *ring = slow ? NULL
        : (int32_t *) fos_port_alloc(7 * w * (int) sizeof(int32_t) + (w + 6) * (int) sizeof(int16_t));
    if (!slow && !ring) return 0;
    plate[which] = (int16_t *) fos_port_alloc(nf * w * h * (int) sizeof(int16_t));
    if (!plate[which]) { fos_port_free(ring); return 0; }
    if (ring)
    {
        plate_fast(plate[which], ring, seed, nf, w, h, q3, q2, q1, q0);
        fos_port_free(ring);
    }
#ifdef FOS_DEV_TEST
    else
    for (int f = 0; f < nf; f++)
    {
        /* the middle of the plate holds the sample from its index 6 on, where no draw the blend
         * wants falls off it */
        for (int j = 6; j < h; j++)
        {
            for (int i = 6; i < w; i++)
                plate[which][((size_t) f * h + j) * w + i] =
                    plate_store(plate_px(seed, i, j, f, w, h, 0, q3, q2, q1, q0));
        }
        /* the six rows and the six columns at its near edge do: the wrapped draws go there, so the
         * sample that runs off the plate meets the draws its other edge holds (#188, review) */
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                if (i < 6 || j < 6)
                    plate[which][((size_t) f * h + j) * w + i] =
                        plate_store(plate_px(seed, i, j, f, w, h, 1, q3, q2, q1, q0));
    }
#endif
    plate_w[which] = w; plate_h[which] = h;
    {
        char msg[120];
        snprintf(msg, sizeof(msg), "dev: grain plate %d built: %d x %d x %d, taps %d %d %d %d, %d ms", which, w, h, nf,
                 q3, q2, q1, q0, fos_port_ms() - t_start);
        fos_port_log(msg);
    }
#ifdef FOS_DEV_TEST
    if (getenv("FOS_PLATE_DEBUG"))
        fprintf(stderr, "plate: %d x %d x %d fields built, %.1f MB\n", w, h, nf,
                (double) (size_t) nf * w * h * sizeof(int16_t) / 1048576.0);
#endif
    return 1;
}

static void plate_build(unsigned seed, int nf, int pw, int q3, int q2, int q1, int q0)
{
    plate_tried = seed;                 /* one attempt to a frame, not one to a row: the pool runs short */
    int w, h;
    plate_size_for(pw, nf, &w, &h);
    if (!plate_make(0, seed, nf, w, h, q3, q2, q1, q0))
    {
        /* the arena is older than this frame's plate: the grain is drawn instead, and the print is
         * only slower for it, so the log says which way it went (#188) */
        fos_port_log("darkroom: no room for the grain's plate, drawing it");
        return;
    }
    {   /* once each time the size changes, which is once a print: the screen print's and the large
         * one's are different widths, and a log that says which the camera built is worth a line */
        static int seen_w, seen_h, seen_nf;
        if (w != seen_w || h != seen_h || nf != seen_nf)
        {
            char b[64];
            snprintf(b, sizeof(b), "darkroom: plate %d x %d, %d fields", w, h, nf);
            fos_port_log(b);
            seen_w = w; seen_h = h; seen_nf = nf;
        }
    }
    /* the key last, once the plate is there: a build that failed leaves it unset, and no later row
     * of this frame asks for it again (finish_grain holds it to plate_tried) */
    plate_k = w >> 8; plate_hm = h - 1;
    plate_hlg = 0;
    while ((1 << plate_hlg) < h) plate_hlg++;
    plate_seed = seed; plate_nf = nf; plate_pw = pw;
    plate_q3 = q3; plate_q2 = q2; plate_q1 = q1; plate_q0 = q0;
#ifdef FOS_DEV_TEST
    const char *o = getenv("FOS_PLATE_ORIGIN");         /* the print's own corner is (0,0) */
    if (o)
    {
        plate_ox = atoi(o);
        const char *c = strchr(o, ',');
        plate_oy = c ? atoi(c + 1) : 0;
    }
    else
#endif
    {
        plate_ox = (int) ((seed >> 7) % (unsigned) w);
        plate_oy = (int) ((seed >> 19) % (unsigned) h);
    }
}

/* The column a band of rows starts its texture at, and the way it reads it.  Two things have to be
 * kept out: a copy that lands nearby, and a copy at the same place from band to band.  The first form
 * of this was the bit reversed numbers scaled by 42, which put every pair of bands sixteen apart at
 * the same shift of exactly 42: a full height Large print then held exact copies of every row at
 * (-42, 1,024) and (-126, 1,536), reading 1.000 on a flat field and 0.288 on a developed frame, above
 * the 0.227 of #197's copies that the tester could see (#236, review).  So the offset is a hash of the
 * band and the frame's seed, which does not repeat with the band count, and every other band reads the
 * texture the other way round, so a pair of bands is a reflection of one another rather than a copy.
 * The offset stays under 2,048 and the row's base is folded into the width as it is worked out, which
 * keeps the read's own fold to one pass.  Worked out once a row, so the hot loop pays an add a field. */
FOS_INLINE unsigned band_off(unsigned band, unsigned seed)
{
    unsigned h = band * 2654435761u + seed;
    h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    return (h & 1023) * 2;
}

FOS_INLINE int plate_rowbase(int y, int f)
{
    unsigned band = ((unsigned) y >> plate_hlg) & 31;
    int base = plate_ox + (int) band_off(band, plate_seed) + (int) ((unsigned) f * 331);
    while (base >= plate_w[0]) base -= plate_w[0];
    return base;
}

/* the way a band reads its row: every other band the other way round */
FOS_INLINE int plate_step(int y) { return (((unsigned) y >> plate_hlg) & 1) ? -1 : 1; }

/* The value the texture holds for a field at the print's (y, xx), xx being the row's column already
 * moved by the band's offset and, on a mirrored band, counted the other way.  The width's fold is a
 * shift and a loop: the row's base is folded into the width where it is worked out and the print is no
 * wider than the plate, so the loop has at most one step to take, and the mirror's reading back from
 * the base is one add of the width when it goes below nought.  The height's fold is a mask.  This is
 * the hot loop, so nothing here divides (#188). */
static int plate_at(int f, int xx, int y)
{
    int yy = (y + plate_oy) & plate_hm;
    if (xx < 0) xx += plate_k << 8;
    int q = xx >> 8, r = xx & (PLATE_CELL - 1);
    while (q >= plate_k) q -= plate_k;
    int v = plate[0][((size_t) f * plate_h[0] + yy) * plate_w[0] + ((q << 8) | r)];
    /* a multiply where the shift was: a sum is signed, and a left shift of a negative value is
     * undefined in C.  The compiler makes it the shift it was, and the sanitisers' job caught the
     * old form the moment cardtest developed a roll with the plate on (#236). */
    return v * (1 << PLATE_SHIFT);
}

/* The grain onto n print pixels of row y from the plate: each field's row of the texture read a cell
 * a pixel, walking its column by the band's step and wrapping at the plate's width, the blend and
 * the weight as finish_grain makes them.  The same values plate_at reads, without its fold a cell:
 * the column starts folded into the width, so a step only ever wraps at an end (#188). */
FOS_INLINE void grain_ch(uint8_t *o, int shared, int grain, int wgt)
{
    int v = *o + (int) (((long) shared * grain >> 15) * wgt >> 16);
    *o = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
}

/* a run of pixels on which no field's column wraps: the cells are read by pointer, a step a pixel */
static void grain_run4(uint8_t *o, int n, int grain, const int16_t **c, int step)
{
    const int16_t *c0 = c[0], *c1 = c[1], *c2 = c[2], *c3 = c[3];
    for (uint8_t *e = o + 3 * n; o < e; o += 3)
    {
        const int k0 = *c0 * (1 << PLATE_SHIFT), k1 = *c1 * (1 << PLATE_SHIFT);
        const int k2 = *c2 * (1 << PLATE_SHIFT), k3 = *c3 * (1 << PLATE_SHIFT);
        c0 += step; c1 += step; c2 += step; c3 += step;
        const int wgt = grain_weight((o[0] * 54 + o[1] * 183 + o[2] * 19) >> 8);
        const int s = k0 * 887;
        grain_ch(o + 0, (s + k1 * 512) >> 10, grain, wgt);
        grain_ch(o + 1, (s + k2 * 512) >> 10, grain, wgt);
        grain_ch(o + 2, (s + k3 * 512) >> 10, grain, wgt);
    }
    c[0] = c0; c[1] = c1; c[2] = c2; c[3] = c3;
}

static void grain_run1(uint8_t *o, int n, int grain, const int16_t **c, int step)
{
    const int16_t *c0 = c[0];
    for (uint8_t *e = o + 3 * n; o < e; o += 3)
    {
        const int k0 = *c0 * (1 << PLATE_SHIFT);
        c0 += step;
        const int wgt = grain_weight((o[0] * 54 + o[1] * 183 + o[2] * 19) >> 8);
        grain_ch(o + 0, k0, grain, wgt);
        grain_ch(o + 1, k0, grain, wgt);
        grain_ch(o + 2, k0, grain, wgt);
    }
    c[0] = c0;
}

/* The grain onto n print pixels of row y from the plate: each field's row of the texture read a cell
 * a pixel, walking its column by the band's step and wrapping at the plate's width, the blend and
 * the weight as finish_grain makes them.  The same values plate_at reads, without its fold a cell:
 * the column starts folded into the width, and the row goes in runs that end where a field's column
 * wraps, so the pixels between read by pointer (#188). */
static __attribute__((noinline)) void grain_plate_row(uint8_t *o, int n, int grain, int mono, int x0, int y)
{
    const int nf = mono ? 1 : 4, W = plate_w[0], step = plate_step(y);
    const int yy = (y + plate_oy) & plate_hm;
    const int16_t *rp[4], *c[4];
    for (int f = 0; f < nf; f++)
    {
        rp[f] = plate[0] + ((size_t) f * plate_h[0] + yy) * W;
        int xx = plate_rowbase(y, f) + step * x0;
        if (xx < 0) xx += W;
        while (xx >= W) xx -= W;
        c[f] = rp[f] + xx;
    }
    while (n > 0)
    {
        int run = n;
        for (int f = 0; f < nf; f++)
        {
            /* the cells left before this field's column runs off its row */
            int left = step > 0 ? (int) (rp[f] + W - c[f]) : (int) (c[f] - rp[f]) + 1;
            if (left < run) run = left;
        }
        if (mono) grain_run1(o, run, grain, c, step);
        else grain_run4(o, run, grain, c, step);
        o += 3 * run; n -= run;
        for (int f = 0; f < nf; f++)
        {
            if (c[f] == rp[f] + W) c[f] = rp[f];
            else if (c[f] < rp[f]) c[f] = rp[f] + W - 1;
        }
    }
}

/* n pixels of row y from o, the print's column x0: the grain, the draws about the pixel spread
 * together, for one field, or one shared and one for each colour.
 *
 * The draws about a pixel are the same rows and columns the pixel before it wanted, moved along
 * by one: one column is new and the rest were drawn for that pixel, so a print pixel costs a draw
 * a row a field, the picture unchanged (#188).  The taps reach as far as the clump asks and no
 * further: at a clump below a fifth of a pixel they are the centre alone, and one draw a print
 * pixel is all this costs (#188, review). */
static FOS_HOT __attribute__((noinline)) void finish_grain(uint8_t *o, int n, int pw, unsigned seed, int grain,
                                                   int mono, int x0, int y, int q3, int q2, int q1, int q0)
{
    const int nf = mono ? 1 : 4;
    const int vx = q0 ? 3 : q1 ? 2 : q2 ? 1 : 0;        /* how far the taps reach, both ways */
    int pl = plate_on();
    if (pl)
    {
        if (!plate[0])
        {
            /* nothing to read: one attempt to a frame, not one to every row of it */
            if (plate_tried != seed) plate_build(seed, nf, pw, q3, q2, q1, q0);
        }
        else if (plate_nf != nf || plate_pw != pw || plate_seed != seed
                 || plate_q3 != q3 || plate_q2 != q2 || plate_q1 != q1 || plate_q0 != q0)
            plate_build(seed, nf, pw, q3, q2, q1, q0);  /* the print's, or a wider clump's: build again */
        if (!plate[0]) pl = 0;                          /* no room this frame: draw the grain */
#ifdef FOS_DEV_TEST
        if (pl && !getenv("FOS_PLATE_SLOW"))
#else
        if (pl)
#endif
        {
            grain_plate_row(o, n, grain, mono, x0, y);
            return;
        }
    }
    int16_t win[7][4][8];               /* the draws about the pixel, a column a slot */
    if (!pl)
    for (int r = 0; r <= 2 * vx; r++)
        for (int f = 0; f < nf; f++)
            for (int k = -vx; k < vx; k++)
                win[r][f][(x0 + k) & 7] = (int16_t) draw(seed, x0 + k, y - vx + r, f);
    int px[4], step = 0;                        /* the column each field is at, moved a pixel a pixel */
    if (pl)
    {
        step = plate_step(y);
        for (int f = 0; f < nf; f++) px[f] = plate_rowbase(y, f) + step * x0;
    }
    for (uint8_t *e = o + 3 * n; o < e; o += 3, x0++)
    {
        int k[4];
        if (pl)
        {
            for (int f = 0; f < nf; f++) { k[f] = plate_at(f, px[f], y); px[f] += step; }
        }
        else
        {
        for (int r = 0; r <= 2 * vx; r++)
            for (int f = 0; f < nf; f++)
                win[r][f][(x0 + vx) & 7] = (int16_t) draw(seed, x0 + vx, y - vx + r, f);
        for (int f = 0; f < nf; f++)
        {
            /* this row and the two (or four, or six) about it, each already blended along the
             * row (the 8 bits off each keeps the products in 32) */
            int v = q3 * grain_row(win[vx][f], x0, q3, q2, q1, q0);
            if (q2) v += q2 * (grain_row(win[vx - 1][f], x0, q3, q2, q1, q0) + grain_row(win[vx + 1][f], x0, q3, q2, q1, q0));
            if (q1) v += q1 * (grain_row(win[vx - 2][f], x0, q3, q2, q1, q0) + grain_row(win[vx + 2][f], x0, q3, q2, q1, q0));
            if (q0) v += q0 * (grain_row(win[vx - 3][f], x0, q3, q2, q1, q0) + grain_row(win[vx + 3][f], x0, q3, q2, q1, q0));
            k[f] = v >> 8;
        }
        }
        const int l = (o[0] * 54 + o[1] * 183 + o[2] * 19) >> 8, wgt = grain_weight(l);
        for (int ch = 0; ch < 3; ch++)
        {
            /* three parts of the shared draw to one of the colour's own, in variance, so a colour
             * film's grain is as strong as a mono one's: 0.866 and 0.5 square to 1. Three to two as
             * it was does not: it lost a tenth of the strength the film stock's grain asks for */
            int shared = mono ? k[0] : (k[0] * 887 + k[ch + 1] * 512) >> 10;
            int v = o[ch] + (int) (((long) shared * grain >> 15) * wgt >> 16);
            o[ch] = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
}

#ifdef FOS_FULL
/* --- the grain of a clump wider than the tap table reaches (a computer's build only).
 *
 * At Full the print is twice Large's width, so a stock's clump is twice as wide too: up to 2.1
 * pixels on the R (CineStill 800T), past GRAIN_CLUMP_MAX. Rather than cap it, a kernel is designed
 * for the clump the stock asks for, to the same self-similar shape the tap table was fitted to
 * (rho = 0.65, 0.24, 0.09, 0.04 at u = lag / clump 1 to 4, log-linear between, which is how the
 * table itself reads), by spectral factorisation: the square root of the shape's spectrum, back.
 * It is drawn as the plate and finish_grain draw, from draw() with the frame's seed, one shared
 * field and one a colour, and paid back for its spread and weighted by the tone as they are: the
 * same grain at a width the camera never prints. Rows come in order, so each draw row is spread
 * along once and kept in a ring of 2R + 1 rows for the spread down. --- */
#define WIDE_N      128                 /* the design's period: lags to 64, far past any clump's tail */
#define WIDE_R_MAX  16

static struct
{
    unsigned seed;
    int bw, nf, R, sigma256, y_next;
    int32_t k[WIDE_R_MAX + 1];          /* the kernel, 1/4096, from the centre out */
    int32_t *rows;                      /* (2R + 1) x nf rows of bw, the draws spread along the row */
    int32_t *line;                      /* one row of draws, R either side */
} wg;

static float wide_shape(float u)
{
    static const float lr[5] = { 0.0f, -0.43078292f, -1.42711636f, -2.40794561f, -3.21887582f };   /* ln 1 .65 .24 .09 .04 */
    if (u < 0) u = -u;
    if (u >= 4.0f) return expf(lr[4] + (lr[4] - lr[3]) * (u - 4.0f));
    int i = (int) u;
    return expf(lr[i] + (lr[i + 1] - lr[i]) * (u - (float) i));
}

/* the kernel for a clump of sigma pixels into k[0..R], 1/4096 summing to 4096 both ways; R */
static int wide_design(float sigma, int32_t *k)
{
    static float r[WIDE_N], s[WIDE_N], kk[WIDE_N / 2 + 1];
    const float tau = 6.28318531f / WIDE_N;
    for (int n = 0; n < WIDE_N; n++) r[n] = wide_shape((float) (n <= WIDE_N / 2 ? n : WIDE_N - n) / sigma);
    for (int m = 0; m < WIDE_N; m++)
    {
        double a = 0;
        for (int n = 0; n < WIDE_N; n++) a += r[n] * cos(tau * (float) ((m * n) % WIDE_N));
        s[m] = a > 0 ? sqrtf((float) a) : 0.0f;
    }
    for (int n = 0; n <= WIDE_N / 2; n++)
    {
        double a = 0;
        for (int m = 0; m < WIDE_N; m++) a += s[m] * cos(tau * (float) ((m * n) % WIDE_N));
        kk[n] = (float) (a / WIDE_N);
    }
    /* as far as the kernel holds anything: two taps in a row under 0.3% of the centre end it */
    int R = 1;
    while (R < WIDE_R_MAX && (fabsf(kk[R + 1]) > 0.003f * kk[0] || fabsf(kk[R + 2]) > 0.003f * kk[0])) R++;
    float sum = kk[0];
    for (int i = 1; i <= R; i++) sum += 2 * kk[i];
    int tot = 0;
    for (int i = 1; i <= R; i++) { k[i] = (int32_t) lrintf(4096.0f * kk[i] / sum); tot += 2 * k[i]; }
    k[0] = 4096 - tot;
    return R;
}

/* row y of the draws spread along, field f, into ring slot `slot` */
static void wide_row(int y, int f, int slot)
{
    const int bw = wg.bw, R = wg.R;
    int32_t *ln = wg.line, *out = wg.rows + ((size_t) slot * wg.nf + f) * bw;
    for (int x = -R; x < bw + R; x++) ln[x + R] = (int16_t) draw(wg.seed, x, y, f);
    for (int x = 0; x < bw; x++)
    {
        const int32_t *c = ln + x + R;
        int32_t h = wg.k[0] * c[0];
        for (int i = 1; i <= R; i++) h += wg.k[i] * (c[-i] + c[i]);
        out[x] = h >> 12;
    }
}

/* the grain on row y of a Full print, rgb bw pixels; 0 (nothing done) where the table's clump
 * holds the stock's, or the memory isn't there: the camera's way then */
static int wide_grain(const struct fos_dev *d, const struct fos_look *L, uint8_t *rgb, int bw, int y)
{
    float sigma = L->grain_size * (float) bw / (float) grain_ref(d);
    if (d->big != 1 || sigma <= GRAIN_CLUMP_MAX) return 0;
    const int nf = L->mono ? 1 : 4, s256 = (int) (256.0f * sigma + 0.5f);
    if (!wg.rows || wg.seed != d->seed || wg.bw != bw || wg.nf != nf || wg.sigma256 != s256 || wg.y_next != y)
    {
        int32_t k[WIDE_R_MAX + 1];
        int R = wide_design(sigma, k);
        fos_port_free(wg.rows); fos_port_free(wg.line);
        wg.rows = fos_port_alloc((2 * R + 1) * nf * bw * (int) sizeof(int32_t));
        wg.line = fos_port_alloc((bw + 2 * R) * (int) sizeof(int32_t));
        if (!wg.rows || !wg.line)
        {
            fos_port_free(wg.rows); fos_port_free(wg.line);
            wg.rows = wg.line = 0;
            return 0;
        }
        memcpy(wg.k, k, sizeof(k));
        wg.seed = d->seed; wg.bw = bw; wg.nf = nf; wg.R = R; wg.sigma256 = s256;
        for (int j = y - R; j < y + R; j++)
            for (int f = 0; f < nf; f++) wide_row(j, f, (j % (2 * R + 1) + 2 * R + 1) % (2 * R + 1));
        if (y == 0)
        {
            char msg[160];
            snprintf(msg, sizeof(msg), "dev: grain clump %.2f px, past the table's %.1f: a %d-tap kernel (%d %d %d %d ...)", sigma,
                     GRAIN_CLUMP_MAX, 2 * R + 1, k[0], k[1], k[2], k[3]);
            fos_port_log(msg);
        }
    }
    const int R = wg.R, ring = 2 * R + 1;
    for (int f = 0; f < nf; f++) wide_row(y + R, f, (y + R) % ring);
    wg.y_next = y + 1;
    /* the strength as grain_strength has it: the stock's, the lab's normal, the spread paid back */
    float ksq = 0;
    for (int i = -R; i <= R; i++) { float q = wg.k[i < 0 ? -i : i] / 4096.0f; ksq += q * q; }
    const int grain = (int) (L->grain * 255 * GRAIN_GAIN * 256 / ksq) * grain_resolve(bw, grain_half_w(d->gref_w, d->gref_h, d->rows_axis_x)) >> 8;
    if (!grain) return 1;
    const int32_t *rowp[2 * WIDE_R_MAX + 1][4];
    for (int j = -R; j <= R; j++)
        for (int f = 0; f < nf; f++) rowp[j + R][f] = wg.rows + ((size_t) (((y + j) % ring + ring) % ring) * nf + f) * bw;
    uint8_t *o = rgb;
    for (int x = 0; x < bw; x++, o += 3)
    {
        int kf[4];
        for (int f = 0; f < nf; f++)
        {
            int32_t v = wg.k[0] * rowp[R][f][x];
            for (int j = 1; j <= R; j++) v += wg.k[j] * (rowp[R - j][f][x] + rowp[R + j][f][x]);
            kf[f] = v >> 12;
        }
        const int l = (o[0] * 54 + o[1] * 183 + o[2] * 19) >> 8, wgt = grain_weight(l);
        for (int ch = 0; ch < 3; ch++)
        {
            int shared = L->mono ? kf[0] : (kf[0] * 887 + kf[ch + 1] * 512) >> 10;
            int v = o[ch] + (int) (((long) shared * grain >> 15) * wgt >> 16);
            o[ch] = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
    return 1;
}
#endif

#ifdef FOS_DEV_TEST
/* the look's clump on a print w pixels wide, against the frame's short side ref, 1/256 of a
 * pixel, for graintest */
int fos_dev_test_grain_clump(const struct fos_look *f, int w, int full) { return grain_clump(f, w, full); }

/* forget the plates and the sizes they were read at, so a test can set the knobs again and have
 * the next row build another pair: what the camera never does, and what the plate's checks need
 * to cover more than one size (#188) */
/* the fold the camera wraps a plate's width with, and the sizes a print of that width asks for, for
 * graintest: only the camera takes that branch, and a mask of the wrong power of two in it passed
 * every other check here (#188, review) */
int fos_dev_test_fold_x(int x, int w) { return fold_x(x, w); }

void fos_dev_test_plate_size(int pw, int nf, int *w, int *h) { plate_size_for(pw, nf, w, h); }

/* the scale a frame's own name takes it to, 0 where the name is not one we
 * know and the build's own WHITE_LEVEL stands, for graintest */
int fos_dev_test_white_for(const char *model) { return white_for_model(model); }

/* the sensor's colours a frame's own name takes it to, 0 where the name is not
 * one we know and the build's own XYZ_CAM stands, for graintest */
const float (*fos_dev_test_xyz_for(const char *model))[3] { return xyz_for_model(model); }

void fos_dev_test_plate_reset(void)
{
    plate_drop();
    plate_lg = -1;                           /* and the knob, which a check sets again */
}

/* the largest value the plates of the last build hold, in the cell's own units: for graintest, which
 * has to see that the sum the shift stores fitted the 16 bits the cell has, and did not wrap there
 * (#188) */
int fos_dev_test_plate_max(void)
{
    long m = 0;
    for (int i = 0; i < NPLATE; i++)
        if (plate[i])
            for (size_t k = 0; k < (size_t) plate_nf * plate_w[i] * plate_h[i]; k++)
            {
                long v = plate[i][k] < 0 ? -(long) plate[i][k] : plate[i][k];
                if (v > m) m = v;
            }
    return (int) m;
}

/* the widest sum the last build made, before the shift stores it, in the sum's own units: for
 * graintest, which has to see that a sum fits the cell it goes into */
int fos_dev_test_plate_raw(void) { return (int) plate_raw; }

/* the width Darkrooms' own smallest print comes to on a frame of this crop and orientation, which is
 * what grain_resolve measures a print against, for graintest */
int fos_dev_test_grain_half_w(int crop_w, int crop_h, int portrait) { return grain_half_w(crop_w, crop_h, portrait); }

/* the strength the chain starts from for a stock, with no spread taken out of it, for graintest: the
 * absolute scale of the grain, which every other check here compares only against another draw
 * (#188, review) */
int fos_dev_test_grain_strength(float stock)
{
    return grain_strength(stock, 720, 720, 256, 0, 0, 0);
}

/* the grain alone, for graintest: h rows of w pixels of a print w_half pixels wide or wider (the
 * size Darkrooms' smallest print comes to), at the film stock's strength, on the flat grey given (no
 * picture about it), in clumps of sigma c (1/256 of a pixel). It goes through the strength the camera
 * draws with, so a law missing there cannot pass here (#188, review) */
void fos_dev_test_grain(uint8_t *o, int w, int h, int c, int w_half, float stock, int mono, int level)
{
    int q3, q2, q1, q0;
    grain_taps(c, &q3, &q2, &q1, &q0);
    int grain = grain_strength(stock, w, w_half, q3, q2, q1, q0);
    for (int y = 0; y < h; y++)
    {
        memset(o + 3 * y * w, level, 3 * w);
        finish_grain(o + 3 * y * w, w, w, 12345u, grain, mono, 0, y, q3, q2, q1, q0);
    }
}
#endif

/* row y of the print: vignette, halation, the film's table, grain */
static FOS_HOT __attribute__((noinline)) void stage_finish(struct fos_dev *d, int y)
{
    const int W = FOS_PRINT_W, H = FOS_PRINT_H;
    const struct fos_look *L = d->look;
    int pw = d->rows_axis_x ? d->ow : W, px0 = d->rows_axis_x ? d->ox0 : 0;
    if (y == 0)
    {
        /* vignette, as the lab: 1 - 0.12 r^2, r^2 = (x^2 + y^2) / 2 over
         * -1..1; the x and y parts, in 1/4096 */
        for (int x = 0; x < pw; x++) { float t = 2.0f * x / (pw - 1) - 1; d->vig_x[x] = (int16_t) (0.06f * t * t * 4096); }
        for (int k = 0; k < H; k++) { float t = 2.0f * k / (H - 1) - 1; d->vig_y[k] = (int16_t) (0.06f * t * t * 4096); }
        for (int x = 0; x < W; x++) glow_pos(x, GW, &d->gx[x], &d->fx[x]);
    }
    int hal[3];
    for (int c = 0; c < 3; c++) hal[c] = d->glow ? (int) (L->halation * L->hal_tint[c] * 256) : 0;
    /* the glow between the grid's two rows about this one, in 1/8 */
    int32_t grow[GW];
    if (d->glow)
    {
        uint8_t gy, fy;
        glow_pos(y, GH, &gy, &fy);
        const int32_t *g0 = d->glow + gy * GW, *g1 = g0 + GW;
        for (int j = 0; j < GW; j++) grow[j] = g0[j] * (8 - fy) + g1[j] * fy;
    }
    uint8_t *o = d->rgb + 3 * y * W;
    memset(o, 0, 3 * px0);
    memset(o + 3 * (px0 + pw), 0, 3 * (W - px0 - pw));
    finish_pos(d->lin + 3 * (y * W + px0), d->pos, pw, 4096 - d->vig_y[y], d->vig_x,
               d->glow ? grow : 0, d->gx + px0, d->fx + px0, hal, (int) (L->hal_thr * 4096));
    finish_lut(d->pos, o + 3 * px0, pw);
    int c = grain_clump(L, pw, grain_ref(d)), q3, q2, q1, q0;
    grain_taps(c, &q3, &q2, &q1, &q0);
    /* the clump is the print's own width's, as the enlargement's is: the screen print is only
     * FOS_PRINT_W wide on a landscape frame, and a portrait or cropped one is narrower still */
    int grain = grain_strength(L->grain, pw, grain_half_w(d->gref_w, d->gref_h, d->rows_axis_x), q3, q2, q1, q0);
    if (grain) finish_grain(o + 3 * px0, pw, pw, d->seed, grain, L->mono, px0, y, q3, q2, q1, q0);
}

/* the thumbnail: 6 x 6 boxes, a row of them at a time */
static void make_thumb(struct fos_dev *d)
{
    const int W = FOS_PRINT_W;
    int acc[FOS_THUMB_W * 3];
    for (int ty = 0; ty < FOS_THUMB_H; ty++)
    {
        memset(acc, 0, sizeof(acc));
        for (int j = 0; j < 6; j++)
        {
            const uint8_t *p = d->rgb + 3 * (ty * 6 + j) * W;
            for (int tx = 0; tx < FOS_THUMB_W; tx++, p += 18)
            {
                int *a = acc + 3 * tx;
                a[0] += p[0] + p[3] + p[6] + p[9] + p[12] + p[15];
                a[1] += p[1] + p[4] + p[7] + p[10] + p[13] + p[16];
                a[2] += p[2] + p[5] + p[8] + p[11] + p[14] + p[17];
            }
        }
        for (int i = 0; i < FOS_THUMB_W * 3; i++)
            d->thumb[3 * ty * FOS_THUMB_W + i] = (uint8_t) ((acc[i] * 455 + 8192) >> 14);   /* / 36 */
    }
}

/* ---- the date stamp */

/* The date as a compact camera's data back burns it into the corner of the
 * frame: '26 10 22 in orange seven-segment figures; white on a black and
 * white film, which has no orange to show (as M-Film for Sony prints it). Its mask at scale s (a
 * figure is 6 s wide and 11 s high), w x h, or NULL without a date. */
static uint8_t *stamp_mask(const char *when, int s, int *w, int *h)
{
    static const uint8_t digits[10] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };
    if (strlen(when) < 10) return 0;
    const char text[10] = { '\'', when[2], when[3], ' ', when[5], when[6], ' ', when[8], when[9], 0 };
    const int dw = 6 * s, dh = 11 * s, t = (3 * s + 1) / 2;
    int total = 0;
    for (const char *c = text; *c; c++) total += *c == ' ' ? 4 * s : *c == '\'' ? 3 * s : dw + 2 * s;
    total -= 2 * s;
    uint8_t *m = fos_port_alloc(total * dh);
    if (!m) return 0;
    memset(m, 0, total * dh);
    int x = 0;
    for (const char *c = text; *c; c++)
    {
        if (*c == ' ') { x += 4 * s; continue; }
        if (*c == '\'')
        {
            for (int y = 0; y < 3 * s; y++) memset(m + y * total + x, 255, t);
            x += 3 * s;
            continue;
        }
        int bits = *c >= '0' && *c <= '9' ? digits[*c - '0'] : 0;
        /* segments a..g: x, y, w, h */
        const int seg[7][4] = {
            { t / 2, 0, dw - 2 * (t / 2), t }, { dw - t, 0, t, dh / 2 + t / 2 }, { dw - t, dh / 2 - t / 2, t, dh - (dh / 2 - t / 2) },
            { t / 2, dh - t, dw - 2 * (t / 2), t }, { 0, dh / 2 - t / 2, t, dh - (dh / 2 - t / 2) }, { 0, 0, t, dh / 2 + t / 2 },
            { t / 2, (dh - t) / 2, dw - 2 * (t / 2), t } };
        for (int k = 0; k < 7; k++)
            if (bits >> k & 1)
                for (int y = seg[k][1]; y < seg[k][1] + seg[k][3] && y < dh; y++)
                    memset(m + y * total + x + seg[k][0], 255, seg[k][2]);
        x += dw + 2 * s;
    }
    *w = total; *h = dh;
    return m;
}

/* the stamp onto row y of a picture pw x ph, its pixels at rgb: bottom
 * right, in from the edges by a twentieth of the shorter side */
static void stamp_row(const uint8_t *mask, int mw, int mh, uint8_t *rgb, int pw, int ph, int y, int mono)
{
    int margin = (pw < ph ? pw : ph) / 20;
    int x0 = pw - margin - mw, y0 = ph - margin - mh;
    if (!mask || y < y0 || y >= y0 + mh || x0 < 0) return;
    const uint8_t *m = mask + (y - y0) * mw;
    for (int x = 0; x < mw; x++)
        if (m[x])
        {
            uint8_t *p = rgb + 3 * (x0 + x);
            if (mono) p[0] = p[1] = p[2] = 245;
            else { p[0] = 255; p[1] = 142; p[2] = 44; }
        }
}

static int stamp_scale(int pw, int ph)
{
    int s = ((pw < ph ? pw : ph) + 120) / 240;
    return s < 1 ? 1 : s;
}

/* ---- the bigger print */

/* glow_pos for a place between print lines (p may be a fraction) */
static void glow_pos_at(float p, int n, uint8_t *cell, uint8_t *frac)
{
    float tf = 2 * p - 3;
    int t = (int) (tf < 0 ? tf - 0.5f : tf + 0.5f);
    if (t < 0) { *cell = 0; *frac = 0; return; }
    int j = t >> 3;
    if (j >= n - 1) { *cell = (uint8_t) (n - 2); *frac = 8; return; }
    *cell = (uint8_t) j;
    *frac = (uint8_t) (t & 7);
}

/* its files open, its tables made; the picture then comes BIG_ROWS rows at a time */
static void big_begin(struct fos_dev *d)
{
    const int bw = d->bw, bh = d->bh;
    char msg[200];
    for (int x = 0; x < bw; x++) { float t = 2.0f * x / (bw - 1) - 1; d->bvig_x[x] = (int16_t) (0.06f * t * t * 4096); }
    for (int k = 0; k < bh; k++) { float t = 2.0f * k / (bh - 1) - 1; d->bvig_y[k] = (int16_t) (0.06f * t * t * 4096); }
    /* a column's place on the glow's grid, by where it is on the screen's print */
    const float sx0 = d->rows_axis_x ? (float) d->ox0 : 0, sw = d->rows_axis_x ? (float) d->ow : (float) FOS_PRINT_W;
    for (int x = 0; x < bw; x++) glow_pos_at(sx0 + (x + 0.5f) * sw / bw - 0.5f, GW, &d->bgx[x], &d->bfx[x]);
    if (d->jpeg[0])
    {
        char desc[48];
        snprintf(desc, sizeof(desc), "%s %s", fos_films[d->film].brand, fos_films[d->film].name);
        struct fos_jpeg_meta m = { d->when, desc, d->fstop };
        d->bjpeg = fos_jpeg_begin(d->jpeg, bw, bh, 92, &m);
        d->jpeg_made = 1;
        if (!d->bjpeg)
        {
            snprintf(msg, sizeof(msg), "dev: can't write %s", d->jpeg);
            fos_port_log(msg);
            d->bfail = 1;
        }
    }
    if (d->zoom[0])
    {
        d->bzoom = fos_port_open(d->zoom, 1);
        d->zoom_made = 1;
        uint8_t h[FOS_ZOOM_HEAD];
        memset(h, 0, sizeof(h));
        memcpy(h, "FOZ1", 4);
        h[4] = (uint8_t) bw; h[5] = (uint8_t) (bw >> 8);
        h[6] = (uint8_t) bh; h[7] = (uint8_t) (bh >> 8);
        if (d->bzoom && fos_port_write(d->bzoom, h, FOS_ZOOM_HEAD) != FOS_ZOOM_HEAD)
        {
            fos_port_close(d->bzoom);
            d->bzoom = 0;
            fos_port_remove(d->zoom);
        }
        if (!d->bzoom)
        {
            snprintf(msg, sizeof(msg), "dev: can't write %s", d->zoom);
            fos_port_log(msg);
        }
    }
    if (d->stamp) d->smask[1] = stamp_mask(d->when, stamp_scale(bw, bh), &d->sm_w[1], &d->sm_h[1]);
}

/* a finished row to the print's palette, as dither_rows: for the zoom file */
static FOS_HOT __attribute__((noinline)) void big_dither(struct fos_dev *d, const uint8_t *rgb, uint8_t *idx, int y)
{
    const int W = d->bw;
    const uint8_t *inv = d->inv;
    const uint8_t (*pal)[3] = d->pal;
    const int dir = y & 1 ? -1 : 1, st = 3 * dir;
    int16_t *cur = d->berr + ((y & 1) ? (W + 2) * 3 : 0);
    int16_t *nxt = d->berr + ((y & 1) ? 0 : (W + 2) * 3);
    memset(nxt, 0, (W + 2) * 3 * 2);
    const int x = dir > 0 ? 0 : W - 1;
    const uint8_t *p = rgb + 3 * x;
    uint8_t *o = idx + x;
    int16_t *c = cur + (x + 1) * 3, *n = nxt + (x + 1) * 3;
    for (int k = 0; k < W; k++, p += st, o += dir, c += st, n += st)
    {
        int r = p[0] + (c[0] >> 4), g = p[1] + (c[1] >> 4), b = p[2] + (c[2] >> 4);
        r = r < 0 ? 0 : r > 255 ? 255 : r;
        g = g < 0 ? 0 : g > 255 ? 255 : g;
        b = b < 0 ? 0 : b > 255 ? 255 : b;
        int cell = (r >> 3) << 10 | (g >> 3) << 5 | b >> 3;
        int i = inv[cell] ? inv[cell] - 1 : nearest(d, cell);
        *o = (uint8_t) (i + 1);
        const uint8_t *q = pal[i];
        int e = r - q[0];
        c[st] = (int16_t) (c[st] + e * 7); n[-st] = (int16_t) (n[-st] + e * 3); n[0] = (int16_t) (n[0] + e * 5); n[st] = (int16_t) (n[st] + e);
        e = g - q[1];
        c[st + 1] = (int16_t) (c[st + 1] + e * 7); n[1 - st] = (int16_t) (n[1 - st] + e * 3); n[1] = (int16_t) (n[1] + e * 5); n[st + 1] = (int16_t) (n[st + 1] + e);
        e = b - q[2];
        c[st + 2] = (int16_t) (c[st + 2] + e * 7); n[2 - st] = (int16_t) (n[2 - st] + e * 3); n[2] = (int16_t) (n[2] + e * 5); n[st + 2] = (int16_t) (n[st + 2] + e);
    }
}

/* row y of the big print into rgb: as stage_expose and stage_finish do a
 * row of the screen's, from its own sums, with the exposure and the glow
 * the screen's print found */
static FOS_HOT __attribute__((noinline)) void big_finish(struct fos_dev *d, int y, uint8_t *rgb)
{
    const int bw = d->bw, sh = d->bshift;
    const struct fos_look *L = d->look;
    const uint16_t *s = d->brow[y];
    uint32_t *t32 = d->b32;
    for (int i = 0; i < 3 * bw; i++) t32[i] = (uint32_t) s[i] << sh;
    int a, b;
    const uint16_t *ra, *rb;
    if (d->rows_axis_x) { a = d->bne_c[y]; b = d->bno_c[y]; ra = d->bne_r; rb = d->bno_r; }
    else { a = d->bne_r[y]; b = d->bno_r[y]; ra = d->bne_c; rb = d->bno_c; }
    expose_cam(d, t32, d->bcam, bw, a, b, ra, rb);
    expose_lin(d, d->bcam, d->blin, bw, 0, 0);
    int hal[3];
    for (int c = 0; c < 3; c++) hal[c] = d->glow ? (int) (L->halation * L->hal_tint[c] * 256) : 0;
    int32_t grow[GW];
    if (d->glow)
    {
        uint8_t gy, fy;
        glow_pos_at((y + 0.5f) * FOS_PRINT_H / d->bh - 0.5f, GH, &gy, &fy);
        const int32_t *g0 = d->glow + gy * GW, *g1 = g0 + GW;
        for (int j = 0; j < GW; j++) grow[j] = g0[j] * (8 - fy) + g1[j] * fy;
    }
    finish_pos(d->blin, d->bcam, bw, 4096 - d->bvig_y[y], d->bvig_x, d->glow ? grow : 0, d->bgx, d->bfx, hal,
               (int) (L->hal_thr * 4096));
    finish_lut(d->bcam, rgb, bw);
#ifdef FOS_FULL
    if (!wide_grain(d, L, rgb, bw, y))
#endif
    {
    int c = grain_clump(L, bw, grain_ref(d)), q3, q2, q1, q0;
    grain_taps(c, &q3, &q2, &q1, &q0);
    int grain = grain_strength(L->grain, bw, grain_half_w(d->gref_w, d->gref_h, d->rows_axis_x), q3, q2, q1, q0);
    if (grain) finish_grain(rgb, bw, bw, d->seed, grain, L->mono, 0, y, q3, q2, q1, q0);
    }
    stamp_row(d->smask[1], d->sm_w[1], d->sm_h[1], rgb, bw, d->bh, y, L->mono);
}

/* its next rows, to the JPEG and the zoom file */
static void big_rows(struct fos_dev *d)
{
    const int bw = d->bw, y0 = d->row, n = d->bh - y0 < BIG_ROWS ? d->bh - y0 : BIG_ROWS;
    /* eosr.24 diagnosis: every part of the first batches, then a batch in 16, in the log */
    const int batch = y0 / BIG_ROWS, fine = batch < 3, note = fine || batch < 12 || batch % 16 == 0;
    char m[80];
    int t0 = fos_port_ms();
    if (fine) { snprintf(m, sizeof(m), "enlarging rows %d..%d: finishing", y0, y0 + n - 1); crumb(d, m); }
    for (int i = 0; i < n; i++)
        big_finish(d, y0 + i, d->brgb + i * bw * 3);
    int t1 = fos_port_ms();
    if (fine) { snprintf(m, sizeof(m), "rows %d..%d finished in %d ms, to the JPEG", y0, y0 + n - 1, t1 - t0); crumb(d, m); }
    if (d->bjpeg) fos_jpeg_rows(d->bjpeg, d->brgb, bw * 3, n);
    int t2 = fos_port_ms();
    if (fine) { snprintf(m, sizeof(m), "rows %d..%d in the JPEG in %d ms, dithering", y0, y0 + n - 1, t2 - t1); crumb(d, m); }
    if (d->bzoom)
    {
        for (int i = 0; i < n; i++)
            big_dither(d, d->brgb + i * bw * 3, d->bidx + i * bw, y0 + i);
        if (fine) { snprintf(m, sizeof(m), "rows %d..%d dithered in %d ms, to the zoom file", y0, y0 + n - 1, fos_port_ms() - t2); crumb(d, m); }
        if (fos_port_write(d->bzoom, d->bidx, n * bw) != n * bw)
        {
            fos_port_log("dev: the zoom file couldn't all be written");
            fos_port_close(d->bzoom);
            d->bzoom = 0;
            fos_port_remove(d->zoom);       /* cut short: no zoom file rather than one with a part of the picture */
        }
    }
    if (note) { snprintf(m, sizeof(m), "rows %d..%d done in %d ms (finish %d)", y0, y0 + n - 1, fos_port_ms() - t0, t1 - t0); crumb(d, m); }
    d->row += n;
}

static void big_end(struct fos_dev *d)
{
    /* (a JPEG the card didn't take all of is removed: fos_jpeg_end) */
    if (d->bjpeg && !fos_jpeg_end(d->bjpeg))
    {
        char msg[200];
        snprintf(msg, sizeof(msg), "dev: can't write %s", d->jpeg);
        fos_port_log(msg);
        d->bfail = 1;
    }
    d->bjpeg = 0;
    if (d->bzoom) fos_port_close(d->bzoom);
    d->bzoom = 0;
    fos_port_free(d->glow); d->glow = 0;
    int f = d->big, size = d->bsize;
    big_free(d);
    d->big = f; d->bsize = size;        /* what was made (fos_dev_made) */
}

/* where the frame's time went, once it is through */
static void log_times(struct fos_dev *d)
{
    char msg[200];
    const int *t = d->ms;
    snprintf(msg, sizeof(msg), "dev: frame %d: read %d ms, expose %d, finish %d, jpeg %d, palette %d, big print %d (%d x %d), write %d",
             d->frame, t[ST_OPEN] + t[ST_DECODE], t[ST_KEY] + t[ST_EXPOSE] + t[ST_GLOW], t[ST_FINISH], t[ST_JPEG],
             t[ST_QUANT] + t[ST_DITHER], t[ST_BIG], d->big ? d->bw : 0, d->big ? d->bh : 0, t[ST_WRITE]);
    fos_port_log(msg);
    if (d->small == 2)
    {
        /* which raw and which decoder made the print, and what that took */
        snprintf(msg, sizeof(msg), "dev: frame %d: from the small raw (trak%d) by Canon's decoder: read %d ms, decode %d us, "
                 "rows unpacked %ld ms, demosaiced into the print %ld ms", d->frame, d->sm_trak - 1, d->sm_read_ms, d->sm_dec_us,
                 d->us_row / 1000, d->us_scatter / 1000);
        fos_port_log(msg);
    }
    else if (d->full_hw)
    {
        snprintf(msg, sizeof(msg), "dev: frame %d: the full raw by Canon's decoder: read %d ms, decode %d us, "
                 "rows copied and unpacked %ld ms, into the print %ld ms", d->frame, d->sm_read_ms, d->sm_dec_us,
                 d->us_row / 1000, d->us_scatter / 1000);
        fos_port_log(msg);
    }
    else if (d->crx_reads)
    {
        snprintf(msg, sizeof(msg), "dev: frame %d: from the %s raw by M-Film's decoder: %ld ms (card reads in it: %d ms)",
                 d->frame, d->small ? "small" : "full", d->us_row / 1000, d->crx_read_ms);
        fos_port_log(msg);
    }
    if (d->crx_reads && d->small != 2 && !d->full_hw)
    {
        snprintf(msg, sizeof(msg), "dev: frame %d: the CR3 decoder read the card %d times (%d KB at a time), %d ms of the read time above",
                 d->frame, d->crx_reads, d->crx_buf / 1024, d->crx_read_ms);
        fos_port_log(msg);
        snprintf(msg, sizeof(msg), "dev: frame %d: of the decode, the CR3 rows took %ld ms (card reads in them: %d), %sinto the print %ld ms",
                 d->frame, d->us_row / 1000, d->crx_read_ms, d->small ? "demosaiced " : "", d->us_scatter / 1000);
        fos_port_log(msg);
    }
}

static int dev_step(struct fos_dev *d, int budget_ms);

/* The camera may run the work in a task of its own, at a higher priority than the one that draws (Canon's
 * tasks took two thirds of the time of a frame on the EOS R): fos_port_heavy runs fn(arg) there and returns
 * when it is done; by default (the desktop) it runs it here. fos_port_yield gives the camera's other tasks
 * a moment, now and then, for the high priority's sake. */
__attribute__((weak)) void fos_port_heavy(void (*fn)(void *), void *arg) { fn(arg); }
__attribute__((weak)) void fos_port_yield(void) {}
__attribute__((weak)) int fos_port_us(void) { return (int) ((unsigned) fos_port_ms() * 1000u); }   /* wraps, as the camera's: only differences are read */

struct step_job { struct fos_dev *d; int budget_ms, p; };

static void step_job(void *arg)
{
    struct step_job *j = arg;
    struct fos_dev *d = j->d;
    int was = d->stage;
    d->t_mark = fos_port_ms();
    d->t_stage = d->stage;
    j->p = dev_step(d, j->budget_ms);
    int now = fos_port_ms();
    if (d->t_stage < ST_COUNT) d->ms[d->t_stage] += now - d->t_mark;
    if (d->stage == ST_DONE && was != ST_DONE) log_times(d);
}

int fos_dev_step(struct fos_dev *d, int budget_ms)
{
    if (!d) return -1;
    struct step_job j = { d, budget_ms, -1 };
    fos_port_heavy(step_job, &j);
    return j.p;
}

static int dev_step(struct fos_dev *d, int budget_ms)
{
    int t0 = fos_port_ms(), cap = fos_port_dev_cap(), slices = 0, t_yield = t0;
    const int W = FOS_PRINT_W, H = FOS_PRINT_H, N = W * H;
    for (;;)
    {
        int now = fos_port_ms();
        if (d->t_stage < ST_COUNT) d->ms[d->t_stage] += now - d->t_mark;
        d->t_mark = now;
        d->t_stage = d->stage;
        if (!((now - t0 < budget_ms || d->stage == ST_OPEN) && (!cap || slices++ < cap))) break;
        if (now - t_yield >= 40) { fos_port_yield(); t_yield = fos_port_ms(); }
        switch (d->stage)
        {
            case ST_OPEN:
                if (!tables_ready()) return fail_mem(d, (int) sizeof(*tab));
                d->f = fos_port_open(d->cr2, 0);
                if (!d->f) return fail(d, /* i18n: xs */ N_("can't open the RAW file"));
                d->file_at = -1;
                fos_port_log("dev: open: file opened");        /* where the camera froze in eosr.15/16: breadcrumbs */
                {
                    uint8_t sig[12];
                    int cr3 = read_at(d, 0, sig, 12) && !memcmp(sig + 4, "ftyp", 4) && !memcmp(sig + 8, "crx ", 4);
                    if (cr3 ? parse_cr3(d) < 0 : (parse_tiff(d) < 0 || parse_ljpeg(d) < 0)) return -1;
                    fos_port_log("dev: open: headers read");
                    if (cr3 && d->crx && !d->small) full_hw(d);     /* before setup_maps takes the big print's memory */
                    if (setup_maps(d) < 0) return -1;
                    fos_port_log("dev: open: maps made");
                }
                {
                    char msg[320];
                    const char *name = strrchr(d->cr2, '/');
                    snprintf(msg, sizeof(msg), "dev: %s raw %dx%d (ljpeg %dx%d, %d comps, %d bits) slices %d x %d + %d, "
                             "picture %d,%d %dx%d, black cols %d..%d, orientation %d",
                             name ? name + 1 : d->cr2, d->raw_w, d->raw_h, d->wide, d->high, d->clrs, d->bits,
                             d->slices[0], d->slices[1], d->slices[2], d->crop_l, d->crop_t, d->crop_w, d->crop_h,
                             d->ob_l, d->ob_r, d->orient);
                    fos_port_log(msg);
                }
                if (d->crx)
                {
                    /* a CR3's rows come from its decoder, not from this buffer; the small raw's are 2 columns wider than the
                     * picture, and three of them at a time (small_bin's ring) */
                    int rw = d->src_w > d->raw_w ? d->src_w : d->raw_w;
                    if (d->small) rw *= 3;
                    d->crxrow = fos_port_alloc(rw * 2);
                    if (!d->crxrow) return fail_mem(d, rw * 2);
                    if (d->small) small_hw(d);
                }
                else
                {
                    hw_try(d);                                  /* Canon's own decoder, a CR2's lossless JPEG only */
                    d->buf = fos_port_alloc(CHUNK + 16);
                    if (!d->buf) return fail_mem(d, CHUNK + 16);
                }
                d->bp = d->be = d->buf;
                d->safe = d->buf;               /* the first read fills it */
                d->ff = 0;
                d->stage = ST_DECODE;
                break;
            case ST_DECODE:
                /* the film's table first */
                if (!table_load(d->look, d->film))
                {
                    char msg[240];
                    snprintf(msg, sizeof(msg), "dev: no colour table for %s: %s/LOOK%02d.LUT is missing or was made for another "
                             "version of this film (the tables come in the zip's ML/DARKROOM)", d->look->key,
                             cache_dir[0] ? cache_dir : "(no table directory)", d->film);
                    fos_port_log(msg);
                    return fail(d, /* i18n: xs */ N_("no colour table for this film on the card"));
                }
                decode(d, 1 << 14);
                {
                    /* a line every 5 s: where a freeze on the camera came (eosr.17), and how fast it went */
                    static int t_plog;
                    int t = fos_port_ms();
                    if (t - t_plog >= 5000)
                    {
                        char pm[64];
                        snprintf(pm, sizeof(pm), "dev: decoding %d%%", (int) (d->done / (d->total / 100 + 1)));
                        fos_port_log(pm);
                        t_plog = t;
                    }
                }
                if (d->done >= d->total)
                {
                    hw_end(d);
                    small_release(d);
                    crumb(d, "decoded, closing the CR3");
                    if (d->big) big_flush(d);           /* a portrait print's last columns */
                    if (d->big) big_guards(d, "after decoding");
#ifdef FOS_FULL
                    if (d->big == 1) big_demosaic(d);
#endif
                    fos_port_close(d->f);
                    d->f = 0;
                    fos_port_free(d->buf); d->buf = 0;
                    if (d->crx) { fos_crx_close(d->crx); d->crx = 0; }
                    fos_port_free(d->crxrow); d->crxrow = 0;
                    crumb(d, "CR3 closed");
                    d->rgb = fos_port_alloc(N * 3);
                    if (!d->rgb) return fail_mem(d, N * 3);
                    {
                        char m[96];
                        snprintf(m, sizeof(m), "screen print's memory at %lx (%d KB)", (unsigned long) (uintptr_t) d->rgb, N * 3 / 1024);
                        crumb(d, m);
                    }
#ifdef FOS_DEV_TEST
                    /* FOS_BARE: the film stock's table and nothing else of its
                     * look: no glow round the highlights and no grain. For the
                     * measuring command's made-up film, which has neither, so
                     * the darkroom can land on its "scan" (films/madeup.py). A
                     * real film stock is measured with both on. (Here, once
                     * the table is in: it is found by the look's own numbers.) */
                    if (getenv("FOS_BARE"))
                    {
                        static struct fos_look bare;
                        bare = *d->look;
                        bare.halation = 0;
                        bare.grain = 0;
                        d->look = &bare;
                    }
#endif
                    if (d->look->halation > 0)
                    {
                        d->glow = fos_port_alloc(GW * GH * 4);
                        if (d->glow) memset(d->glow, 0, GW * GH * 4);
                    }
                    crumb(d, d->glow ? "glow's memory taken" : "no glow");
                    setup_colour(d);
                    crumb(d, "colour set up");
                    d->stage = ST_KEY;
                    return progress(d);         /* the latent image can be read once more */
                }
                break;
            case ST_KEY:
                crumb(d, "key");
                stage_key(d);
                crumb(d, "exposing");
                d->stage = ST_EXPOSE;
                d->row = 0;
                break;
            case ST_EXPOSE:
                stage_expose(d, d->row, d->row + 8);
                d->row += 8;
                if (d->row >= H) { d->stage = d->glow ? ST_GLOW : ST_FINISH, d->row = 0; crumb(d, "exposed"); }
                break;
            case ST_GLOW:
                stage_glow(d);
                crumb(d, "glow done");
                d->stage = ST_FINISH;
                d->row = 0;
                break;
            case ST_FINISH:
                if (d->row == 0) crumb(d, "finishing");
                stage_finish(d, d->row);
                if (++d->row == H)
                {
                    crumb(d, "finished");
                    if (d->stamp)
                    {
                        /* the date, on the picture (a portrait frame's is the middle of the print) */
                        int pw = d->rows_axis_x ? d->ow : W, px0 = d->rows_axis_x ? d->ox0 : 0;
                        d->smask[0] = stamp_mask(d->when, stamp_scale(pw, H), &d->sm_w[0], &d->sm_h[0]);
                        for (int y = 0; y < H; y++)
                            stamp_row(d->smask[0], d->sm_w[0], d->sm_h[0], d->rgb + 3 * (y * W + px0), pw, H, y, d->look->mono);
                    }
                    make_thumb(d);
                    fos_port_free(d->sums); d->sums = 0; d->lin = 0;
                    /* the bigger print comes after the palette, which its zoom file is in; it is the JPEG then */
                    if (!d->big) { fos_port_free(d->glow); d->glow = 0; }
                    d->stage = d->big ? ST_QUANT : d->jpeg[0] ? ST_JPEG : ST_QUANT;
                }
                break;
            case ST_JPEG:
            {
                /* the picture only: a portrait frame without the print's sides */
                int x0 = d->rows_axis_x ? d->ox0 : 0, w = d->rows_axis_x ? d->ow : W;
                char desc[48];
                snprintf(desc, sizeof(desc), "%s %s", fos_films[d->film].brand, fos_films[d->film].name);
                struct fos_jpeg_meta m = { d->when, desc, d->fstop };
                d->jpeg_made = 1;
                if (!fos_jpeg_write(d->jpeg, d->rgb + 3 * x0, 3 * W, w, H, 92, &m))
                {
                    char msg[200];
                    snprintf(msg, sizeof(msg), "dev: can't write %s", d->jpeg);
                    fos_port_log(msg);
                }
                d->stage = ST_QUANT;
                break;
            }
            case ST_QUANT:
                crumb(d, "palette");
                if (!quant_alloc(d)) return fail_mem(d, 32768 * 5 + FOS_PRINT_W * FOS_PRINT_H);
                d->stage = ST_DITHER;
                d->row = 0;
                break;
            case ST_DITHER:
                dither_rows(d, d->row, d->row + 8);
                d->row += 8;
                if (d->row >= H) d->stage = d->big ? ST_BIG : ST_WRITE, d->row = -1;
                break;
            case ST_BIG:
                if (d->row < 0)
                {
                    big_guards(d, "before enlarging");
                    crumb(d, "enlarging");
                    big_begin(d);
                    crumb(d, "enlarging begun");
                    d->row = 0;
                    break;
                }
                {
                    int q0 = d->row * 4 / d->bh;
                    big_rows(d);
                    if (d->row < d->bh && d->row * 4 / d->bh != q0)
                    {
                        char m[48];
                        snprintf(m, sizeof(m), "enlarged %d of %d rows", d->row, d->bh);
                        crumb(d, m);
                    }
                }
                if (d->row >= d->bh)
                {
                    crumb(d, "enlarged, closing the JPEG");
                    big_end(d);
                    crumb(d, "big print done");
                    d->stage = ST_WRITE;
                }
                break;
            case ST_WRITE:
                if (!write_print(d->print, d->film, d->frame, d->when, d->fstop, d->pal, d->npal, d->idx, d->thumb,
                                 d->rows_axis_x ? d->ox0 : 0, d->rows_axis_x ? d->ow : W))
                    return fail(d, /* i18n: xs */ N_("can't write the print"));
                d->stage = ST_DONE;
                return 1000;
            case ST_DONE:
                return 1000;
            default:
                return -1;
        }
    }
    return progress(d);
}

/* ---------------------------------------------------------------- the contact sheet */

int fos_dev_sheet(const char *sheet, int film, const char *const *prints, int frames)
{
    struct fos_dev *d = fos_dev_start("", sheet, film, 0, "", "");
    if (!d) return 0;
    const int W = FOS_PRINT_W, H = FOS_PRINT_H;
    d->rgb = fos_port_alloc(W * H * 3);
    uint8_t *thumb = fos_port_alloc(FOS_THUMB_W * FOS_THUMB_H * 3);
    if (!d->rgb || !thumb) { fos_port_free(thumb); fos_dev_free(d); return 0; }
    /* strips of six frames on black, each frame inset by its rebate */
    memset(d->rgb, 0, W * H * 3);
    if (frames > FOS_SHEET_MAX) frames = FOS_SHEET_MAX;     /* no more fit: past them, out of d->rgb */
    int rows = (frames + 5) / 6;
    int y0 = (H - rows * FOS_THUMB_H) / 2, got = 0;
    for (int i = 0; i < frames; i++)
    {
        if (!prints[i] || !fos_print_thumb(prints[i], thumb)) continue;
        int cx = (i % 6) * FOS_THUMB_W + FOS_SHEET_FX, cy = y0 + (i / 6) * FOS_THUMB_H + FOS_SHEET_FY;
        for (int y = 0; y < FOS_SHEET_FH; y++)
            for (int x = 0; x < FOS_SHEET_FW; x++)
            {
                int sx = x * FOS_THUMB_W / FOS_SHEET_FW, sy = y * FOS_THUMB_H / FOS_SHEET_FH;
                memcpy(d->rgb + 3 * ((cy + y) * W + cx + x), thumb + 3 * (sy * FOS_THUMB_W + sx), 3);
            }
        /* the roll's own thumbnail: its first frame with a print, not black when frame 1 has none (#270) */
        if (!got++) memcpy(d->thumb, thumb, sizeof(d->thumb));
    }
    fos_port_free(thumb);
    int ok = quant_alloc(d);
    if (ok)
    {
        dither_rows(d, 0, H);
        ok = write_print(sheet, film, 0, "", "", d->pal, d->npal, d->idx, d->thumb, 0, W);
    }
    fos_dev_free(d);
    return ok;
}

/* ---------------------------------------------------------------- the latent image */

/* where print pixel (px, py) comes from on the sensor: its middle */
static void raw_of(const struct fos_dev *d, int px, int py, int *rx, int *ry)
{
    int rlen, clen, a, b;
    if (d->rows_axis_x) { rlen = d->ow; clen = d->oh; a = px - d->ox0; b = py; }
    else { rlen = d->oh; clen = d->ow; a = py; b = px; }
    if (d->orient == 6 || d->orient == 3) a = rlen - 1 - a;
    if (d->orient == 8 || d->orient == 3) b = clen - 1 - b;
    *ry = d->crop_t + (int) ((long) (2 * a + 1) * d->crop_h / (2 * rlen));
    *rx = d->crop_l + (int) ((long) (2 * b + 1) * d->crop_w / (2 * clen));
}

int fos_dev_preview(const struct fos_dev *d, uint8_t *lum, int w, int h)
{
    if (!d || (d->stage != ST_DECODE && d->stage != ST_KEY) || !d->sums) return 0;
    const int W = FOS_PRINT_W, H = FOS_PRINT_H;
    for (int ty = 0; ty < h; ty++)
    {
        int py = (2 * ty + 1) * H / (2 * h);
        for (int tx = 0; tx < w; tx++)
        {
            int px = (2 * tx + 1) * W / (2 * w);
            uint8_t *o = &lum[ty * w + tx];
            *o = 255;                               /* blank paper */
            if (d->rows_axis_x && (px < d->ox0 || px >= d->ox0 + d->ow)) continue;
            int rx, ry;
            raw_of(d, px, py, &rx, &ry);
            int reached = d->done >= d->total || rx < d->sx0 || (rx < d->sx0 + d->sw && ry < d->sy);
            if (!reached) continue;
            /* green, roughly exposed: enough to see the picture come */
            int xr = d->rows_axis_x ? px - d->ox0 : py, xc = d->rows_axis_x ? py : px;
            int n = d->ne_r[xr] * d->no_c[xc] + d->no_r[xr] * d->ne_c[xc];
            if (!n) continue;
            int g = (int) (d->sums[3 * (py * W + px) + 1] / n) - 2048;
            int v = g <= 0 ? 0 : g >= 2900 ? 4096 : g * 4096 / 2900;
            *o = (uint8_t) (fos_isqrt((unsigned) v * 16) * 255 / 256);
        }
    }
    return 1;
}

#ifdef FOS_FULL
/* A computer's build only (mfdark --list-json): the film's table in the table folder, without
 * developing anything. 1: there, whole, and made for this film's look; -1: made for another look
 * (another version of the film: develop says "no colour table"); 0: no file; -2: not a table, or
 * cut short. The camera only finds out when it develops (table_load) */
int fos_dev_table_state(int film)
{
    if (film < 0 || film >= fos_nfilms) return 0;
    void *fp = lut_file(film, 0);
    if (!fp) return 0;
    uint8_t h[8], buf[4096];
    int head = fos_port_read(fp, h, 8) == 8 && !memcmp(h, "FOL1", 4), got = 0, n;
    int same = head && u32le(h + 4) == look_hash(fos_look_of(fos_films[film].key));
    while (head && (n = fos_port_read(fp, buf, sizeof(buf))) > 0) got += n;
    fos_port_close(fp);
    if (!head || got < NGRID * 3) return -2;
    return same ? 1 : -1;
}
#endif

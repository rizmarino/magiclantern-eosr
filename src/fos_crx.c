/* fos_crx: row-by-row decoder for Canon CRX (CR3) "plain RAW" (imageLevels == 0)
 * images, as the EOS R writes them.
 *
 * Derived from LibRaw's src/decoders/crx.cpp (Copyright (C) 2018-2019 Alexey
 * Danilchenko, Copyright (C) 2019 Alex Tutubalin, LibRaw LLC; licensed under
 * LGPL 2.1 or CDDL 1.0), itself based on the CRX format as reverse engineered
 * there from Canon's files. This port is distributed under GPL-2.0 with the
 * rest of the repository.
 *
 * What it does: a levels==0, encType==0, 4-plane CRX image is a set of tiles;
 * each tile has 4 planes (the R, G1, G2, B quarter-resolution planes, in CFA
 * positions given by cfaLayout), each plane one independent Golomb/Rice coded
 * bitstream with a line predictor and no wavelet. LibRaw decodes a plane of
 * the whole image at a time into a full frame. Here one line of every
 * (tile, plane) of the current tile row is decoded in lockstep, when raw row
 * 2r is asked for, and raw rows 2r and 2r+1 are served from those lines. Per
 * (tile, plane) the memory is a 4 KB read buffer, two lines of width+2 int32
 * (swapped by pointer), and a third line of width int32 for the bands that do
 * not code a "partial" first subband.
 *
 * Not supported (rejected with an error rather than guessed at): imageLevels
 * > 0 (the wavelet C-RAW / lossy modes), encType != 0, nPlanes != 4, the
 * version 0x200 quantisation-parameter data that only the wavelet path can
 * use, and empty (dataSize == 0) bands.
 *
 * LibRaw's decoder gets its zero-initialised line buffers from calloc; we
 * memset them at the start of every tile (the "partial" rounded top-line
 * decoder reads lineBuf1[1] before writing it once, so this matters).
 */
#include "fos_crx.h"
#include <string.h>

/* The whole decoder at -O3. The film OS module is built -Os, which leaves the decoder's small per-sample functions
 * (symbol_l1, read_code, get_zeros, get_bits, predict_k: three quarters of a frame's time on a PC) as calls, six or so
 * for every one of 31 million samples; eosr.14-18: ~28 s of a 42 s frame. (eosr.15/16 had this and froze, but so did
 * eosr.17 without it, at priority 0x12: that was the cause.) */
#ifdef __ARM__
#pragma GCC optimize("O3")
#endif

/* the camera's fos.h declares these; so do we, so this file stands alone */
void *fos_port_alloc(int size);
void fos_port_free(void *p);

#define BUF_SIZE 32768          /* the smallest a band reads at a time, and the header's window: was 4096, when on the
                         * camera 6,500+ small reads took ~2 min a frame (2026-11-28) */
#define BUF_BIG  65536          /* what a band reads at a time when the camera has the memory: a read took ~18 ms
                         * whatever its size (4 KB, 32 KB: eosr.5-13; 64 KB: 16 ms), so the fewer the better */
#define MAX_K 24                /* sanity limit of the Golomb parameter (valid streams use <= 16) */

/* wrapping integer arithmetic: LibRaw relies on it, and it keeps garbage input free of UB */
#define ADD(a, b) ((int32_t)((uint32_t)(a) + (uint32_t)(b)))
#define SUB(a, b) ((int32_t)((uint32_t)(a) - (uint32_t)(b)))
#define MUL(a, b) ((int32_t)((uint32_t)(a) * (uint32_t)(b)))
#define SHL1(a) ((int32_t)((uint32_t)(a) << 1))
static int32_t iabs(int32_t x)
{
    return x < 0 ? (int32_t)(0u - (uint32_t)x) : x;
}

static const uint32_t JS[32] = {1,    1,    1,     1,     2,     2,     2,      2,      4,      4,     4,
                                4,    8,    8,     8,     8,     0x10,  0x10,   0x20,   0x20,   0x40,  0x40,
                                0x80, 0x80, 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 0x8000};
static const uint32_t J[32] = {0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,    2,    3,    3,    3,    3,
                               4, 4, 5, 5, 6, 6, 7, 7, 8, 9, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};

/* CFA layout -> plane index at [row parity][col parity] (LibRaw's crxSetupImageData outBufs) */
static const uint8_t cfa_map[4][2][2] = {
    {{0, 1}, {2, 3}},   /* R G / G B */
    {{1, 0}, {3, 2}},   /* G R / B G */
    {{2, 3}, {0, 1}},   /* G B / R G */
    {{3, 2}, {1, 0}},   /* B G / G R */
};

struct tileplane       /* what the mdat header says about one plane of one tile */
{
    uint32_t off;      /* bitstream offset from data_off */
    uint32_t size;
    uint8_t partial;   /* comp->supportsPartial */
    uint8_t mask;      /* roundedBitsMask: 0, 1, 2 or 4 */
};

struct band            /* decoding state of one (tile, plane) */
{
    struct fos_crx *c;
    /* bitstream */
    uint32_t foff;     /* file offset of buf[0] */
    uint32_t remain;   /* bytes of the stream not yet read into buf */
    uint32_t pos, size;
    uint32_t bitData;
    int32_t bitsLeft;
    int err;
    /* line decoder */
    int32_t width, height, curLine;
    int32_t roundedBitsMask, roundedBits;
    int32_t sParam, kParam;
    int partial;
    int32_t *p;        /* two lines of width+2, then (non partial) one line of width */
    int32_t *lb0, *lb1, *lb2;
    uint8_t *buf;      /* c->bufsize bytes */
};

struct fos_crx
{
    fos_crx_read_fn rd;
    void *ctx;
    unsigned data_off, data_len;
    int w, h;          /* raw frame */
    int pw, ph;        /* plane size = raw / 2 */
    int tw, th;        /* tile size in plane samples (the last tile column / row is smaller) */
    int tcols, trows;
    int nbits, cfa;
    int row;           /* next raw row to deliver */
    int cur_trow;      /* tile row the bands are set up for, -1 at start */
    int failed;
    uint32_t bufsize;  /* what each band reads from the file at a time */
    struct tileplane *tp;   /* [tile][plane] */
    struct band **bands;    /* [tile column][plane] of the current tile row */
};

static uint32_t be16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t be32(const uint8_t *p) { return (be16(p) << 16) | be16(p + 2); }

/* ----------------------------------------------------------- bitstream */

static void fill(struct band *b)
{
    if (b->pos >= b->size && b->remain)
    {
        struct fos_crx *c = b->c;
        uint32_t n = b->remain < c->bufsize ? b->remain : c->bufsize;
        b->pos = 0;
        b->foff += b->size;
        if (c->rd(c->ctx, b->foff, b->buf, (int)n) != (int)n)
        {
            b->err = 1;
            b->size = 0;
            b->remain = 0;
            return;
        }
        b->size = n;
        b->remain -= n;
    }
}

static int clz32(uint32_t x)   /* x != 0: index of the highest set bit (LibRaw's _BitScanReverse) */
{
#if defined(__GNUC__)
    return 31 - __builtin_clz(x);
#else
    int n = 0;
    while (x >>= 1) n++;
    return n;
#endif
}

static uint32_t rd32(const uint8_t *p)   /* big endian word, any alignment */
{
    return be32(p);
}

/* number of zero bits before the next 1 bit, which is consumed */
static int get_zeros(struct band *b)
{
    int nz;
    uint64_t next = 0;
    int32_t result = 0;

    if (b->err) return 0;
    if (b->bitData)
    {
        nz = clz32(b->bitData);
        result = 31 - nz;
        b->bitData = (uint32_t)(((uint64_t)b->bitData << (32 - nz)) & 0xffffffffu);
        b->bitsLeft -= 32 - nz;
    }
    else
    {
        uint32_t bitsLeft = (uint32_t)b->bitsLeft;
        for (;;)
        {
            while (b->pos + 4 <= b->size)
            {
                next = rd32(b->buf + b->pos);
                b->pos += 4;
                fill(b);
                if (next)
                {
                    nz = clz32((uint32_t)next);
                    result = (int32_t)(bitsLeft + 31 - nz);
                    b->bitData = (uint32_t)((next << (32 - nz)) & 0xffffffffu);
                    b->bitsLeft = nz;
                    return result;
                }
                bitsLeft += 32;
            }
            if (b->size < b->pos + 1)
            {
                b->err = 1;     /* ran out of data */
                return 0;
            }
            next = b->buf[b->pos++];
            fill(b);
            if (next) break;
            bitsLeft += 8;
        }
        nz = clz32((uint32_t)next);
        result = (int32_t)(bitsLeft + 7 - nz);
        b->bitData = (uint32_t)((next << (32 - nz)) & 0xffffffffu);
        b->bitsLeft = nz;
    }
    return result;
}

static uint32_t get_bits(struct band *b, int bits)   /* 1 <= bits <= MAX_K */
{
    int bitsLeft = b->bitsLeft;
    uint32_t bitData = b->bitData;
    uint32_t nextWord, result;

    if (b->err) return 0;
    if (bitsLeft < bits)
    {
        if (b->pos + 4 <= b->size)
        {
            nextWord = rd32(b->buf + b->pos);
            b->pos += 4;
            fill(b);
            b->bitsLeft = 32 - (bits - bitsLeft);
            result = ((nextWord >> bitsLeft) | bitData) >> (32 - bits);
            b->bitData = nextWord << (bits - bitsLeft);
            return result;
        }
        do
        {
            uint32_t nextByte;
            if (b->pos >= b->size)
            {
                b->err = 1;     /* ran out of data */
                return 0;
            }
            bitsLeft += 8;
            nextByte = b->buf[b->pos++];
            fill(b);
            bitData |= nextByte << (32 - bitsLeft);
        } while (bitsLeft < bits);
    }
    result = bitData >> (32 - bits);
    b->bitData = bitData << bits;
    b->bitsLeft = bitsLeft - bits;
    return result;
}

/* ------------------------------------------------------- line decoders */

static int32_t predict_k(int32_t prevK, int32_t bitCode, int32_t maxVal)
{
    int32_t k = prevK - (bitCode < (1 << prevK >> 1)) + ((bitCode >> prevK) > 2) + ((bitCode >> prevK) > 5);
    return !maxVal || k < maxVal ? k : maxVal;
}

/* one Golomb/Rice coded value, with LibRaw's escape (>= 41 zeros -> 21 raw bits) */
static uint32_t read_code(struct band *b)
{
    uint32_t code;
    if (b->kParam < 0 || b->kParam > MAX_K)
    {
        b->err = 1;
        return 0;
    }
    code = (uint32_t)get_zeros(b);
    if (code >= 41)
        code = get_bits(b, 21);
    else if (b->kParam)
        code = get_bits(b, b->kParam) | (code << b->kParam);
    return code;
}

static int32_t unfold(uint32_t code)   /* -(code & 1) ^ (code >> 1) */
{
    return -(int32_t)(code & 1) ^ (int32_t)(code >> 1);
}

/* the run-length part shared by all decoders: after a 1 bit, extend the run
 * while 1 bits follow, then add J bits. Returns nSyms or -1 */
static int read_run(struct band *b, int length, int *clamped)
{
    int nSyms = 0;
    *clamped = 0;
    if (get_bits(b, 1))
    {
        nSyms = 1;
        while (get_bits(b, 1))
        {
            nSyms += (int)JS[b->sParam];
            if (nSyms > length)
            {
                nSyms = length;
                break;
            }
            if (b->sParam < 31) ++b->sParam;
            if (nSyms == length) break;
        }
        if (nSyms < length)
        {
            if (J[b->sParam]) nSyms += (int)get_bits(b, (int)J[b->sParam]);
            if (b->sParam > 0) --b->sParam;
            if (nSyms > length) return -1;
        }
    }
    return nSyms;
}

static void symbol_l1(struct band *b, int doMedian, int notEOL)
{
    uint32_t bitCode;
    if (doMedian)
    {
        int32_t symb[4];
        int32_t delta = SUB(b->lb0[1], b->lb0[0]);
        symb[2] = b->lb1[0];
        symb[0] = symb[1] = ADD(delta, symb[2]);
        symb[3] = b->lb0[1];
        b->lb1[1] = symb[(((b->lb0[0] < b->lb1[0]) ^ (delta < 0)) << 1) + ((b->lb1[0] < b->lb0[1]) ^ (delta < 0))];
    }
    else
        b->lb1[1] = b->lb0[1];

    bitCode = read_code(b);
    b->lb1[1] = ADD(b->lb1[1], unfold(bitCode));

    if (notEOL)
    {
        int32_t nextDelta = SHL1(SUB(b->lb0[2], b->lb0[1]));
        bitCode = (bitCode + (uint32_t)iabs(nextDelta)) >> 1;
        ++b->lb0;
    }
    b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
    ++b->lb1;
}

static int decode_line(struct band *b)
{
    int length = b->width, clamped;

    b->lb1[0] = b->lb0[1];
    for (; length > 1; --length)
    {
        if (b->lb1[0] != b->lb0[1] || b->lb1[0] != b->lb0[2])
            symbol_l1(b, 1, 1);
        else
        {
            int nSyms = read_run(b, length, &clamped);
            if (nSyms < 0) return -1;
            if (nSyms)
            {
                length -= nSyms;
                b->lb0 += nSyms;
                while (nSyms-- > 0)
                {
                    b->lb1[1] = b->lb1[0];
                    ++b->lb1;
                }
            }
            if (length > 0) symbol_l1(b, 0, length > 1);
        }
    }
    if (length == 1) symbol_l1(b, 1, 0);
    b->lb1[1] = ADD(b->lb1[0], 1);
    return 0;
}

static void symbol_l1_rounded(struct band *b, int doSym, int doCode)
{
    int32_t sym = b->lb0[1], code;
    uint32_t bitCode;

    if (doSym)
    {
        int32_t symb[4];
        int32_t deltaH = SUB(b->lb0[1], b->lb0[0]);
        symb[2] = b->lb1[0];
        symb[0] = symb[1] = ADD(deltaH, symb[2]);
        symb[3] = b->lb0[1];
        sym = symb[(((b->lb0[0] < b->lb1[0]) ^ (deltaH < 0)) << 1) + ((b->lb1[0] < b->lb0[1]) ^ (deltaH < 0))];
    }
    bitCode = read_code(b);
    code = unfold(bitCode);
    b->lb1[1] = ADD(ADD(MUL(MUL(b->roundedBitsMask, 2), code), code >> 31), sym);

    if (doCode)
    {
        if (b->lb0[2] > b->lb0[1])
            code = SUB(ADD(SUB(b->lb0[2], b->lb0[1]), b->roundedBitsMask), 1) >> b->roundedBits;
        else
            code = -(ADD(SUB(b->lb0[1], b->lb0[2]), b->roundedBitsMask) >> b->roundedBits);
        b->kParam = predict_k(b->kParam, (int32_t)((bitCode + 2u * (uint32_t)iabs(code)) >> 1), 15);
    }
    else
        b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
    ++b->lb1;
}

static int decode_line_rounded(struct band *b)
{
    int valueReached = 0, clamped;
    int32_t length = b->width;

    b->lb0[0] = b->lb0[1];
    b->lb1[0] = b->lb0[1];

    for (; length > 1; --length)
    {
        if (iabs(SUB(b->lb0[2], b->lb0[1])) > b->roundedBitsMask)
        {
            symbol_l1_rounded(b, 1, 1);
            ++b->lb0;
            valueReached = 1;
        }
        else if (valueReached || iabs(SUB(b->lb0[0], b->lb1[0])) > b->roundedBitsMask)
        {
            symbol_l1_rounded(b, 1, 1);
            ++b->lb0;
            valueReached = 0;
        }
        else
        {
            int nSyms = read_run(b, length, &clamped);
            if (nSyms < 0) return -1;
            length -= nSyms;
            b->lb0 += nSyms;
            while (nSyms-- > 0)
            {
                b->lb1[1] = b->lb1[0];
                ++b->lb1;
            }
            if (length > 1)
            {
                symbol_l1_rounded(b, 0, 1);
                ++b->lb0;
                valueReached = iabs(SUB(b->lb0[1], b->lb0[0])) > b->roundedBitsMask;
            }
            else if (length == 1)
                symbol_l1_rounded(b, 0, 0);
        }
    }
    if (length == 1) symbol_l1_rounded(b, 1, 0);
    b->lb1[1] = ADD(b->lb1[0], 1);
    return 0;
}

static int decode_line_noref(struct band *b)
{
    int32_t i = 0;
    int32_t w = b->width;
    uint32_t bitCode;

    for (; i < w - 1; i++)
    {
        if (b->lb0[i + 2] | b->lb0[i + 1] | b->lb1[i])
        {
            bitCode = read_code(b);
            b->lb1[i + 1] = unfold(bitCode);
            b->kParam = predict_k(b->kParam, (int32_t)bitCode, 0);
            if (b->lb2[i + 1] - b->kParam <= 1)
            {
                if (b->kParam >= 15) b->kParam = 15;
            }
            else
                ++b->kParam;
        }
        else
        {
            int nSyms = 0;
            if (get_bits(b, 1))
            {
                nSyms = 1;
                if (i != w - 1)
                {
                    while (get_bits(b, 1))
                    {
                        nSyms += (int)JS[b->sParam];
                        if (i + nSyms > w)
                        {
                            nSyms = w - i;
                            break;
                        }
                        if (b->sParam < 31) ++b->sParam;
                        if (i + nSyms == w) break;
                    }
                    if (i + nSyms < w)
                    {
                        if (J[b->sParam]) nSyms += (int)get_bits(b, (int)J[b->sParam]);
                        if (b->sParam > 0) --b->sParam;
                    }
                    if (i + nSyms > w) return -1;
                }
            }
            else if (i > w)
                return -1;

            if (nSyms > 0)
            {
                memset(b->lb1 + i + 1, 0, (size_t)nSyms * sizeof(int32_t));
                memset(b->lb2 + i, 0, (size_t)nSyms * sizeof(int32_t));
                i += nSyms;
            }

            if (i >= w - 1)
            {
                if (i == w - 1)
                {
                    bitCode = read_code(b);
                    b->lb1[i + 1] = unfold(bitCode + 1);
                    b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
                    b->lb2[i] = b->kParam;
                }
                continue;
            }
            else
            {
                bitCode = read_code(b);
                b->lb1[i + 1] = unfold(bitCode + 1);
                b->kParam = predict_k(b->kParam, (int32_t)bitCode, 0);
                if (b->lb2[i + 1] - b->kParam <= 1)
                {
                    if (b->kParam >= 15) b->kParam = 15;
                }
                else
                    ++b->kParam;
            }
        }
        b->lb2[i] = b->kParam;
    }
    if (i == w - 1)
    {
        bitCode = read_code(b);
        b->lb1[i + 1] = unfold(bitCode);
        b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        b->lb2[i] = b->kParam;
    }
    return 0;
}

static int decode_top_line(struct band *b)
{
    int32_t length = b->width;
    int clamped;

    b->lb1[0] = 0;
    for (; length > 1; --length)
    {
        if (b->lb1[0])
            b->lb1[1] = b->lb1[0];
        else
        {
            int nSyms = read_run(b, length, &clamped);
            if (nSyms < 0) return -1;
            if (nSyms)
            {
                length -= nSyms;
                while (nSyms-- > 0)
                {
                    b->lb1[1] = b->lb1[0];
                    ++b->lb1;
                }
                if (length <= 0) break;
            }
            b->lb1[1] = 0;
        }
        {
            uint32_t bitCode = read_code(b);
            b->lb1[1] = ADD(b->lb1[1], unfold(bitCode));
            b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        }
        ++b->lb1;
    }
    if (length == 1)
    {
        uint32_t bitCode;
        b->lb1[1] = b->lb1[0];
        bitCode = read_code(b);
        b->lb1[1] = ADD(b->lb1[1], unfold(bitCode));
        b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        ++b->lb1;
    }
    b->lb1[1] = ADD(b->lb1[0], 1);
    return 0;
}

static int decode_top_line_rounded(struct band *b)
{
    int32_t length = b->width;
    int clamped;

    b->lb1[0] = 0;
    for (; length > 1; --length)
    {
        if (iabs(b->lb1[0]) > b->roundedBitsMask)
            b->lb1[1] = b->lb1[0];
        else
        {
            int nSyms = read_run(b, length, &clamped);
            if (nSyms < 0) return -1;
            length -= nSyms;
            while (nSyms-- > 0)
            {
                b->lb1[1] = b->lb1[0];
                ++b->lb1;
            }
            if (length <= 0) break;
            b->lb1[1] = 0;
        }
        {
            uint32_t bitCode = read_code(b);
            int32_t sVal = unfold(bitCode);
            b->lb1[1] = ADD(b->lb1[1], ADD(MUL(MUL(b->roundedBitsMask, 2), sVal), sVal >> 31));
            b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        }
        ++b->lb1;
    }
    if (length == 1)
    {
        uint32_t bitCode = read_code(b);
        int32_t sVal = unfold(bitCode);
        b->lb1[1] = ADD(b->lb1[1], ADD(MUL(MUL(b->roundedBitsMask, 2), sVal), sVal >> 31));
        b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        ++b->lb1;
    }
    b->lb1[1] = ADD(b->lb1[0], 1);
    return 0;
}

static int decode_top_line_noref(struct band *b)
{
    int32_t length = b->width;
    int clamped;
    uint32_t bitCode;

    b->lb0[0] = 0;
    b->lb1[0] = 0;
    for (; length > 1; --length)
    {
        if (b->lb1[0])
        {
            bitCode = read_code(b);
            b->lb1[1] = unfold(bitCode);
            b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        }
        else
        {
            int nSyms = read_run(b, length, &clamped);
            if (nSyms < 0) return -1;
            length -= nSyms;
            while (nSyms-- > 0)
            {
                b->lb2[0] = 0;
                b->lb1[1] = 0;
                ++b->lb1;
                ++b->lb2;
            }
            if (length <= 0) break;
            bitCode = read_code(b);
            b->lb1[1] = unfold(bitCode + 1);
            b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        }
        b->lb2[0] = b->kParam;
        ++b->lb2;
        ++b->lb1;
    }
    if (length == 1)
    {
        bitCode = read_code(b);
        b->lb1[1] = unfold(bitCode);
        b->kParam = predict_k(b->kParam, (int32_t)bitCode, 15);
        b->lb2[0] = b->kParam;
        ++b->lb1;
    }
    b->lb1[1] = 0;
    return 0;
}

/* decode the next line of a band (LibRaw's crxDecodeLine(param, bandBuf), minus the copy
 * to bandBuf: the line stays in the line buffer, see line_of()); 0 ok */
static int band_line(struct band *b)
{
    int32_t ll = b->width + 2;
    int r;

    if (b->err || b->curLine >= b->height) return -1;
    if (b->curLine == 0)
    {
        b->sParam = 0;
        b->kParam = 0;
        b->lb0 = b->p;
        b->lb1 = b->lb0 + ll;
        if (b->partial)
        {
            if (b->roundedBitsMask <= 0)
                r = decode_top_line(b);
            else
            {
                b->roundedBits = 1;
                if (b->roundedBitsMask & ~1)
                    while (b->roundedBitsMask >> b->roundedBits) ++b->roundedBits;
                r = decode_top_line_rounded(b);
            }
        }
        else
        {
            b->lb2 = b->p + 2 * ll;
            r = decode_top_line_noref(b);
        }
    }
    else
    {
        if (b->curLine & 1)
        {
            b->lb1 = b->p;
            b->lb0 = b->lb1 + ll;
        }
        else
        {
            b->lb0 = b->p;
            b->lb1 = b->lb0 + ll;
        }
        if (!b->partial)
        {
            b->lb2 = b->p + 2 * ll;
            r = decode_line_noref(b);
        }
        else if (b->roundedBitsMask <= 0)
            r = decode_line(b);
        else
            r = decode_line_rounded(b);
    }
    if (r || b->err) return -1;
    ++b->curLine;
    return 0;
}

/* the line band_line() decoded last */
static const int32_t *line_of(const struct band *b)
{
    int k = b->curLine - 1;
    return b->p + ((k & 1) ? 0 : b->width + 2) + 1;
}

/* ------------------------------------------------------------- set up */

static int band_start(struct band *b, const struct tileplane *tp, unsigned base)
{
    struct fos_crx *c = b->c;
    int32_t ll = b->width + 2;

    /* LibRaw's calloc'ed line buffers */
    memset(b->p, 0, sizeof(int32_t) * (size_t)(2 * ll + (tp->partial ? 0 : b->width)));
    b->foff = base + tp->off;
    b->remain = tp->size;
    b->pos = b->size = 0;
    b->bitData = 0;
    b->bitsLeft = 0;
    b->err = 0;
    b->curLine = 0;
    b->roundedBits = 0;
    b->roundedBitsMask = tp->mask;
    b->partial = tp->partial;
    b->sParam = b->kParam = 0;
    fill(b);
    (void)c;
    return b->err ? -1 : 0;
}

struct hdr_reader   /* sequential reader of the mdat header through the callback */
{
    struct fos_crx *c;
    uint8_t *win;
    uint32_t pos, total, wpos, wlen;
};

static const uint8_t *hpeek(struct hdr_reader *r, uint32_t n)   /* n <= 32 */
{
    if (r->pos + n > r->total) return 0;
    if (r->pos < r->wpos || r->pos + n > r->wpos + r->wlen)
    {
        uint32_t want = r->total - r->pos;
        if (want > BUF_SIZE) want = BUF_SIZE;
        if (r->c->rd(r->c->ctx, r->c->data_off + r->pos, r->win, (int)want) != (int)want) return 0;
        r->wpos = r->pos;
        r->wlen = want;
    }
    return r->win + (r->pos - r->wpos);
}

static int parse_headers(struct fos_crx *c, struct hdr_reader *r, int version, const char **err)
{
    int nTiles = c->tcols * c->trows, t, p;
    uint32_t tileOffset = 0;
    unsigned hsize = r->total;
    uint64_t hdrEnd = hsize;

    for (t = 0; t < nTiles; t++)
    {
        const uint8_t *d;
        uint32_t hdrSign, hdrSize, tailSign, tileSize, qpSize = 0, extra = 0, compOffset = 0;

        if (r->total - r->pos < 4 || !(d = hpeek(r, 4))) goto bad;
        hdrSign = be16(d);
        hdrSize = be16(d + 2);
        if ((hdrSign != 0xFF01 || hdrSize != 8) && (hdrSign != 0xFF11 || (hdrSize != 8 && hdrSize != 16))) goto bad;
        if (r->total - r->pos < hdrSize + 4) goto bad;
        if (!(d = hpeek(r, hdrSize + 4))) goto bad;
        tailSign = be16(d + 10);
        if ((hdrSize == 8 && tailSign) || (hdrSize == 16 && tailSign != 0x4000)) goto bad;
        if (be16(d + 8) != (uint32_t)t) goto bad;
        tileSize = be32(d + 4);
        if (hdrSize == 16)
        {
            if (be16(d + 18) != 0) goto bad;
            qpSize = be32(d + 12);
            extra = be16(d + 16);
            if (version == 0x200)
            {
                /* LibRaw reads the QP table and builds quantisation steps, which crxMakeQStep()
                 * refuses without wavelet levels: it fails the image too */
                *err = "CRX: QP data without wavelets";
                return -1;
            }
        }
        r->pos += hdrSize + 4;

        for (p = 0; p < 4; p++)
        {
            struct tileplane *tp = c->tp + t * 4 + p;
            uint32_t compSize, rbits, sbSign, sbSize, sbBytes, bitData, dsize;
            uint64_t start;

            if (r->total - r->pos < 0xC || !(d = hpeek(r, 0xC))) goto bad;
            hdrSign = be16(d);
            hdrSize = be16(d + 2);
            if ((hdrSign != 0xFF02 && hdrSign != 0xFF12) || hdrSize != 8) goto bad;
            if (p != (d[8] >> 4)) goto bad;
            if (d[9] | d[10] | d[11]) goto bad;
            compSize = be32(d + 4);
            rbits = (d[8] >> 1) & 3;
            tp->partial = (d[8] & 8) != 0;
            tp->mask = 0;
            if (rbits)
            {
                if (!tp->partial) goto bad;
                tp->mask = (uint8_t)(1 << (rbits - 1));
            }
            r->pos += 0xC;

            /* the one subband header (levels == 0 -> subbandCount == 1) */
            if (r->total - r->pos < 4 || !(d = hpeek(r, 4))) goto bad;
            sbSign = be16(d);
            sbBytes = be16(d + 2);
            if (r->total - r->pos < sbBytes + 4) goto bad;
            if ((sbSign != 0xFF03 || sbBytes != 8) && (sbSign != 0xFF13 || sbBytes != 16)) goto bad;
            if (!(d = hpeek(r, sbBytes + 4))) goto bad;
            sbSize = be32(d + 4);
            if (((d[8] & 0xF0) >> 4) != 0) goto bad;
            if (sbSign == 0xFF03)
            {
                bitData = be32(d + 8);
                dsize = bitData & 0x7FFFF;
            }
            else
            {
                if (be16(d + 8) & 0xFFF) goto bad;
                if (be16(d + 18)) goto bad;
                dsize = be16(d + 16);
            }
            if (dsize > sbSize || sbSize >= 0x80000000u) goto bad;
            tp->size = sbSize - dsize;
            r->pos += sbBytes + 4;
            if (!tp->size)
            {
                *err = "CRX: empty band";
                return -1;
            }
            /* this plane's bitstream: header end + tile offset + QP data + extra + plane offset */
            start = (uint64_t)hdrEnd + tileOffset + qpSize + extra + compOffset;
            if (start + tp->size > c->data_len)
            {
                *err = "CRX: data truncated";
                return -1;
            }
            tp->off = (uint32_t)start;
            compOffset += compSize;
        }
        tileOffset += tileSize;
    }
    return 0;
bad:
    *err = "CRX: bad mdat header";
    return -1;
}

void fos_crx_close(struct fos_crx *c)
{
    int i;
    if (!c) return;
    if (c->bands)
    {
        for (i = 0; i < c->tcols * 4; i++)
            if (c->bands[i])
            {
                fos_port_free(c->bands[i]->buf);
                fos_port_free(c->bands[i]);
            }
        fos_port_free(c->bands);
    }
    if (c->tp) fos_port_free(c->tp);
    fos_port_free(c);
}

/* how much each stream reads at a time, in KB: set by the port (eosr.15's 128 KB froze the camera in fos_crx_open, or
 * its -O3 did: which, ML/DARKROOM/PRIO.TXT's second number tries) */
static int g_buf_kb = BUF_BIG / 1024;
void fos_crx_set_buf_kb(int kb)
{
    g_buf_kb = kb < 32 ? 32 : kb > 256 ? 256 : kb;
}

struct fos_crx *fos_crx_open(const uint8_t *cmp1, int cmp1_len, unsigned data_off, unsigned data_len,
                             fos_crx_read_fn rd, void *ctx, int *w, int *h, const char **err)
{
    struct fos_crx *c = 0;
    struct hdr_reader hr;
    const char *dummy;
    unsigned version, fw, fh, tileW, tileH, hdrSize;
    int nbits, nplanes, cfa, enc, levels, i, tc, ncols;

    if (!err) err = &dummy;
    *err = 0;
    if (!cmp1 || cmp1_len < 36 || !rd || !w || !h)
    {
        *err = "CRX: bad CMP1";
        return 0;
    }
    version = be16(cmp1 + 4);
    fw = be32(cmp1 + 8);
    fh = be32(cmp1 + 12);
    tileW = be32(cmp1 + 16);
    tileH = be32(cmp1 + 20);
    nbits = cmp1[24];
    nplanes = cmp1[25] >> 4;
    cfa = cmp1[25] & 0xF;
    enc = cmp1[26] >> 4;
    levels = cmp1[26] & 0xF;
    hdrSize = be32(cmp1 + 28);

    /* LibRaw's crxParseImageHeader validation */
    if ((version != 0x100 && version != 0x200) || !hdrSize || cmp1[27] >> 7 > 1 || ((cmp1[27] >> 6) & 1) > 1 ||
        levels > 3 || tileW > fw || tileH > fh)
    {
        *err = "CRX: bad CMP1";
        return 0;
    }
    if (levels)
    {
        *err = "C-RAW: set Image quality RAW";
        return 0;
    }
    if (enc != 0)
    {
        *err = "CRX: encType != 0 not supported";
        return 0;
    }
    if (nplanes != 4)
    {
        *err = "CRX: not a 4 plane image";
        return 0;
    }
    if (nbits < 9 || nbits > 14 || (fw & 1) || (fh & 1) || (tileW & 1) || (tileH & 1) || cfa > 3)
    {
        *err = "CRX: bad CMP1";
        return 0;
    }
    /* LibRaw's crxLoadRaw / crxSetupImageData size checks, in plane (half) units */
    fw >>= 1;
    fh >>= 1;
    tileW >>= 1;
    tileH >>= 1;
    if (tileW < 0x16 || tileH < 0x16 || fw > 0x7FFF || fh > 0x7FFF)
    {
        *err = "CRX: bad tile size";
        return 0;
    }
    ncols = (int)((fw + tileW - 1) / tileW);
    i = (int)((fh + tileH - 1) / tileH);
    if (ncols > 0xFF || i > 0xFF || (int)fw - (int)tileW * (ncols - 1) < 0x16 || (int)fh - (int)tileH * (i - 1) < 0x16)
    {
        *err = "CRX: bad tile layout";
        return 0;
    }
    if (hdrSize > data_len || hdrSize > 0x1000000)
    {
        *err = "CRX: bad mdat header size";
        return 0;
    }

    c = (struct fos_crx *)fos_port_alloc((int)sizeof(*c));
    if (!c)
    {
        *err = "CRX: out of memory";
        return 0;
    }
    memset(c, 0, sizeof(*c));
    c->rd = rd;
    c->ctx = ctx;
    c->data_off = data_off;
    c->data_len = data_len;
    c->w = (int)fw * 2;
    c->h = (int)fh * 2;
    c->pw = (int)fw;
    c->ph = (int)fh;
    c->tw = (int)tileW;
    c->th = (int)tileH;
    c->tcols = ncols;
    c->trows = i;
    c->nbits = nbits;
    c->cfa = cfa;
    c->cur_trow = -1;

    c->tp = (struct tileplane *)fos_port_alloc((int)(sizeof(struct tileplane) * (size_t)ncols * (size_t)c->trows * 4));
    c->bands = (struct band **)fos_port_alloc((int)(sizeof(struct band *) * (size_t)ncols * 4));
    if (!c->tp || !c->bands)
    {
        *err = "CRX: out of memory";
        goto fail;
    }
    memset(c->tp, 0, sizeof(struct tileplane) * (size_t)ncols * (size_t)c->trows * 4);
    memset(c->bands, 0, sizeof(struct band *) * (size_t)ncols * 4);

    /* the mdat header, through a temporary 4 KB window */
    hr.c = c;
    hr.win = (uint8_t *)fos_port_alloc(BUF_SIZE);
    hr.pos = 0;
    hr.total = hdrSize;
    hr.wpos = hr.wlen = 0;
    if (!hr.win)
    {
        *err = "CRX: out of memory";
        goto fail;
    }
    i = parse_headers(c, &hr, (int)version, err);
    fos_port_free(hr.win);
    if (i) goto fail;

    for (tc = 0; tc < ncols; tc++)
    {
        int bw = tc < ncols - 1 ? c->tw : c->pw - c->tw * (ncols - 1);
        int p;
        for (p = 0; p < 4; p++)
        {
            size_t lines = (size_t)(2 * (bw + 2) + bw);   /* the third only for non partial bands, kept for all */
            struct band *b;
            int nonpartial = 0, t;
            for (t = 0; t < c->trows; t++)
                if (!c->tp[(t * ncols + tc) * 4 + p].partial) nonpartial = 1;
            if (!nonpartial) lines -= (size_t)bw;
            b = (struct band *)fos_port_alloc((int)(sizeof(struct band) + sizeof(int32_t) * lines));
            if (!b)
            {
                *err = "CRX: out of memory";
                goto fail;
            }
            memset(b, 0, sizeof(*b));
            b->c = c;
            b->width = bw;
            b->p = (int32_t *)(b + 1);
            c->bands[tc * 4 + p] = b;
        }
    }
    /* the bands' read buffers: big ones, or where the camera hasn't the memory for 8 of them, the small ones */
    for (c->bufsize = (uint32_t)g_buf_kb * 1024; ; c->bufsize /= 2)
    {
        int n = ncols * 4, ok = 1;
        for (i = 0; i < n && ok; i++)
        {
            struct band *b = c->bands[i];
            if (!b->buf) b->buf = (uint8_t *)fos_port_alloc((int)c->bufsize);
            ok = b->buf != 0;
        }
        if (ok) break;
        if (c->bufsize == BUF_SIZE)
        {
            *err = "CRX: out of memory";
            goto fail;
        }
        for (i = 0; i < n; i++)
        {
            fos_port_free(c->bands[i]->buf);
            c->bands[i]->buf = 0;
        }
    }
    *w = c->w;
    *h = c->h;
    return c;
fail:
    fos_crx_close(c);
    return 0;
}

int fos_crx_bufsize(const struct fos_crx *c)
{
    return c ? (int)c->bufsize : 0;
}

int fos_crx_bits(const struct fos_crx *c)
{
    return c ? c->nbits : 0;
}

int fos_crx_row(struct fos_crx *c, uint16_t *row)
{
    int y, r, tc, p, x, i, tr, cs;
    int32_t median, maxv;

    if (!c || !row || c->failed || c->row >= c->h) return -1;
    y = c->row & 1;
    r = c->row >> 1;
    if (!y)
    {
        tr = r / c->th;
        if (tr != c->cur_trow)
        {
            /* a new row of tiles: every (tile, plane) starts its bitstream again */
            for (tc = 0; tc < c->tcols; tc++)
                for (p = 0; p < 4; p++)
                {
                    struct band *b = c->bands[tc * 4 + p];
                    const struct tileplane *tp = c->tp + (tr * c->tcols + tc) * 4 + p;
                    int bh = tr < c->trows - 1 ? c->th : c->ph - c->th * (c->trows - 1);
                    b->height = bh;
                    if (band_start(b, tp, c->data_off) < 0)
                    {
                        c->failed = 1;
                        return -1;
                    }
                }
            c->cur_trow = tr;
        }
        for (i = 0; i < c->tcols * 4; i++)
            if (band_line(c->bands[i]) < 0)
            {
                c->failed = 1;
                return -1;
            }
    }
    median = 1 << (c->nbits - 1);
    maxv = (1 << c->nbits) - 1;
    cs = 0;
    for (tc = 0; tc < c->tcols; tc++)
    {
        int bw = c->bands[tc * 4]->width;
        for (x = 0; x < 2; x++)
        {
            const int32_t *src = line_of(c->bands[tc * 4 + cfa_map[c->cfa][y][x]]);
            uint16_t *dst = row + 2 * cs + x;
            for (i = 0; i < bw; i++)
            {
                int32_t v = ADD(median, src[i]);
                dst[2 * i] = (uint16_t)(v < 0 ? 0 : (v > maxv ? maxv : v));
            }
        }
        cs += bw;
    }
    c->row++;
    return 0;
}

/* fos_lang.c: the chosen language's texts and letters, from its file on the card (fos_lang.h).
 *
 * The file (tools/i18n/pack.py writes it; every number little-endian, every part at a 4-byte
 * boundary, every offset from the start of the file):
 *
 *     0   "FOSL"
 *     4   version, 1
 *     8   the file's size
 *     12  FNV-1a of everything from byte 16 on: a file the card has damaged is refused whole
 *     16  flags; bit 0: the language runs right to left
 *     20  nstr, the number of texts
 *     24  index: nstr x { FNV-1a of the English text, where its translation starts in the pool },
 *         rising by the first
 *     28  pool: the translations, each ending in a 0
 *     32  the pool's size
 *     36  names: FOS_NLANG places in the pool, the languages' names in their own letters
 *         (0xFFFFFFFF: none, the English name is shown)
 *     40  the number of names the file has (an older file has fewer: the rest are shown in English)
 *     44  FOS_TEXT_FONTS x { n, codes, glyphs, bits, nbits }: the letters for each text font
 *         (struct fos_ext in fos_gfx.h): n rising 16-bit codes, n records of 12 bytes, the runs
 *     164 the parts
 *
 * Nothing in the file is trusted because the sum matched: a file made wrong would match as well.
 * Every place is checked to lie inside its part before anything is taken into use, and every
 * letter's runs are walked as the fonts' are (fos_fonts_load), since the drawing trusts them. */

#include "fos.h"
#include "fos_gfx.h"
#include "fos_lang.h"
#include <string.h>

#define FOS_LANG_NAME(id, code, english) english,
#define FOS_LANG_CODE(id, code, english) code,
#define FOS_LANG_FILE(id, code, english) #id,
static const char *const lang_english[FOS_NLANG] = { FOS_LANGS(FOS_LANG_NAME) };
static const char *const lang_codes[FOS_NLANG] = { FOS_LANGS(FOS_LANG_CODE) };
static const char *const lang_files[FOS_NLANG] = { FOS_LANGS(FOS_LANG_FILE) };

#define HDR 164
#define LANG_MAX (2 << 20)          /* no language's file comes near: a size beyond is not one */

struct idx { uint32_t hash, off; };

static struct
{
    const struct idx *idx;          /* NULL: no texts, English */
    int nstr;
    const char *pool;
    const uint32_t *names;
    int nnames;
    uint32_t pool_size;
    int rtl;
} L;

static uint8_t *held;               /* the file fos_lang_set read, ours to give back */
static int lang_now = FOS_LANG_EN;

static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24; }

static uint32_t fnv(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

/* a part of count things of each bytes at off: inside the file, past the header, at a word */
static int part_ok(uint32_t off, uint32_t count, uint32_t each, uint32_t size)
{
    if (off & 3 || off < HDR || off > size) return 0;
    return count <= (size - off) / each;
}

void fos_lang_none(void)
{
    memset(&L, 0, sizeof(L));
    for (int i = 0; i < FOS_TEXT_FONTS; i++) fos_font_ext(i, 0);
    fos_text_rtl(0);
}

int fos_lang_load(const uint8_t *b, int size_in)
{
    fos_lang_none();
    if (!b || ((uintptr_t) b & 3) || size_in < HDR || size_in > LANG_MAX) return 0;
    if (sizeof(struct fos_xglyph) != 12 || sizeof(struct idx) != 8) return 0;
    uint32_t size = (uint32_t) size_in;
    if (memcmp(b, "FOSL", 4) || get32(b + 4) != 1 || get32(b + 8) != size) return 0;
    if (get32(b + 12) != fnv(b + 16, size - 16)) return 0;

    uint32_t flags = get32(b + 16), nstr = get32(b + 20), o_idx = get32(b + 24);
    uint32_t o_pool = get32(b + 28), pool_size = get32(b + 32), o_names = get32(b + 36), nnames = get32(b + 40);
    if (!part_ok(o_idx, nstr, 8, size) || !part_ok(o_pool, pool_size, 1, size)) return 0;
    if (nnames > FOS_NLANG || !part_ok(o_names, nnames, 4, size)) return 0;
    /* a pool that ends in a 0 ends every text in it, wherever one starts */
    if ((nstr || nnames) && (!pool_size || b[o_pool + pool_size - 1])) return 0;
    const struct idx *idx = (const struct idx *) (b + o_idx);
    for (uint32_t i = 0; i < nstr; i++)
    {
        if (idx[i].off >= pool_size) return 0;
        if (i && idx[i].hash <= idx[i - 1].hash) return 0;
    }
    const uint32_t *names = (const uint32_t *) (b + o_names);
    for (uint32_t i = 0; i < nnames; i++)
        if (names[i] != 0xFFFFFFFFu && names[i] >= pool_size) return 0;

    struct fos_ext ext[FOS_TEXT_FONTS];
    for (int f = 0; f < FOS_TEXT_FONTS; f++)
    {
        const uint8_t *h = b + 44 + f * 20;
        uint32_t n = get32(h), o_codes = get32(h + 4), o_glyphs = get32(h + 8), o_bits = get32(h + 12), nbits = get32(h + 16);
        memset(&ext[f], 0, sizeof(ext[f]));
        if (!n) continue;
        if (n > 0xFFFF || !part_ok(o_codes, n, 2, size) || !part_ok(o_glyphs, n, 12, size) || !part_ok(o_bits, nbits, 1, size))
            return 0;
        const uint16_t *codes = (const uint16_t *) (b + o_codes);
        const struct fos_xglyph *gl = (const struct fos_xglyph *) (b + o_glyphs);
        const uint8_t *bits = b + o_bits;
        for (uint32_t i = 0; i < n; i++)
        {
            if (i && codes[i] <= codes[i - 1]) return 0;
            /* as a font's own glyphs (fos_fonts_load): a width, and runs that reach the w * h
             * pixels claimed without leaving the bits. One with no rows is never read */
            if (!gl[i].w) return 0;
            uint32_t px = (uint32_t) gl[i].w * gl[i].h, at = gl[i].off, got = 0;
            while (got < px)
            {
                if (at >= nbits) return 0;
                int r = bits[at++];
                got += (r & 0x80) ? ((r & 0x7F) + 1) : ((r >> 4) + 1);
            }
        }
        ext[f].codes = codes;
        ext[f].glyphs = gl;
        ext[f].bits = bits;
        ext[f].nbits = nbits;
        ext[f].n = (int) n;
    }

    for (int f = 0; f < FOS_TEXT_FONTS; f++) fos_font_ext(f, &ext[f]);
    L.idx = nstr ? idx : 0;
    L.nstr = (int) nstr;
    L.pool = (const char *) (b + o_pool);
    L.pool_size = pool_size;
    L.names = names;
    L.nnames = (int) nnames;
    L.rtl = flags & 1;
    fos_text_rtl(L.rtl);
    return 1;
}

static void drop(void)
{
    fos_lang_none();
    if (held) fos_port_unkeep(held);
    held = 0;
    lang_now = FOS_LANG_EN;
}

int fos_lang_set(int lang)
{
    if (lang < 0 || lang >= FOS_NLANG) lang = FOS_LANG_EN;
    drop();
    char path[96];
    int n = 0;
    for (const char *s = fos_port_card(); *s && n < 40; s++) path[n++] = *s;
    for (const char *s = FOS_LANG_DIR; *s; s++) path[n++] = *s;
    for (const char *s = lang_files[lang]; *s; s++) path[n++] = *s;
    memcpy(path + n, ".BIN", 5);

    int size = fos_port_size(path);
    if (size < HDR || size > LANG_MAX) return 0;
    uint8_t *blob = fos_port_keep((size + 3) & ~3);
    if (!blob) return 0;
    void *f = fos_port_open(path, 0);
    int got = f ? fos_port_read(f, blob, size) : -1;
    if (f) fos_port_close(f);
    if (got != size || !fos_lang_load(blob, size))
    {
        fos_port_unkeep(blob);
        return 0;
    }
    held = blob;
    lang_now = lang;
    return 1;
}

int fos_lang_now(void)
{
    return lang_now;
}

int fos_lang_rtl(void)
{
    return L.rtl;
}

const char *fos_tr(const char *text)
{
    if (!L.idx || !text) return text;
    uint32_t h = 2166136261u;
    for (const uint8_t *p = (const uint8_t *) text; *p; p++) h = (h ^ *p) * 16777619u;
    int lo = 0, hi = L.nstr - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        uint32_t k = L.idx[mid].hash;
        if (k == h) return L.pool + L.idx[mid].off;
        if (k < h) lo = mid + 1; else hi = mid - 1;
    }
    return text;
}

const char *fos_lang_name(int lang)
{
    if (lang < 0 || lang >= FOS_NLANG) return "";
    if (lang < L.nnames && L.names[lang] != 0xFFFFFFFFu) return L.pool + L.names[lang];
    return lang_english[lang];
}

const char *fos_lang_code(int lang)
{
    return lang >= 0 && lang < FOS_NLANG ? lang_codes[lang] : "";
}

const char *fos_lang_file(int lang)
{
    return lang >= 0 && lang < FOS_NLANG ? lang_files[lang] : "";
}

/* fos_shelf: the film shelf - the canisters on a dark stage, turning
 * towards you as they glide past - and loading a roll.
 *
 * The carousel position is a spring that chases the selected film, so
 * quick turns of the dial pile up into one smooth glide, and every
 * canister's place, size, light and turn follow from how far it is from
 * that position. The text below follows the same position: it slides out
 * with the film leaving the middle and in with the one arriving.
 *
 * The films stand on shelves by kind (colour, slide, B&W, cine): up and
 * down change shelf, and the canisters of the next one drop in. Above them
 * is the shelf of the films loaded last: the shelf opens on it, at the last
 * one, so the same film again is one press. Above that is the shelf of the
 * films starred with TRASH (at most FOS_NFAV, kept in the order starred): the
 * shelf opens there when the film in hand is one of them.
 *
 * PLAY shows the film's sample: one photo developed with every film when
 * the card was made (ML/SAMPLES), full screen on its own palette.
 */

#include "fos_ui.h"
#include "fos_dev.h"
#include "fos_spr.h"
#include <string.h>

#define FLOOR_Y     262
#define DOTS_Y      290
#define BRAND_Y     320
#define NAME_Y      366
#define DESC_Y      392
#define CHIPS_Y     406

#define TABS_Y      56
#define MAX_CANS    10      /* labels painted at a time: the shelf's middle and a few around */
#define MAX_LIST    96      /* films on a shelf */

/* everything that moves on the shelf is between these rows, except while a shelf is dropping in:
 * that draws the canisters DROP_REACH rows above where they settle, which is above the status bar,
 * so the rows that have to be repaired reach higher then (see shelf_band_y0, #183) */
#define MOVING_Y0   (STATUS_H - 8)
#define MOVING_Y1   HINTS_Y
#define DROP_REACH  90      /* the drop offset in draw_canisters, at its highest */
/* Film OS 2: the canisters (with their tags, reflections and the dots) move between MOVING_Y0 and
 * CANS_Y1; the film's name, its chips and the exposures below that change only when the film in the
 * middle or the length of roll does, and are drawn only then (info_sig) */
#define CANS_Y1     (BRAND_Y - 18)

static struct { int film; struct fos_can *c; unsigned used; } cans[MAX_CANS];
static unsigned can_clock;
static uint8_t *info_mask;         /* the name block for fading, see info_build() */
static int info_film = -1, info_x0, info_x1;
static int16_t info_row0[128], info_row1[128];     /* inked span of each row */

static struct spring pos;           /* carousel, in places on the shelf */
static int target;                  /* the selected film's place on the shelf */
#define G_RECENT    FOS_NGROUPS     /* the shelf of the films loaded last */
#define G_FAV       (FOS_NGROUPS + 1)   /* the shelf of the starred films */
#define NSHELVES    (FOS_NGROUPS + 2)
static const int8_t shelf_order[NSHELVES] = { G_FAV, G_RECENT, FOS_GROUP_COLOUR, FOS_GROUP_SLIDE, FOS_GROUP_BW, FOS_GROUP_CINE };
static int group;                   /* the shelf: FOS_GROUP_*, G_RECENT or G_FAV */
static int favs[FOS_NFAV], nfavs;   /* the starred films, as the shelf last read them */
static int list[MAX_LIST], nlist;   /* its films */
static int group_at[NSHELVES];      /* the place last chosen on each shelf */
static struct spring drop;          /* a new shelf's canisters dropping in, 1 -> 0 */
static int drop_dir;
static int exp_sel;
static struct spring exp_roll;      /* the exposures chip rolls to the new number */
static int exp_prev;
static int nudge;                   /* bump at either end */
int fos_star_hold = FOS_STAR_HOLD;  /* the star is DOWN held (fos_ui.h) */
static int down_held, down_at;      /* then: DOWN is 1 down and waiting, 2 held and starred; down since (ms) */
#define STAR_HOLD_MS 400            /* held this long it is the star: the film OS's first repeat of a held key
                                       comes just after (fos_ui_run, 420 ms) */

/* rewind-and-load question */
static int asking;
static struct spring sheet;

/* loading a roll */
static int loading, load_t;

static int sheet_drawn;             /* the last frame had the sheet on it */

static char baked_clock[16];
static void bake();

/* the sample, full screen; changing what is shown goes through black, as
 * the prints do (fos_dark.c) */
enum { SM_OFF, SM_WAIT, SM_IN, SM_SHOW, SM_OUT };
enum { SM_NEXT_LOAD, SM_NEXT_BACK, SM_NEXT_ROLL };
static int sm_state, sm_t, sm_next;
static int sm_black;                /* the black before the picture is on screen */
static int has_samples;             /* the card has them (made for this camera) */

/* the top row the shelf has to repair: the status bar's, unless a shelf is dropping in, when a
 * canister is drawn above it and leaving those rows out freezes its top on screen (#183) */
static int shelf_band_y0()
{
    if (drop.x <= 0.002f) return MOVING_Y0;
    int top = MOVING_Y0 - DROP_REACH;
    return top < 0 ? 0 : top;
}
static struct fos_print sm_print;
static int sm_have;                 /* sm_print holds the film's sample */
static int sm_info = 1;             /* the film's details along the bottom */
static int sm_dirty;
#define SM_FADE_MS  180
#define SM_INFO_H   44

static void sample_path(char *buf, int size, int film)
{
    snprintf(buf, size, "%sML/SAMPLES/F%03d.BMP", fos_port_card(), film);
}

/* ---------------------------------------------------------------- canisters */

/* what the labels say of the roll's length (ui_cans_exposures); 0 until the shelf has said */
static int cans_exposures;

/* the film paint_ahead found no memory for, -1 if none: forgotten when the shelf is entered and
 * when the labels are given up, which is when there may be room again */
static int ahead_failed = -1;

/* a label painted: the card is read for it, so its time is kept out of the frame's (ui_paint_ms) */
static struct fos_can *can_painted(struct fos_can *c, int film)
{
    int t0 = fos_port_ms();
    if (c) fos_can_set_exposures(c, cans_exposures);
    else c = fos_can_new(film, cans_exposures ? cans_exposures : fos_exposure_choices[exp_sel]);
    ui_paint_ms += fos_port_ms() - t0;
    ui_paints++;
    return c;
}

/* where the film's canister is kept, painted for the roll's length or not; -1 if it isn't kept */
static int can_kept(int film)
{
    for (int i = 0; i < MAX_CANS; i++)
        if (cans[i].c && cans[i].film == film) return i;
    return -1;
}

/* a film's canister: kept painted for the last few asked for */
struct fos_can *ui_can(int film)
{
    if (film < 0 || film >= fos_nfilms) return 0;
    int slot = 0;
    for (int i = 0; i < MAX_CANS; i++)
    {
        if (cans[i].c && cans[i].film == film)
        {
            cans[i].used = ++can_clock;
            /* the roll's length changed since it was painted: its label says the new one from here */
            if (cans_exposures && fos_can_exposures(cans[i].c) != cans_exposures)
                can_painted(cans[i].c, film);
            return cans[i].c;
        }
        if (!cans[i].c || (cans[slot].c && cans[i].used < cans[slot].used)) slot = i;
    }
    fos_can_free(cans[slot].c);
    cans[slot].c = can_painted(0, film);
    cans[slot].film = film;
    cans[slot].used = ++can_clock;
    return cans[slot].c;
}

/* ---------------------------------------------------------------- canister sprites (Film OS 2)
 *
 * A canister is drawn twice, at rest in the middle of the stage: big and lit as it stands in the
 * middle, small and dim as it stands beside it, and kept as two sprites (fos_spr.h); the shelf then
 * only copies them. They all stand on the same floor, so a glide is the sprites sliding sideways:
 * drawing one cost about 1 M ARM instructions, putting its sprite 0.03 M. Only the canister arriving
 * in the middle or leaving it changes on the way: it is the big sprite made smaller about its foot
 * (fos_spr_put_scaled), in its light through a palette remap. */

#define CAN_SCALE   200             /* a canister out of the middle, 1/256 */
#define MID_SCALE   248             /* the one in the middle */
#define CAN_SPACING 150             /* px between two canisters out of the middle */
#define MID_SPACING 174             /* and from the middle one to those beside it */
#define LIGHT_SIDE  150             /* a canister out of the middle, 1/256 */
#define SPR_BOX_W   300             /* the scratch box a sprite is drawn in */
#define SPR_BOX_X   110             /* the canister's centre in it */
#define SPR_BOX_H   300
#define SPR_TOP     (FLOOR_Y - 230) /* the scratch box's top row on screen */
#define MAX_SPR     12

static struct { int film, exposures; struct fos_spr *lit, *dim; unsigned used; } sprs[MAX_SPR];
static unsigned spr_clock;
static uint8_t *spr_scratch;        /* two SPR_BOX_W x SPR_BOX_H boxes, while the shelf is up */
static uint8_t remap[16][256];      /* k / 16 of the light, k = 0..15 */
static int remap_ready;
static void contact_shadow(int cx, int y, int rx, int ry, int strength);
static uint8_t *stage_kept;

static void remap_init()
{
    if (remap_ready) return;
    for (int k = 0; k < 16; k++)
        for (int ix = 0; ix < 256; ix++)
        {
            int r = fos_rev_ramp[ix];
            remap[k][ix] = ix == IX_CLEAR || ix == 255 ? ix : fos_ixd(r, fos_ramp_pos(r, (fos_rev_lv[ix] * k) >> 4), 1, 1);
        }
    remap_ready = 1;
}

static void spr_drop(int i)
{
    fos_spr_free(sprs[i].lit);
    fos_spr_free(sprs[i].dim);
    sprs[i].lit = sprs[i].dim = 0;
}

static void spr_free_all()
{
    for (int i = 0; i < MAX_SPR; i++) spr_drop(i);
    fos_port_free(spr_scratch);
    spr_scratch = 0;
}

/* one sprite of the canister c at the size and in the light given: drawn over the stage as it is in the middle */
static struct fos_spr *spr_draw(struct fos_can *c, int scale, int light, int reflect)
{
    const int x0 = 360 - SPR_BOX_X;
    for (int j = 0; j < SPR_BOX_H; j++)
    {
        uint8_t *row = &spr_scratch[j * SPR_BOX_W];
        if (stage_kept) memcpy(row, &stage_kept[(SPR_TOP + j) * FOS_W + x0], SPR_BOX_W);
        else memset(row, fos_ix(C_BG), SPR_BOX_W);
    }
    uint8_t *bare = spr_scratch + SPR_BOX_W * SPR_BOX_H;     /* the stage alone, to tell the canister from */
    memcpy(bare, spr_scratch, SPR_BOX_W * SPR_BOX_H);
    struct fos_canvas box, *keep = cv;
    fos_canvas_init(&box, spr_scratch, SPR_BOX_W, SPR_BOX_W, SPR_BOX_H);
    cv = &box;
    struct fos_can_pose p = { .cx8 = SPR_BOX_X << 8, .floor_y = FLOOR_Y - SPR_TOP, .scale = scale,
                              .rot = 0, .light = light, .leader = 256, .reflect = reflect };
    contact_shadow(SPR_BOX_X, p.floor_y, fos_can_width(scale) * 6 / 10, 7 * scale / 256 + 2, 150 * light / 256);
    fos_can_draw(cv, c, &p);
    cv = keep;
    return fos_spr_take(&box, bare, 0, 0, SPR_BOX_W, SPR_BOX_H);
}

/* a sprite a step darker, pixel by pixel (its reflection goes with it): the one beside the middle */
static void spr_dim(struct fos_spr *d)
{
    const uint8_t *rm = remap[LIGHT_SIDE * 16 / 256];
    uint8_t *base = (uint8_t *)d;
    for (int j = 0; j < d->h; j++)
    {
        uint8_t *r = base + d->rows[j];
        for (;;)
        {
            int len = ((uint16_t *)r)[1];
            if (!len) break;
            uint8_t *px = r + 4;
            for (int i = 0; i < len; i++) px[i] = rm[px[i]];
            r += 4 + len + (len & 1);
        }
    }
}

/* One step towards the film's sprites, for a moment of rest: its label painted (the card is read),
 * or, that done, the canister drawn and kept. 1 when the sprites are there, 0 when a step was taken,
 * -1 when there's no room. Never in the middle of a glide: what isn't ready then is drawn whole */
static int spr_step(int film)
{
    int slot = 0;
    for (int i = 0; i < MAX_SPR; i++)
    {
        if (sprs[i].lit && sprs[i].film == film)
        {
            if (!cans_exposures || sprs[i].exposures == cans_exposures) return 1;
            slot = i;
            break;
        }
        if (!sprs[i].lit || (sprs[slot].lit && sprs[i].used < sprs[slot].used)) slot = i;
    }
    int k = can_kept(film);
    if (k < 0 || (cans_exposures && fos_can_exposures(cans[k].c) != cans_exposures))
        return ui_can(film) ? 0 : -1;
    if (!spr_scratch && !(spr_scratch = fos_port_alloc(2 * SPR_BOX_W * SPR_BOX_H))) return -1;
    remap_init();
    spr_drop(slot);
    struct fos_can *c = cans[k].c;
    int t0 = fos_port_ms();
    sprs[slot].lit = spr_draw(c, MID_SCALE, 256, 48);
    sprs[slot].dim = sprs[slot].lit ? spr_draw(c, CAN_SCALE, 256, 48) : 0;
    if (sprs[slot].dim) spr_dim(sprs[slot].dim);
    ui_paint_ms += fos_port_ms() - t0;
    if (!sprs[slot].lit || !sprs[slot].dim) { spr_drop(slot); return -1; }
    sprs[slot].film = film;
    sprs[slot].exposures = cans_exposures;
    sprs[slot].used = ++spr_clock;
    /* the label's texture isn't needed once the sprites have it: its memory back, except the film in
     * the camera's, which Home shows turning */
    if (!(ui_roll.loaded && film == ui_roll.film))
    {
        fos_can_free(c);
        cans[k].c = 0;
    }
    return 1;
}

static int spr_kept(int film)
{
    for (int i = 0; i < MAX_SPR; i++)
        if (sprs[i].lit && sprs[i].film == film && (!cans_exposures || sprs[i].exposures == cans_exposures)) return i;
    return -1;
}

void ui_cans_free()
{
    fos_port_free(info_mask);
    info_mask = 0;
    info_film = -1;
    ahead_failed = -1;
    for (int i = 0; i < MAX_CANS; i++)
    {
        fos_can_free(cans[i].c);
        cans[i].c = 0;
    }
    spr_free_all();
}

/* the roll's length on every label: each is painted again when it is next shown, not all of them
 * now (INFO on the shelf painted up to ten labels before its next frame) */
void ui_cans_exposures(int exposures)
{
    cans_exposures = exposures;
}

/* ---------------------------------------------------------------- favourites */

/* the starred films, in the order starred, into out (FOS_NFAV of them at most); a film the card's set
 * of films doesn't have, and the same film twice, are left out */
int fos_fav_list(int *out)
{
    unsigned w[2] = { (unsigned) fos_port_get(FS_FAV), (unsigned) fos_port_get(FS_FAV2) };
    int n = 0;
    for (int k = 0; k < 8 && n < FOS_NFAV; k++)
    {
        int i = (int) (w[k >> 2] >> (8 * (k & 3)) & 0xFF) - 1, seen = 0;
        for (int j = 0; j < n; j++) seen |= out[j] == i;
        if (i < 0 || i >= fos_nfilms || seen) continue;
        out[n++] = i;
    }
    return n;
}

static void fav_put(const int *f, int n)
{
    unsigned w[2] = { 0, 0 };
    for (int k = 0; k < n && k < FOS_NFAV; k++)
        w[k >> 2] |= (unsigned) (f[k] + 1) << (8 * (k & 3));
    fos_port_set(FS_FAV, (int) w[0]);
    fos_port_set(FS_FAV2, (int) w[1]);
}

/* the film starred, or its star taken off: 1 starred, 0 unstarred, -1 not starred, as FOS_NFAV are */
int fos_fav_toggle(int film)
{
    int f[FOS_NFAV], n = fos_fav_list(f);
    for (int k = 0; k < n; k++)
        if (f[k] == film)
        {
            for (; k < n - 1; k++) f[k] = f[k + 1];
            fav_put(f, n - 1);
            return 0;
        }
    if (n >= FOS_NFAV) return -1;
    f[n++] = film;
    fav_put(f, n);
    return 1;
}

static int is_fav(int film)
{
    for (int k = 0; k < nfavs; k++)
        if (favs[k] == film) return 1;
    return 0;
}

/* the shelf's list, and where the film stands on it, or -1 when the film is not on this shelf at
 * all.  The films loaded last need not hold the one in the camera, and the shelf opened on the first
 * of them instead, marking a stock the reader never chose and loading that one on SET */
static int shelf_list(int g, int film)
{
    int at = -1;
    group = g;
    nlist = 0;
    if (g == G_FAV)
    {
        for (int k = 0; k < nfavs; k++)
        {
            if (!fos_film_shown(favs[k])) continue;
            if (favs[k] == film) at = nlist;
            list[nlist++] = favs[k];
        }
        return at;
    }
    if (g == G_RECENT)
    {
        unsigned r = (unsigned) fos_port_get(FS_RECENT);
        for (int k = 0; k < FOS_NRECENT; k++, r >>= 8)
        {
            int i = (int) (r & 0xFF) - 1, seen = 0;
            for (int j = 0; j < nlist; j++) seen |= list[j] == i;
            if (i < 0 || i >= fos_nfilms || seen || !fos_film_shown(i)) continue;
            if (i == film) at = nlist;
            list[nlist++] = i;
        }
        return at;
    }
    for (int i = 0; i < fos_nfilms && nlist < MAX_LIST; i++)
        if (fos_films[i].group == g && fos_film_shown(i))
        {
            if (i == film) at = nlist;
            list[nlist++] = i;
        }
    return at;
}

/* the labels the shelf will show first, painted now rather than mid-glide */
static void paint_around(int at)
{
    for (int d = 0; d <= 2; d++)
    {
        if (at + d < nlist) ui_can(list[at + d]);
        if (d && at - d >= 0) ui_can(list[at - d]);
    }
}

/* While the shelf rests, the canisters the next turns of the dial bring in are made into sprites,
 * one each time round the loop: those up to AHEAD places either side of the middle. A turn of the
 * dial then finds its new canister ready, and the glide's frames don't wait for the card. Those
 * from AHEAD before to AHEAD after are marked as used first, so the one given up for a new sprite
 * is none of them */
#define AHEAD 4
typedef char sprs_hold_the_ones_ahead[MAX_SPR >= 2 * AHEAD + 1 ? 1 : -1];
typedef char cans_hold_one[MAX_CANS >= 1 ? 1 : -1];
static void paint_ahead()
{
    int want = -1;
    for (int d = 0; d <= AHEAD && want < 0; d++)
        for (int sg = 1; sg >= -1 && want < 0; sg -= 2)
        {
            int i = target + sg * d;
            if (i < 0 || i >= nlist) continue;
            if (spr_kept(list[i]) < 0) want = list[i];
        }
    /* no memory for it a moment ago: not asked for again each time round */
    if (want < 0 || want == ahead_failed) return;
    for (int d = AHEAD; d >= 0; d--)
        for (int sg = -1; sg <= 1; sg += 2)
        {
            int i = target + sg * d, k;
            if (i < 0 || i >= nlist || (k = spr_kept(list[i])) < 0) continue;
            sprs[k].used = ++spr_clock;
        }
    ahead_failed = spr_step(want) >= 0 ? -1 : want;
}

/* ---------------------------------------------------------------- the stage */

static float absf(float v) { return v < 0 ? -v : v; }

#ifndef ABS
#define ABS(v) ((v) < 0 ? -(v) : (v))
#endif

/* the stage's light at (x, y), 12-bit */
static int stage_lv(int x, int y)
{
    int dx = x - 360;
    int lv;
    if (y < FLOOR_Y - 6)
    {
        /* backdrop: a soft spotlight behind the middle canister */
        int dy = (y - 150) * 3 / 2;
        int d2 = (dx * dx + dy * dy) >> 4;
        int spot = d2 < 9000 ? (9000 - d2) * (9000 - d2) / 9000 * LV12(20) / 9000 : 0;
        lv = LV12(10) + spot + (FLOOR_Y - y) * LV12(3) / FLOOR_Y;
    }
    else
    {
        /* floor: a lit ellipse under the canister fading into the dark */
        int dy = (y - (FLOOR_Y + 4)) * 5;
        int d2 = (dx * dx + dy * dy) >> 4;
        int pool = d2 < 7000 ? (7000 - d2) * LV12(13) / 7000 : 0;
        int fall = fos_clamp((y - FLOOR_Y) * LV12(6) / 60, 0, LV12(6));
        lv = LV12(13) + pool - fall;
        if (y > FLOOR_Y + 40) lv = lv * (FOS_H - y) / (FOS_H - FLOOR_Y - 40);
        lv = fos_clamp(lv, LV12(4), LV_MAX);
    }
    /* the seam between backdrop and floor, very soft */
    if (y >= FLOOR_Y - 6 && y < FLOOR_Y + 2)
        lv = lv * (256 - (4 - ABS(y - (FLOOR_Y - 2))) * 10) / 256;
    return lv;
}

/* the stage: a backdrop lit from above, a floor, a pool of light in the
 * middle. The light changes slowly, so it is worked out every 8 px and
 * stepped in between; rows y0..y1-1 only. Kept apart from stage_bg, as
 * label_run is from draw_body, so the loop has the registers to itself:
 * inlined there it took a fifth more instructions */
__attribute__((noinline))
static void stage_work(int y0, int y1)
{
    const int mul = fos_ramp_mul[RAMP_GRAY];
    const int base = fos_ramp_base[RAMP_GRAY], last = fos_ramp_last[RAMP_GRAY];
    for (int y = y0; y < y1; y++)
    {
        uint8_t *row = &ui_bg[y * FOS_W];
        const uint8_t *bay = fos_bayer[y & 3];
        int p1 = stage_lv(0, y) * mul;
        for (int x = 0; x < FOS_W; x += 8)
        {
            int p0 = p1;
            p1 = stage_lv(x + 8, y) * mul;
            int p = p0, dp = (p1 - p0) >> 3;
            for (int i = 0; i < 8; i++, p += dp)
            {
                int q = ((p >> 16) + bay[i & 3]) >> 4;
                row[x + i] = base + (q > last ? last : q);
            }
        }
    }
}

/* The stage as it was last worked out, kept while the shelf is up: it is the same on every shelf,
 * and working it out again (a shelf changed, a roll loaded, a film starred, a new minute) took as
 * long as two frames of the glide. Without the room for it, it is worked out each time, as before */
static int stage_no_room;           /* asked for and not given: not asked for again until the shelf is left */

static void stage_bg(int y0, int y1)
{
    if (stage_kept)
    {
        memcpy(&ui_bg[y0 * FOS_W], &stage_kept[y0 * FOS_W], (y1 - y0) * FOS_W);
        return;
    }
    stage_work(y0, y1);
    if (y0 != 0 || y1 != FOS_H || stage_no_room) return;
    stage_kept = fos_port_alloc(FOS_W * FOS_H);
    if (stage_kept) memcpy(stage_kept, ui_bg, FOS_W * FOS_H);
    else stage_no_room = 1;
}

/* a soft contact shadow under a canister */
static void contact_shadow(int cx, int y, int rx, int ry, int strength)
{
    if (rx <= 0 || ry <= 0) return;
    int x0 = fos_clamp(cx - rx, cv->cx0, cv->cx1), x1 = fos_clamp(cx + rx, cv->cx0, cv->cx1);
    int y0 = fos_clamp(y - ry, cv->cy0, cv->cy1), y1 = fos_clamp(y + ry, cv->cy0, cv->cy1);
    int sx = 65536 / rx, sy = 65536 / ry;       /* 1/256 of the radius per px */
    for (int j = y0; j < y1; j++)
    {
        int dy = ((j - y) * sy) >> 8;
        if (dy * dy >= 65536) continue;
        /* only the part of the row inside the ellipse */
        int half = (fos_isqrt(65536 - dy * dy) * rx >> 8) + 1;
        int xa = fos_clamp(cx - half, x0, x1), xb = fos_clamp(cx + half + 1, xa, x1);
        int dx8 = (xa - cx) * sx;
        uint8_t *p = &cv->px[j * cv->pitch + xa];
        for (int i = xa; i < xb; i++, p++, dx8 += sx)
        {
            int dx = dx8 >> 8;
            int d2 = (dx * dx + dy * dy) >> 8;
            if (d2 >= 256) continue;
            int k = 256 - ((strength * (((256 - d2) * (256 - d2)) >> 8)) >> 8);
            *p = fos_darken(*p, k, i, j);
        }
    }
}

/* ---------------------------------------------------------------- screen */

void shelf_enter(int arg)
{
    exp_sel = fos_clamp(fos_port_get(FS_EXP), 0, FOS_NEXP - 1);
    exp_prev = exp_sel;
    exp_roll.x = 1; exp_roll.v = 0;
    /* the camera's roll, read now: the copy taken when the film OS opened goes stale as soon as a roll
     * is loaded or rewound anywhere else, and a stale one opens the shelf on the film before the one
     * in the camera, which reads as the previous stock being the selection (the tester's report) */
    fos_port_roll(&ui_roll);
    int film = ui_roll.loaded && ui_roll.shot < ui_roll.exposures ? ui_roll.film : fos_port_get(FS_FILM);
    film = fos_clamp(film, 0, fos_nfilms - 1);
    /* the starred films, if the film is one; else the films loaded last, if any have been; else the
     * film's own shelf */
    nfavs = fos_fav_list(favs);
    target = shelf_list(G_FAV, film);
    if (target < 0) target = shelf_list(G_RECENT, film);
    if (target < 0) target = shelf_list(fos_films[film].group, film);  /* not among those loaded last */
    if (target < 0) target = 0;                                        /* nor on its own shelf: the first */
    for (int g = 0; g < NSHELVES; g++) group_at[g] = 0;
    group_at[group] = target;
    drop.x = 0; drop.v = 0;
    pos.x = target; pos.v = 0;
    ui_coarse = 0;
    /* arriving from elsewhere: the shelf glides in from one film over */
    if (arg == 0) pos.x = target - 0.6f;
    nudge = 0;
    down_held = 0;
    asking = 0;
    sheet.x = 0; sheet.v = 0;
    loading = 0;
    sheet_drawn = 0;
    sm_state = SM_OFF;
    sm_have = 0;
    char path[64];
    sample_path(path, sizeof(path), 0);
    void *f = fos_port_open(path, 0);
    has_samples = f != 0;
    if (f) fos_port_close(f);
    /* the roll's length first: a label painted before it is said would be painted for the length
     * the shelf was left with (INFO, and no film loaded), and again in the first frame */
    ui_cans_exposures(fos_exposure_choices[exp_sel]);
    ahead_failed = -1;
    paint_around(target);
    bake();
}

void shelf_leave()
{
    /* the stage's memory is for the shelf only: the darkroom wants all there is */
    fos_port_free(stage_kept);
    stage_kept = 0;
    stage_no_room = 0;
    fos_port_free(spr_scratch);
    spr_scratch = 0;
    if (sm_have) fos_print_free(&sm_print);
    sm_have = 0;
    if (sm_state != SM_OFF) fos_port_palette();
    sm_state = SM_OFF;
    ui_coarse = 0;
}

static int roll_in_progress()
{
    return ui_roll.loaded && ui_roll.shot < ui_roll.exposures;
}

static void start_loading()
{
    loading = 1;
    load_t = 0;
    asking = 0;
    bake();
    fos_port_set(FS_FILM, list[target]);
    fos_port_set(FS_EXP, exp_sel);
    /* to the front of the films loaded last */
    unsigned old = (unsigned) fos_port_get(FS_RECENT), now = (unsigned) list[target] + 1;
    for (int k = 0, n = 1; k < FOS_NRECENT && n < FOS_NRECENT; k++, old >>= 8)
        if ((old & 0xFF) && (old & 0xFF) != (unsigned) list[target] + 1)
            now |= (old & 0xFF) << (8 * n++);
    fos_port_set(FS_RECENT, (int) now);
    fos_port_action(FA_LOAD, list[target], exp_sel);
    fos_port_roll(&ui_roll);
}

/* what the next frame changes: the whole screen while the sheet or the
 * loading animation is up, else the band between status bar and hints */
static void shelf_damage()
{
    if (loading || asking || sheet.x > 0 || sheet_drawn || sm_state != SM_OFF) ui_damage_all();
    else ui_damage(shelf_band_y0(), drop.x > 0.002f ? MOVING_Y1 : CANS_Y1);
}

/* ---------------------------------------------------------------- the sample */

static void sm_load()
{
    char path[64];
    if (sm_have) fos_print_free(&sm_print);
    sm_have = 0;
    sample_path(path, sizeof(path), list[target]);
    sm_have = fos_print_load(path, &sm_print);
    /* made with another set of films: not this one's */
    if (sm_have && sm_print.film != list[target]) { fos_print_free(&sm_print); sm_have = 0; }
    if (!sm_have)
    {
        char msg[96];
        snprintf(msg, sizeof(msg), "shelf: no sample in %s", path);
        fos_port_log(msg);
    }
    sm_dirty = 1;
}

static void sm_palette(int k)
{
    static const uint8_t black[1][3] = { { 0, 0, 0 } };
    if (sm_have) fos_port_photo((const uint8_t (*)[3]) sm_print.pal, FOS_PRINT_COLOURS, k);
    else fos_port_photo(black, 1, k);
}

static void sm_go(int next)
{
    if (sm_state == SM_OUT) return;
    sm_next = next;
    sm_state = SM_OUT;
    sm_t = 0;
}

static void sample_key(int k)
{
    if (sm_state != SM_SHOW) return;
    switch (k)
    {
        case FK_LEFT: case FK_WHEEL_L: case FK_RIGHT: case FK_WHEEL_R:
        {
            /* the next film on this shelf; the shelf follows */
            int to = target + (k == FK_LEFT || k == FK_WHEEL_L ? -1 : 1);
            if (to < 0 || to >= nlist) break;
            target = to;
            group_at[group] = target;
            sm_go(SM_NEXT_LOAD);
            break;
        }
        case FK_INFO:
            sm_info = !sm_info;
            sm_dirty = 1;
            break;
        case FK_SET:
            sm_go(SM_NEXT_ROLL);
            break;
        case FK_MENU: case FK_PLAY: case FK_HOME:
            sm_go(SM_NEXT_BACK);
            break;
    }
}

static int sample_update(int dt)
{
    sm_t += dt;
    switch (sm_state)
    {
        case SM_WAIT:
            /* once the screen is black in the film OS's colours, the picture */
            if (!sm_black) return 1;
            sm_load();
            sm_palette(0);
            sm_state = SM_IN;
            sm_t = 0;
            return 1;
        case SM_IN:
            sm_palette(fos_clamp(sm_t * 256 / SM_FADE_MS, 0, 256));
            if (sm_t >= SM_FADE_MS) sm_state = SM_SHOW;
            return 1;
        case SM_OUT:
            sm_palette(fos_clamp(256 - sm_t * 256 / SM_FADE_MS, 0, 256));
            if (sm_t < SM_FADE_MS) return 1;
            if (sm_next == SM_NEXT_LOAD)
            {
                sm_load();
                sm_state = SM_IN;
                sm_t = 0;
                return 1;
            }
            /* back to the shelf's colours, on black, at the film shown last */
            sm_state = SM_OFF;
            if (sm_have) fos_print_free(&sm_print);
            sm_have = 0;
            memset(cv->px, fos_ix(FC(RAMP_GRAY, 0)), FOS_W * FOS_H);
            fos_port_present(cv->px, FOS_W, 0, FOS_H);
            fos_port_palette();
            pos.x = target; pos.v = 0;
            paint_around(target);
            ui_clobbered = 1;
            if (sm_next == SM_NEXT_ROLL)
            {
                if (roll_in_progress()) asking = 1;
                else start_loading();
            }
            shelf_damage();
            return 1;
    }
    return 0;
}

static void sample_draw()
{
    if (sm_state == SM_WAIT)
    {
        memset(cv->px, fos_ix(FC(RAMP_GRAY, 0)), FOS_W * FOS_H);
        ui_coarse = 0;              /* no canister is left on it */
        ui_clobbered = 0;
        ui_damage_all();
        sm_black = 1;
        return;
    }
    if (sm_state == SM_OUT) return;         /* what is fading out stays as it was */
    if (!sm_dirty && !ui_clobbered) return;
    sm_dirty = 0;
    ui_clobbered = 0;
    const struct fos_film *f = &fos_films[list[target]];
    if (sm_have) memcpy(cv->px, sm_print.px, FOS_W * FOS_H);
    else
    {
        memset(cv->px, PX_BLACK, FOS_W * FOS_H);
        ui_photo_text(&fos_font_md, 360, 244, T("No sample for this film"), 0, 1);
    }
    if (sm_info)
    {
        char b[96];
        int y = FOS_H - SM_INFO_H;
        memset(&cv->px[y * cv->pitch], PX_PANEL, FOS_W * SM_INFO_H);
        memset(&cv->px[y * cv->pitch], PX_LINE, FOS_W);
        int x = 20 + ui_photo_text(&fos_font_xs, 20, y + 28, T("SAMPLE"), 1, 0);
        snprintf(b, sizeof(b), "%s %s " T_DOT " ISO %d " T_DOT " %s", f->brand, f->name, f->box_iso, f->process);
        ui_photo_text(&fos_font_sm, x + 14, y + 28, b, 0, 0);
        ui_photo_text(&fos_font_xs, FOS_W - 20, y + 28, T("SET LOAD   PLAY BACK"), 0, 2);
    }
    ui_damage_all();
}

/* ---------------------------------------------------------------- keys */

/* TRASH, or DOWN held on a camera with no trash button (fos_star_hold): the film in the middle
 * starred, or its star taken off. Unstarred on the starred shelf, it leaves it, and the next one comes
 * to the middle; the last one gone, the shelf is the film's own */
static void star_key()
{
    int film = list[target], r = fos_fav_toggle(film);
    char b[200];
    nfavs = fos_fav_list(favs);
    if (r < 0)
        snprintf(b, sizeof(b), T("Favorites are full (%d): unstar one first"), FOS_NFAV);
    else if (r)
        snprintf(b, sizeof(b), T("%s starred (%d of %d)"), fos_films[film].name, nfavs, FOS_NFAV);
    else
        snprintf(b, sizeof(b), T("%s unstarred"), fos_films[film].name);
    ui_toast(b);
    if (r < 0) return;
    if (group == G_FAV)
    {
        shelf_list(G_FAV, -1);
        if (nlist)
            target = fos_clamp(target, 0, nlist - 1);
        else
        {
            target = shelf_list(fos_films[film].group, film);
            if (target < 0) target = 0;
            drop.x = 1; drop.v = 0;
            drop_dir = 1;
        }
        group_at[group] = target;
        paint_around(target);
    }
    /* the starred shelf's tab comes or goes, and the badge on the canister */
    bake();
    ui_clobbered = 1;
}

/* the next shelf up or down (skipping empty ones), at the film last chosen there */
static void next_shelf(int dir)
{
    int from = group, g = group, at = 0;
    group_at[group] = target;
    while (shelf_order[at] != group) at++;
    do
    {
        at = (at + dir + NSHELVES) % NSHELVES;
        g = shelf_order[at];
        shelf_list(g, -1);
    }
    while (!nlist && g != from);
    target = fos_clamp(group_at[g], 0, nlist - 1);
    pos.x = target; pos.v = 0;
    drop.x = 1; drop.v = 0;
    drop_dir = dir;
    /* no label is painted here: the canisters drop in out of the dark, the middle one
     * first, and each is painted in the frame that first shows it (draw_canisters).
     * Painting the seven of them before the first frame held the shelf's change back */
    bake();
    ui_clobbered = 1;
}

/* a press of the rear dial ended. Where the star is DOWN held, DOWN let go before its first repeat
 * was a press: the next shelf, which waited for this to know */
void shelf_released(int k)
{
    if (k != FK_DOWN || !down_held) return;
    int pressed = down_held == 1;
    down_held = 0;
    if (!pressed || loading || sm_state != SM_OFF || asking) return;
    next_shelf(1);
    shelf_damage();
}

void shelf_key(int k)
{
    if (loading) return;
    /* the top dial: the shelves while browsing, the wheel in the sample and the question */
    if ((sm_state != SM_OFF || asking) && (k == FK_DIAL_L || k == FK_DIAL_R))
        k = k == FK_DIAL_L ? FK_WHEEL_L : FK_WHEEL_R;
    if (sm_state != SM_OFF)
    {
        sample_key(k);
        shelf_damage();
        return;
    }
    if (asking)
    {
        if (k == FK_SET) start_loading();
        else if (k == FK_MENU || k == FK_LEFT || k == FK_RIGHT || k == FK_WHEEL_L || k == FK_WHEEL_R)
            asking = 0;
        shelf_damage();
        return;
    }
    switch (k)
    {
        case FK_LEFT: case FK_WHEEL_L:
            if (target > 0) target--; else nudge = -1;
            break;
        case FK_RIGHT: case FK_WHEEL_R:
            if (target < nlist - 1) target++; else nudge = 1;
            break;
        case FK_DOWN:
            if (fos_star_hold)
            {
                /* the press waits to know which it is (shelf_released); still down at its first
                 * repeat it is the star, and the repeats after that are of the same hold. A hold
                 * whose release never came is given up on, as fos_ui_run gives up repeating it */
                if (down_held && ui_now - down_at > 3000) down_held = 0;
                if (!down_held) { down_held = 1; down_at = ui_now; }
                else if (down_held == 1 && ui_now - down_at >= STAR_HOLD_MS) { down_held = 2; star_key(); }
                break;
            }
            /* fall through */
        case FK_UP: case FK_DIAL_L: case FK_DIAL_R:
            next_shelf(k == FK_DOWN || k == FK_DIAL_R ? 1 : -1);
            break;
        case FK_INFO:
            exp_prev = exp_sel;
            exp_sel = (exp_sel + (k == FK_UP ? FOS_NEXP - 1 : 1)) % FOS_NEXP;
            exp_roll.x = 0; exp_roll.v = 0;
            ui_cans_exposures(fos_exposure_choices[exp_sel]);
            break;
        case FK_SET:
            if (roll_in_progress()) asking = 1;
            else start_loading();
            break;
        case FK_MENU:
            if (ui_from() == SCR_HOME) ui_go(SCR_HOME, HOME_FILM, GO_POP);
            else ui_leave();
            break;
        case FK_PLAY:
            if (has_samples)
            {
                /* the canisters settle where they are going first */
                pos.x = target; pos.v = 0;
                sm_state = SM_WAIT;
                sm_t = 0;
                sm_black = 0;
                break;
            }
            ui_go(SCR_HOME, 0, GO_POP);
            break;
        case FK_HOME:
            star_key();
            break;
    }
    shelf_damage();
}

int shelf_update(int dt)
{
    if (sm_state != SM_OFF) return sample_update(dt);
    int moving = 0;
    char clock[16];
    fos_port_clock(clock, sizeof(clock));
    if (strcmp(clock, baked_clock))
    {
        /* a new minute: only the status bar changes */
        stage_bg(0, STATUS_H);
        ui_to_bg(1);
        ui_status_bar(T("FILM"));
        ui_to_bg(0);
        memcpy(baked_clock, clock, sizeof(baked_clock));
        ui_damage(0, STATUS_H);
        ui_clobbered = 1;
    }
    float goal = target + (nudge ? nudge * 0.18f : 0);
    moving |= spring_step(&pos, goal, dt, 2.1f, 0.86f);
    if (nudge && absf(pos.x - goal) < 0.05f) nudge = 0;
    moving |= spring_step(&exp_roll, 1, dt, 3.2f, 0.9f);
    moving |= spring_step(&sheet, asking ? 1 : 0, dt, 3.0f, 0.95f);
    moving |= spring_step(&drop, 0, dt, 2.6f, 0.9f);
    if (loading)
    {
        load_t += dt;
        moving = 1;
        if (load_t > 1900) ui_leave();
    }
    if (!moving && ui_coarse)
    {
        /* put at rest with the coarse canisters still on screen (gliding to rest it never is: its
         * last frames are slower than COARSE_V). Drawn once more, whole */
        moving = 1;
    }
    if (moving)
        shelf_damage();
    else if (!loading && !asking && ui_settled())
        paint_ahead();
    return moving;
}

/* ---------------------------------------------------------------- drawing */

/* a five-pointed star, point up, centred on (cx8, cy8), its points r8 out (1/256 px): the pentagon
 * inside and a triangle for each point, each of them convex */
static void draw_star(int cx8, int cy8, int r8, fcol c, int alpha)
{
    int ox[5], oy[5], ix[5], iy[5], ri = r8 * 2 / 5;
    for (int k = 0; k < 5; k++)
    {
        int ao = 49152 + k * 13107, ai = ao + 6554;     /* 0..65535 a turn; 49152 is straight up */
        ox[k] = cx8 + (fos_cos(ao) * r8 >> 12); oy[k] = cy8 + (fos_sin(ao) * r8 >> 12);
        ix[k] = cx8 + (fos_cos(ai) * ri >> 12); iy[k] = cy8 + (fos_sin(ai) * ri >> 12);
    }
    int pent[10];
    for (int k = 0; k < 5; k++) { pent[2 * k] = ix[k]; pent[2 * k + 1] = iy[k]; }
    fos_convex(cv, pent, 5, c, alpha);
    for (int k = 0; k < 5; k++)
    {
        int j = (k + 4) % 5;
        int tri[6] = { ix[j], iy[j], ox[k], oy[k], ix[k], iy[k] };
        fos_convex(cv, tri, 3, c, alpha);
    }
}

/* The canister in the middle is bigger and lit. One arriving grows and lights up over its last
 * MID_REACH of a place, one leaving shrinks and dims over its first: so only one canister at a time
 * is on its way (the big sprite made smaller, fos_spr_put_scaled), and a frame of a glide costs what
 * it did when they were all one size. How near the middle, 1 in it to 0 at MID_REACH and beyond: */
#define MID_REACH 0.5f
static float mid_near(float d)
{
    return 1 - clampf(absf(d) / MID_REACH, 0, 1);
}

/* a canister's light, 1/256, at d places from the middle */
static int light_at(float d)
{
    return LIGHT_SIDE + (int) (mid_near(d) * (256 - LIGHT_SIDE));
}

/* and its size, 1/256 */
static int scale_at(float d)
{
    float n = mid_near(d);
    n = n * n * (3 - 2 * n);
    return CAN_SCALE + (int) (n * (MID_SCALE - CAN_SCALE) + 0.5f);
}

/* and where it stands: the bigger one has more room either side */
static int x_at(float d, float spread)
{
    float ad = absf(d), n = clampf(ad, 0, 1);
    float x = (n * MID_SPACING + (ad - n) * CAN_SPACING) * spread + 0.5f;
    return 360 + (int) (d < 0 ? -x : x);
}

/* the shelf's canisters. Those standing still out of the middle are their dim sprites copied; the
 * ones in the middle or on their way to it or from it are the lit sprite in their light. lift_mid,
 * spread, fade_sides and leader_mid are the loading's: the middle canister is drawn whole then, as
 * its leader is pulled out */
static void draw_canisters(float lift_mid, float spread, float fade_sides, int leader_mid)
{
    int t0 = fos_port_ms(), paint0 = ui_paint_ms;
    remap_init();
    /* left to right, the middle one last: a leader lies behind the canister to its right */
    int order[8], n = 0, mid = -1;
    for (int i = 0; i < nlist && n < 8; i++)
    {
        float d = i - pos.x;
        if (absf(d) > 2.7f) continue;
        if (absf(d) < 0.5f) mid = i;
        else order[n++] = i;
    }
    if (mid >= 0) order[n++] = mid;

    ui_coarse = 0;
    for (int k = 0; k < n; k++)
    {
        int i = list[order[k]];
        float d = order[k] - pos.x;
        int is_mid = order[k] == mid;
        int cx = x_at(d, spread);
        int light = light_at(d), scale = scale_at(d), dy = 0;
        if (is_mid) dy = (int) -lift_mid;
        else light = (int) (light * (1 - fade_sides));
        if (drop.x > 0.002f)
        {
            /* a new shelf: its canisters drop in from above (or rise from below), the far ones a little later */
            float t = clampf(drop.x * (1 + absf(d) * 0.25f), 0, 1);
            dy -= (int) (t * DROP_REACH * drop_dir);
            light = (int) (light * (1 - t));
        }
        if (light <= 4) continue;
        int top = FLOOR_Y + dy - fos_can_height(scale) - 14;
        if (is_mid && leader_mid)
        {
            /* loading: the leader is pulled out of this one, so it is drawn whole */
            struct fos_can_pose p = { .cx8 = cx << 8, .floor_y = FLOOR_Y + dy, .scale = scale, .light = 256,
                                      .leader = leader_mid, .reflect = 48 };
            contact_shadow(cx, p.floor_y, fos_can_width(scale) * 6 / 10, 7 * scale / 256 + 2, 150);
            fos_can_draw(cv, ui_can(i), &p);
        }
        else
        {
            int s = spr_kept(i);
            if (s >= 0) sprs[s].used = ++spr_clock;
            if (s < 0)
            {
                /* its sprites not made yet (or no room for them): drawn whole, as the shelf before
                 * Film OS 2 drew every canister; they are made when the shelf next rests */
                struct fos_can_pose p = { .cx8 = cx << 8, .floor_y = FLOOR_Y + dy, .scale = scale, .light = light,
                                          .leader = 256 };
                fos_can_draw(cv, ui_can(i), &p);
            }
            else if (scale == CAN_SCALE)
            {
                /* beside the middle: the small sprite, as dim as it stands there or dimmer */
                const struct fos_spr *sp = sprs[s].dim;
                const uint8_t *rm = light < LIGHT_SIDE - 8 ? remap[fos_clamp(light * 16 / LIGHT_SIDE, 0, 15)] : 0;
                fos_spr_put(cv, sp, cx - SPR_BOX_X + sp->ox, SPR_TOP + dy + sp->oy, rm);
            }
            else
            {
                /* in the middle the big sprite as it is; on its way there or from there the same one
                 * smaller, about its foot */
                const struct fos_spr *sp = sprs[s].lit;
                const uint8_t *rm = light < 248 ? remap[fos_clamp(light * 16 / 256, 0, 15)] : 0;
                fos_spr_put_scaled(cv, sp, cx, FLOOR_Y + dy, SPR_BOX_X, FLOOR_Y - SPR_TOP, scale * 256 / MID_SCALE, rm);
            }
        }

        /* the film that is in the camera wears a tag: where a small canister's top is, whatever its
         * size (over the big one's cap: above it are the shelves' names) */
        if (roll_in_progress() && i == ui_roll.film && !loading)
        {
            const char *t = T("IN CAMERA");
            int tw = fos_text_w(&fos_font_xs, t, 24);
            int tag = FLOOR_Y + dy - fos_can_height(CAN_SCALE) - 14;
            fos_rrect(cv, cx - tw / 2 - 10, tag - 13, tw + 20, 20, 10, FC(RAMP_AMBER, 186 * light / 256), OPAQUE);
            fos_text_c(cv, &fos_font_xs, cx, tag + 2, t, FC(RAMP_GRAY, 14), OPAQUE, 24);
        }
        /* a starred one a star, beside its top */
        if (is_fav(i) && !loading)
        {
            int w = fos_can_width(scale);
            draw_star((cx << 8) + w * 128 + 8 * scale, (top + 36) * 256, 9 * scale, C_ACCENT,
                      light >= 250 ? OPAQUE : light);
        }
    }
    ui_cans_ms += fos_port_ms() - t0 - (ui_paint_ms - paint0);
}

/* chips under the name: fixed sizes, so only the values change */
#define CHIP_H 26
/* i18n: xs */
static const char *chip_labels[3] = { "ISO", N_("PROCESS"), N_("EXP") };
static const char *chip_widest[3] = { "800", "C-41", "36" };
static int chip_x[3], chip_w[3], chip_vx[3];

static void chips_layout()
{
    int total = 0;
    for (int i = 0; i < 3; i++)
    {
        int lw = fos_text_w(&fos_font_xs, T(chip_labels[i]), 24);
        int vw = fos_text_w(&fos_font_mdb, chip_widest[i], 0);
        chip_w[i] = lw + vw + 32;
        total += chip_w[i] + (i ? 10 : 0);
    }
    int x = 360 - total / 2;
    for (int i = 0; i < 3; i++)
    {
        chip_x[i] = x;
        chip_vx[i] = x + 12 + fos_text_w(&fos_font_xs, T(chip_labels[i]), 24) + 8;
        x += chip_w[i] + 10;
    }
}

/* i18n-fn: xs */
static const char *shelf_name(int g)
{
    return g == G_FAV ? T("FAVORITES") : g == G_RECENT ? T("RECENT") : T(fos_group_names[g]);
}

static int shelf_shown(int g, int recent)
{
    if (g == G_FAV) return nfavs > 0;
    if (g == G_RECENT) return recent;
    /* a shelf with none of the films has no tab */
    for (int i = 0; i < fos_nfilms; i++)
        if (fos_films[i].group == g && fos_film_shown(i)) return 1;
    return 0;
}

static void draw_static(int alpha)
{
    /* seven don't fit the row: with the samples, MENU's Back goes (MENU goes back on every screen) */
    struct hint h[] = { { "<>", T("Film") }, { "^v", T("Shelf") }, { FOS_KEY_INFO, T("Exposures") },
                        { "SET", roll_in_progress() ? (ui_realistic() ? T("Rewind & load") : T("Finish & load")) : T("Load") },
                        { fos_star_hold ? "_v" : FOS_KEY_TRASH, T("Star") }, { "MENU", T("Back") } };
    if (has_samples) h[5] = (struct hint) { "PLAY", T("Sample") };
    if (alpha >= OPAQUE) ui_hints(h, 6);
    /* the shelves, this one lit; the starred films' and the last loaded only once there are some */
    const struct fos_font *tf = &fos_font_xs;
    int tw = -30, recent = fos_port_get(FS_RECENT) != 0;
    for (int k = 0; k < NSHELVES; k++)
        if (shelf_shown(shelf_order[k], recent)) tw += fos_text_w(tf, shelf_name(shelf_order[k]), 64) + 30;
#ifdef FOS_BIGUI
    /* long shelf names: the normal UI's size */
    if (tw > FOS_W - 48)
    {
        tf = &fos_font_xs_fine;
        tw = -30;
        for (int k = 0; k < NSHELVES; k++)
            if (shelf_shown(shelf_order[k], recent)) tw += fos_text_w(tf, shelf_name(shelf_order[k]), 64) + 30;
    }
#endif
    int tx = 360 - tw / 2;
    for (int k = 0; k < NSHELVES; k++)
    {
        int g = shelf_order[k];
        if (!shelf_shown(g, recent)) continue;
        int w = fos_text_w(tf, shelf_name(g), 64);
        fos_text(cv, tf, tx, TABS_Y, shelf_name(g), g == group ? C_ACCENT : C_TEXT3, alpha, 64);
        if (g == group) fos_rrect(cv, tx + w / 2 - 8, TABS_Y + 6, 16, 3, 1, C_ACCENT, alpha);
        tx += w + 30;
    }
    for (int i = 0; i < 3; i++)
    {
        int exp = i == 2;
        fos_rrect(cv, chip_x[i], CHIPS_Y, chip_w[i], CHIP_H, CHIP_H / 2, exp ? FC(RAMP_GRAY, 24) : FC(RAMP_GRAY, 17), alpha);
        fos_rrect_line(cv, chip_x[i], CHIPS_Y, chip_w[i], CHIP_H, CHIP_H / 2, 1, exp ? C_ACCENT2 : FC(RAMP_GRAY, 46), alpha);
        fos_text(cv, &fos_font_xs, chip_x[i] + 12, CHIPS_Y + 18, T(chip_labels[i]), C_TEXT3, alpha, 24);
    }
    int n = nlist, x0 = 360 - n * 6;
    for (int i = 0; i < n; i++)
        fos_disc(cv, (x0 + i * 12 + 6) * 256, DOTS_Y * 256, 2 * 256, FC(RAMP_GRAY, 60), alpha);
}

/* the stage and everything that doesn't move, drawn once; while a roll
 * loads, only the stage stays */
static void bake()
{
    stage_bg(0, FOS_H);
    ui_to_bg(1);
    ui_status_bar(T("FILM"));
    chips_layout();
    if (!loading) draw_static(OPAQUE);
    ui_to_bg(0);
    fos_port_clock(baked_clock, sizeof(baked_clock));
}

static void draw_dot_marker()
{
    /* the current film: a short amber bar sliding with the carousel */
    int x0 = 360 - nlist * 6;
    float px = x0 + clampf(pos.x, 0, nlist - 1) * 12 + 6;
    fos_rrect(cv, (int) px - 7, DOTS_Y - 2, 14, 4, 2, C_ACCENT, OPAQUE);
}

/* The film's name block, kept for fading: per pixel its ink (high
 * nibble) and coverage (low nibble), so a frame of the glide blends the
 * pixels without decoding the glyphs again. */
#define INFO_Y0 (BRAND_Y - 16)
#define INFO_Y1 (DESC_Y + 8)
#define INFO_H  (INFO_Y1 - INFO_Y0)

static void info_build(int film)
{
    const struct fos_film *f = &fos_films[film];
    const struct { const struct fos_font *font; int y; const char *s; int track; } part[3] =
    {
        { &fos_font_xs, BRAND_Y, f->brand, 64 },
        { &fos_font_xl, NAME_Y, f->name, 0 },
        { &fos_font_sm, DESC_Y, T(f->desc), 0 },
    };
    memset(info_mask, 0, FOS_W * INFO_H);
    info_x0 = FOS_W; info_x1 = 0;
    for (int i = 0; i < 3; i++)
    {
        uint8_t map[16];
        map[0] = 0;
        for (int v = 1; v < 16; v++) map[v] = (i + 1) << 4 | v;
        int w = fos_text_w(part[i].font, part[i].s, part[i].track);
        int x = 360 - w / 2;
        fos_text_map(info_mask, FOS_W, FOS_W, INFO_H, part[i].font, x, part[i].y - INFO_Y0, part[i].s, map, part[i].track);
        if (x - 4 < info_x0) info_x0 = fos_clamp(x - 4, 0, FOS_W);
        if (x + w + 4 > info_x1) info_x1 = fos_clamp(x + w + 4, 0, FOS_W);
    }
    for (int j = 0; j < INFO_H; j++)
    {
        const uint8_t *m = &info_mask[j * FOS_W];
        int a = info_x0, b = info_x1;
        while (a < b && !m[a]) a++;
        while (b > a && !m[b - 1]) b--;
        info_row0[j] = a; info_row1[j] = b;
    }
    info_film = film;
}

/* the block at opacity alpha, moved xo px. Grey ink over the grey stage
 * blends as levels of one ramp, which is cheap; the few pixels of the
 * amber brand take the full blend. */
static void info_fade(int alpha, int xo)
{
    const fcol inks[4] = { 0, C_ACCENT, C_TEXT, C_TEXT2 };
    int ink_lv[4];
    for (int i = 1; i < 4; i++)
        ink_lv[i] = FC_RAMP(inks[i]) == RAMP_GRAY ? LV12(FC_LEVEL(inks[i])) : -1;
    const int mul = fos_ramp_mul[RAMP_GRAY], base = fos_ramp_base[RAMP_GRAY], last = fos_ramp_last[RAMP_GRAY];
    int ka = alpha * 17;                        /* coverage 15 at full opacity -> 255 */
    for (int j = 0; j < INFO_H; j++)
    {
        int y = INFO_Y0 + j;
        if (y < cv->cy0 || y >= cv->cy1) continue;
        int xa = fos_clamp(info_row0[j], cv->cx0 - xo, cv->cx1 - xo), xb = fos_clamp(info_row1[j], xa, cv->cx1 - xo);
        const uint8_t *m = &info_mask[j * FOS_W];
        uint8_t *row = &cv->px[y * cv->pitch + xo];
        uint8_t bay[4];
        for (int k = 0; k < 4; k++)
            bay[k] = fos_bayer[y & 3][(k + xo) & 3];
        for (int x = xa; x < xb; x++)
        {
            int v = m[x];
            if (!v) continue;
            int op = ((v & 15) * ka) >> 8;
            int k = v >> 4, d = row[x];
            if (ink_lv[k] >= 0 && fos_rev_ramp[d] == RAMP_GRAY)
            {
                int lv = fos_rev_lv[d] + (((ink_lv[k] - fos_rev_lv[d]) * op) >> 8);
                int q = (((lv * mul) >> 16) + bay[x & 3]) >> 4;
                row[x] = base + (q > last ? last : q);
            }
            else
                row[x] = fos_mix(d, FC_RAMP(inks[k]), LV12(FC_LEVEL(inks[k])), op);
        }
    }
}

/* what draw_info shows, as one number: it draws again only when this changes */
static int info_sig = -1;

static int info_now()
{
    int place = (int) (pos.x + 100.5f) - 100;
    place = fos_clamp(place, 0, nlist - 1);
    int alpha = (int) ((1 - drop.x) * 256);
    int roll = (int) (exp_roll.x * 64);
    return ((list[place] * 2 + is_fav(list[place])) * 257 + alpha) * 65 * FOS_NEXP + roll * FOS_NEXP + exp_sel;
}

/* The film in the middle's name, chips and exposures. Film OS 2: the name changes at once when the
 * film in the middle does (it no longer fades and slides with every frame of a glide, which cost as
 * much as the canisters); it fades in only with a new shelf's canisters */
static void draw_info()
{
    int place = (int) (pos.x + 100.5f) - 100;
    place = fos_clamp(place, 0, nlist - 1);
    int ni = list[place];
    float a = 1 - drop.x;
    a = a * a * (3 - 2 * a);
    int alpha = (int) (a * 256);
    int xo = 0;
    const struct fos_film *f = &fos_films[ni];

    if (alpha > 0)
    {
        if (!info_mask) info_mask = fos_port_alloc(FOS_W * INFO_H);
        if (alpha < OPAQUE && info_mask)
        {
            if (info_film != ni) info_build(ni);
            info_fade(alpha, xo);
        }
        else
        {
            fos_text_c(cv, &fos_font_xs, 360 + xo, BRAND_Y, f->brand, C_ACCENT, alpha, 64);
            fos_text_c(cv, &fos_font_xl, 360 + xo, NAME_Y, f->name, C_TEXT, alpha, 0);
            fos_text_c(cv, &fos_font_sm, 360 + xo, DESC_Y, T(f->desc), C_TEXT2, alpha, 0);
        }
        /* a starred film: a star before its brand */
        if (is_fav(ni))
            draw_star((360 + xo - fos_text_w(&fos_font_xs, f->brand, 64) / 2 - 16) * 256, (BRAND_Y - 5) * 256, 7 * 256,
                      C_ACCENT, alpha);
        char b[16];
        snprintf(b, sizeof(b), "%d", f->box_iso);
        fos_text(cv, &fos_font_mdb, chip_vx[0], CHIPS_Y + 19, b, C_TEXT, alpha, 0);
        fos_text(cv, &fos_font_mdb, chip_vx[1], CHIPS_Y + 19, f->process, C_TEXT, alpha, 0);
    }

    /* exposures: the number rolls up or down when it changes */
    struct fos_canvas save = *cv;
    fos_clip(cv, chip_vx[2] - 4, CHIPS_Y + 3, chip_x[2] + chip_w[2] - 8, CHIPS_Y + CHIP_H - 3);
    char nb[8], ob[8];
    snprintf(nb, sizeof(nb), "%d", fos_exposure_choices[exp_sel]);
    snprintf(ob, sizeof(ob), "%d", fos_exposure_choices[exp_prev]);
    int dy = (int) ((1 - exp_roll.x) * 20);
    fos_text(cv, &fos_font_mdb, chip_vx[2], CHIPS_Y + 19 + dy, nb, C_ACCENT, OPAQUE, 0);
    if (exp_roll.x < 1)
        fos_text(cv, &fos_font_mdb, chip_vx[2], CHIPS_Y + 19 + dy - 20, ob, C_ACCENT, OPAQUE, 0);
    *cv = save;
}

static void draw_sheet()
{
    char t[160], b[280];
    snprintf(t, sizeof(t), ui_realistic() ? T("Rewind roll %03d?") : T("Finish roll %03d?"), ui_roll.number);
    snprintf(b, sizeof(b), T("%d of %d frames on %s are still unexposed. They will be lost."),
             ui_roll.exposures - ui_roll.shot, ui_roll.exposures, fos_films[ui_roll.film].name);
    ui_sheet(sheet.x, t, b, ui_realistic() ? T("Rewind and load") : T("Finish and load"), T("Keep shooting"));
}

/* SET: the leader is drawn out of the canister across the stage, the
 * other stocks step aside, and the roll number is stamped */
static void draw_loading()
{
    float t = load_t;
    float aside = ease_in_out(clampf(t / 450.0f, 0, 1));
    float lift = 10 * ease_out(clampf(t / 400.0f, 0, 1));
    float pull = ease_in_out(clampf((t - 250) / 850.0f, 0, 1));
    int leader = 256 + (int) (pull * 256 * 7);
    ui_bg_restore(0, 0, FOS_W, FOS_H);
    /* the chips and dots fade away with the other stocks */
    if (aside < 1) draw_static((int) (256 * (1 - aside)));
    draw_canisters(lift, 1 + aside * 0.8f, aside, leader);

    float ta = ease_out(clampf((t - 900) / 450.0f, 0, 1));
    if (ta > 0)
    {
        int a = (int) (ta * 256);
        char b[200];
        snprintf(b, sizeof(b), T("ROLL %03d"), ui_roll.number);
        fos_text_c(cv, &fos_font_xs, 360, BRAND_Y + 8, b, C_ACCENT, a, 64);
        fos_text_c(cv, &fos_font_xl, 360, NAME_Y + 8 - (int) ((1 - ta) * 12), T("Loaded"), C_TEXT, a, 0);
        snprintf(b, sizeof(b), T("%s  " T_DOT "  %d exposures"), fos_films[list[target]].name, fos_exposure_choices[exp_sel]);
        fos_text_c(cv, &fos_font_sm, 360, DESC_Y + 8, b, C_TEXT2, a, 0);
    }
}

void shelf_draw()
{
    if (sm_state != SM_OFF)
    {
        sample_draw();
        return;
    }
    if (loading)
    {
        draw_loading();
        return;
    }
    if (ui_clobbered || sheet.x > 0 || sheet_drawn)
    {
        ui_clobbered = 0;
        ui_damage_all();
        ui_bg_restore(0, 0, FOS_W, FOS_H);
    }
    else
    {
        /* the status bar and the key hints never move here; the film's name and chips only when
         * they change (info_sig), except while a shelf drops in, when its canisters reach them */
        int y0 = shelf_band_y0(), sig = info_now();
        int y1 = drop.x > 0.002f || sig != info_sig ? MOVING_Y1 : CANS_Y1;
        ui_bg_restore(0, y0, FOS_W, y1 - y0);
        ui_damage(y0, y1);
        if (y1 == CANS_Y1)
        {
            struct fos_canvas save = *cv;
            fos_clip(cv, 0, y0, FOS_W, CANS_Y1);
            draw_canisters(0, 1, 0, 0);
            draw_dot_marker();
            *cv = save;
            return;
        }
    }
    draw_canisters(0, 1, 0, 0);
    draw_dot_marker();
    draw_info();
    info_sig = info_now();
    draw_sheet();
    sheet_drawn = sheet.x > 0;
}

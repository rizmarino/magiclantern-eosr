/* Contrast AF search (v5.148), no camera calls: also built on the PC by ~/ml/tests/caf_host.
 * The lens takes relative steps of 3 sizes and gives no usable position. Every measured step costs ~0.37 s, so:
 *  1. big steps until the contrast peak has been passed (turn round once: wrong way, or nothing changes = end of travel);
 *     a big step can jump over the peak: the frames taken while the lens moves show it (peek)
 *  2. middle steps back over it, two at a time while still far below the peak
 *  3. peak position from the best reading and its two neighbours (1/contrast is a parabola near the peak), go there at once
 *  4. a few small corrections, only when the reading there is short of what 3. promised.
 * Step ratios 1 : 18 : 126 fitted on the EF 24-70 f/4L (v5.146 / v5.147 logs); with another ratio 4. does more of the work.
 * Out of time or no peak: back to the best place seen. */
#ifndef _caf_core_h_
#define _caf_core_h_

#ifndef MAX
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#endif

enum { CAF_OK, CAF_STOPPED, CAF_NO_PEAK, CAF_REFUSED, CAF_TIMEOUT };
#define CAF_MID 18
#define CAF_BIG 126

struct caf_io
{
    int (*step)(int dir, int size, int n);  /* n steps; 1 = sent, 0 = refused */
    int (*measure)(void);               /* settled contrast, > 0; < 0 = clip ended / no picture */
    int (*timeup)(void);
    int dir;                            /* first direction: 1 or -1 */
    int start, best, low, last, steps;  /* results */
    int peek;                           /* measure(): highest contrast seen while the lens was still moving */
    int pos, best_pos, homing, sure;          /* position in small steps from the start (estimate) */
};

static int caf_look(struct caf_io *c)
{
    c->peek = 0;
    int v = c->measure();
    if (v < 0) return CAF_STOPPED;
    c->last = v;
    if (v > c->best) { c->best = v; c->best_pos = c->pos; }
    if (v < c->low) c->low = v;
    return 0;
}

static int caf_send(struct caf_io *c, int dir, int size, int n)
{
    if (n <= 0) return 0;
    if (!c->homing && c->timeup()) return CAF_TIMEOUT;
    if (!c->step(dir, size, n)) return CAF_REFUSED;
    c->steps++;
    c->pos += dir * n * (size == 3 ? CAF_BIG : size == 2 ? CAF_MID : 1);
    return 0;
}

static int caf_step(struct caf_io *c, int dir, int size, int n)     /* 0, or the reason to end */
{
    int r = caf_send(c, dir, size, n);
    return r ? r : caf_look(c);
}

static int caf_goto(struct caf_io *c, int to)       /* by the estimate, then look */
{
    int d = to - c->pos, dir = d < 0 ? -1 : 1, r;
    if (d < 0) d = -d;
    int big = (d + CAF_MID) / CAF_BIG, rest = d - big * CAF_BIG, rdir = rest < 0 ? -dir : dir;
    if (rest < 0) rest = -rest;
    int mid = (rest + CAF_MID / 2) / CAF_MID, sm = rest - mid * CAF_MID, sdir = sm < 0 ? -rdir : rdir;
    if (sm < 0) sm = -sm;
    if ((r = caf_send(c, dir, 3, big)) || (r = caf_send(c, rdir, 2, mid)) || (r = caf_send(c, sdir, 1, sm))) return r;
    return caf_look(c);
}

/* 1. returns 0 with *dir = the direction in which the peak was passed */
static int caf_coarse(struct caf_io *c, int *dir)
{
    int from = c->last, top = c->last, turned = 0, n = 0, hi = c->last, lo = c->last, flat = 0, prev = c->last;
    for (;;)
    {
        int r = caf_step(c, *dir, 3, 1), v = c->last;
        if (r) return r;
        n++;
        if (v > top) top = v;
        if (v > hi) hi = v;
        if (v < lo) lo = v;
        flat++;
        if (hi - lo > hi / 16) { hi = lo = v; flat = 0; }           /* readings within 6 %: nothing changes */
        int over = (int64_t)c->peek * 100 > (int64_t)(v > prev ? v : prev) * 130;     /* jumped over it */
        if (over && c->peek > c->best) { c->best = c->peek; c->best_pos = c->pos - *dir * CAF_BIG / 2; }
        if (over && (int64_t)c->peek * 100 >= (int64_t)c->best * 50) return 0;
        prev = v;
        int passed = (int64_t)v * 100 < (int64_t)top * 75;
        if (passed && (turned || (int64_t)top * 100 > (int64_t)from * 105)) return 0;
        if (!turned && (passed || flat >= (c->dir < 0 ? 10 : 6) || n >= 14))
        {
            turned = 1; n = 0; flat = 0;
            *dir = -*dir;
            if (!passed) top = v;                                    /* else the start itself is near the peak: top stays */
            hi = lo = v;
        }
        else if (turned && n >= 14) return 0;                        /* the whole travel: use the best seen */
    }
}

/* vertex of the parabola through (-h1, 1/a) (0, 1/b) (h2, 1/c), b the largest; *pv = contrast there */
static int caf_vertex(int h1, int a, int b, int h2, int cc, int *pv)
{
    int64_t ya = 1000000000 / a, yb = 1000000000 / b, yc = 1000000000 / cc, da = ya - yb, dc = yc - yb;
    int64_t den = h1 * dc + h2 * da;
    if (da < 0 || dc < 0 || den <= 0) { *pv = b; return 0; }
    int64_t num = (int64_t)h2 * h2 * da - (int64_t)h1 * h1 * dc;
    int t = (int)(num / (2 * den));
    if (t > h2 / 2) t = h2 / 2;
    if (t < -h1 / 2) t = -h1 / 2;
    int64_t yv = yb - den * t * t / ((int64_t)h1 * h2 * (h1 + h2));
    if (yv < yb * 2 / 5) yv = yb * 2 / 5;
    *pv = yv > 0 ? (int)(1000000000 / yv) : b;
    return t;
}

/* 2. + 3. from beyond the peak, back over it in direction dir */
static int caf_middle(struct caf_io *c, int dir, int *want)
{
    int goal = c->best, r;
    int p0 = 0, v0 = 0, p1 = c->pos, v1 = c->last;                   /* the best reading of this walk and the one before it */
    int pp = c->pos, pv = c->last;
    for (int n = 0; n < 16; n++)
    {
        int two = (int64_t)c->last * 100 < (int64_t)goal * 20;
        if ((r = caf_step(c, dir, 2, two ? 2 : 1))) return r;
        int v = c->last, p = c->pos;
        if (v > v1) { p0 = pp; v0 = pv; p1 = p; v1 = v; }
        else if ((int64_t)v * 100 < (int64_t)v1 * 90 && (int64_t)v1 * 100 >= (int64_t)goal * 30)
        {
            c->sure = v0 != 0;                                      /* a real reading on each side: the forecast holds */
            if (!v0) { p0 = 2 * p1 - p; v0 = v; }                   /* it only went down: the start was the peak */
            int h1 = (p1 - p0) * dir, h2 = (p - p1) * dir;
            int fl = (int)((int64_t)c->low * 9 / 10);               /* the blurred scene's own contrast is no part of the peak */
            int t = caf_vertex(h1, MAX(v0 - fl, 1), MAX(v1 - fl, 1), h2, MAX(v - fl, 1), want);
            *want += fl;
            return caf_goto(c, p1 + dir * t);
        }
        pp = p; pv = v;
    }
    *want = goal;
    c->homing = 1;
    r = caf_goto(c, c->best_pos);
    c->homing = 0;
    return r;
}

/* 4. small steps uphill, at least one try each way unless the first one shows the way (the forecast can be low) */
static int caf_fine(struct caf_io *c, int dir, int want, int max)
{
    if (c->sure && (int64_t)c->last * 100 >= (int64_t)want * 90 && (int64_t)c->last * 100 >= (int64_t)c->best * 95) return 0;
    int r, k = (int64_t)c->last * 100 < (int64_t)want * 75 ? 8 : 4, top = c->last, at = c->pos, rose = 0;
    for (int n = 0; n < max; n++)
    {
        if ((r = caf_step(c, dir, 1, n == 1 && !rose ? 2 * k : k))) return r;       /* the 2nd one also undoes the 1st */
        if ((int64_t)c->last * 100 >= (int64_t)top * 101) { rose = 1; top = c->last; at = c->pos; continue; }
        if (n == 0) { dir = -dir; continue; }
        break;                                                       /* passed */
    }
    int d = at - c->pos;
    if (!d || (int64_t)c->last * 100 >= (int64_t)top * 95) return 0;
    return caf_step(c, d < 0 ? -1 : 1, 1, d < 0 ? -d : d);           /* back to the best one */
}

static int caf_run(struct caf_io *c)
{
    c->steps = c->pos = c->best_pos = c->sure = c->homing = c->best = 0;
    c->low = 0x7fffffff;
    int dir = c->dir < 0 ? -1 : 1, r, want = 0;
    if ((r = caf_look(c))) return r;
    c->start = c->last;
    r = caf_coarse(c, &dir);
    if (!r && (int64_t)c->best * 100 < (int64_t)c->low * 130) r = CAF_NO_PEAK;      /* plain wall: only noise */
    if (!r) r = caf_middle(c, -dir, &want);
    if (!r) r = caf_fine(c, dir, want, 9);
    if (!r && (int64_t)c->last * 100 >= (int64_t)c->best * 85) return CAF_OK;
    if (r == CAF_STOPPED || r == CAF_REFUSED) return r;
    if ((int64_t)c->best * 100 < (int64_t)c->low * 130) return r ? r : CAF_NO_PEAK;
    if ((int64_t)c->last * 100 < (int64_t)c->best * 85)
    {   /* out of time, or lost it: back to the best place seen */
        c->homing = 1;
        int h = caf_goto(c, c->best_pos);
        if (!h && (int64_t)c->last * 100 < (int64_t)c->best * 85) h = caf_fine(c, 1, c->best, 4);
        c->homing = 0;
        if (h) return h;
    }
    return (int64_t)c->last * 100 >= (int64_t)c->best * 85 ? CAF_OK : r ? r : CAF_NO_PEAK;
}

#endif

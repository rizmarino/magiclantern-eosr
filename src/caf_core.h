/* Contrast AF search (v5.146), no camera calls: also built on the PC by ~/ml/tests/caf_host.
 * The lens takes relative steps of 3 sizes, unknown ratio, no usable position. So: big steps until the contrast peak has
 * been passed, turn round with the middle step until passed again, again with the small step, then small steps back up. */
#ifndef _caf_core_h_
#define _caf_core_h_

enum { CAF_OK, CAF_STOPPED, CAF_NO_PEAK, CAF_REFUSED, CAF_TIMEOUT };

struct caf_io
{
    int (*step)(int dir, int size);     /* 1 = sent, 0 = refused */
    int (*measure)(void);               /* settled contrast, > 0; < 0 = clip ended / no picture */
    int (*timeup)(void);
    int start, best, low, last, steps;  /* results */
};

static int caf_step(struct caf_io *c, int dir, int size)     /* 0, or the reason to end */
{
    if (c->timeup()) return CAF_TIMEOUT;
    if (!c->step(dir, size)) return CAF_REFUSED;
    c->steps++;
    int v = c->measure();
    if (v < 0) return CAF_STOPPED;
    c->last = v;
    if (v > c->best) c->best = v;
    if (v < c->low) c->low = v;
    return 0;
}

/* walk in direction *dir until the peak has been passed; may turn round once (first pass only) */
static int caf_pass(struct caf_io *c, int *dir, int size, int max, int near_pct, int drop_pct, int may_turn)
{
    int from = c->last, top = c->last, prev = c->last, flat = 0, turned = 0;
    for (int n = 0; ; n++)
    {
        int turn = 0;
        if (n >= max) turn = 1;
        else
        {
            int r = caf_step(c, *dir, size);
            if (r) return r;
            int v = c->last, d = v > prev ? v - prev : prev - v;
            if (v > top) top = v;
            flat = d * 50 < prev ? flat + 1 : 0;                     /* < 2 % change */
            prev = v;
            /* a peak = higher than where this walk began, near the best seen (a big step can jump over it), now dropped */
            int peak = (int64_t)top * 100 >= (int64_t)c->best * near_pct && (int64_t)v * 100 < (int64_t)top * drop_pct;
            int climbed = (int64_t)top * 100 > (int64_t)from * 105 || turned || !may_turn;
            if (peak && climbed) return 0;
            if (peak) turn = 1;                                      /* it only got worse: wrong way */
            if (flat >= 4 && may_turn) turn = 1;                     /* end of the lens travel, or nothing to see */
            if (flat >= 4 && !may_turn && (int64_t)v * 100 >= (int64_t)c->best * 90) return 0;    /* on the flat top */
        }
        if (!turn) continue;
        if (turned || !may_turn) return (int64_t)c->last * 100 >= (int64_t)c->best * 90 ? 0 : CAF_NO_PEAK;
        turned = 1; n = 0; flat = 0;
        *dir = -*dir;
        top = from = prev = c->last;
    }
}

/* back up to the peak just passed: stop on it, or one step back when it was passed again */
static int caf_settle(struct caf_io *c, int dir, int size)
{
    int prev = c->last, rose = 0, r;
    for (int n = 0; n < 8 && (int64_t)c->last * 100 < (int64_t)c->best * 97; n++)
    {
        if ((r = caf_step(c, dir, size))) return r;
        if (c->last > prev) rose = 1;
        else if (rose) return (int64_t)c->last * 100 < (int64_t)prev * 98 ? caf_step(c, -dir, size) : 0;
        prev = c->last;
    }
    return 0;
}

static int caf_try(struct caf_io *c)
{
    int dir = 1, r;
    if ((r = caf_pass(c, &dir, 3, 14, 50, 85, 1))) return r;
    dir = -dir;
    if ((r = caf_pass(c, &dir, 2, 24, 60, 92, 0))) return r;
    if ((int64_t)c->best * 100 < (int64_t)c->low * 130) return CAF_NO_PEAK;     /* plain wall: only noise */
    dir = -dir;
    r = caf_pass(c, &dir, 1, 16, 80, 97, 0);
    if (r == CAF_NO_PEAK) r = caf_settle(c, dir, 2);                 /* this lens' small step is too small to get back */
    else if (!r) r = caf_settle(c, -dir, 1);
    if (r) return r;
    return (int64_t)c->last * 100 >= (int64_t)c->best * 85 ? CAF_OK : CAF_NO_PEAK;
}

static int caf_run(struct caf_io *c)
{
    c->steps = 0;
    c->start = c->best = c->low = c->last = c->measure();
    if (c->start < 0) return CAF_STOPPED;
    int r = caf_try(c);
    if (r == CAF_NO_PEAK && (int64_t)c->best * 100 >= (int64_t)c->low * 130)
    {   /* there is something sharp out there: once more from here, against what the walk itself sees */
        c->best = c->last;
        r = caf_try(c);
    }
    return r;
}

#endif

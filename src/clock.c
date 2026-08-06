#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

#include "aligned/aligned.h"

const char *aligned_strstatus(int status)
{
    switch (status) {
    case ALIGNED_OK:              return "ok";
    case ALIGNED_ERR_INVAL:       return "invalid argument";
    case ALIGNED_ERR_NOMEM:       return "out of memory";
    case ALIGNED_ERR_IO:          return "I/O error";
    case ALIGNED_ERR_PROTO:       return "protocol error";
    case ALIGNED_ERR_TIMEOUT:     return "timed out";
    case ALIGNED_ERR_CLOSED:      return "peer closed the connection";
    case ALIGNED_ERR_NOSPACE:     return "not enough disk space";
    case ALIGNED_ERR_STATE:       return "wrong state for this call";
    case ALIGNED_ERR_UNSUPPORTED: return "unsupported";
    case ALIGNED_ERR_NOTFOUND:    return "not found";
    case ALIGNED_ERR_AGAIN:       return "nothing available yet";
    default:                      return "unknown error";
    }
}

/*
 * On macOS this must be the mach host time base and nothing else: that is the
 * clock AVFoundation stamps CMSampleBuffer presentation timestamps in, so
 * sharing it means a capture timestamp and an aligned_now() reading can be
 * subtracted directly.  Routing through clock_gettime() would work but adds a
 * conversion whose exactness we would then have to keep proving.
 */
/*
 * Simulation shift (see aligned_clock_set_simulation).  Zero in every real
 * deployment; set once at startup by test harnesses before any other call.
 */
static aligned_ns g_sim_offset;
static double     g_sim_skew;
static aligned_ns g_sim_epoch;

static aligned_ns now_raw(void);

void aligned_clock_set_simulation(aligned_ns offset_ns, double skew)
{
    g_sim_offset = 0;
    g_sim_skew   = 0;
    g_sim_epoch  = now_raw();
    g_sim_offset = offset_ns;
    g_sim_skew   = skew;
}

static aligned_ns now_raw(void)
{
#if defined(__APPLE__)
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    uint64_t t = mach_absolute_time();
    if (tb.numer == tb.denom) {
        return (aligned_ns)t;
    }
    /* Split to keep the multiply from overflowing on long uptimes. */
    uint64_t whole = t / tb.denom;
    uint64_t frac  = t % tb.denom;
    return (aligned_ns)(whole * tb.numer + (frac * tb.numer) / tb.denom);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (aligned_ns)ts.tv_sec * ALIGNED_S + ts.tv_nsec;
#endif
}

aligned_ns aligned_now(void)
{
    aligned_ns t = now_raw();
    if (g_sim_offset == 0 && g_sim_skew == 0.0) {
        return t;
    }
    return t + g_sim_offset + (aligned_ns)(g_sim_skew * (double)(t - g_sim_epoch));
}

aligned_ns aligned_wall_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (aligned_ns)ts.tv_sec * ALIGNED_S + ts.tv_nsec;
}

void aligned_sleep_ns(aligned_ns duration)
{
    if (duration <= 0) {
        return;
    }
    struct timespec req, rem;
    req.tv_sec  = (time_t)(duration / ALIGNED_S);
    req.tv_nsec = (long)(duration % ALIGNED_S);
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) {
        req = rem;
    }
}

void aligned_sleep_until(aligned_ns deadline)
{
    for (;;) {
        aligned_ns remain = deadline - aligned_now();
        if (remain <= 0) {
            return;
        }
        /*
         * Spin the last 200us.  nanosleep's wakeup granularity is coarse
         * relative to a frame-alignment budget, and the start deadline is
         * exactly where slop turns into phase error.
         */
        if (remain <= 200000) {
            while (aligned_now() < deadline) {
                /* busy wait */
            }
            return;
        }
        aligned_sleep_ns(remain - 200000);
    }
}

/* ------------------------------------------------------------ clock model */

void aligned_clock_model_init(aligned_clock_model *m)
{
    if (m) {
        memset(m, 0, sizeof(*m));
    }
}

typedef struct {
    double delay;
    double offset;
    double x;      /* probe midpoint, MA domain */
} probe;

static int probe_by_delay(const void *pa, const void *pb)
{
    double a = ((const probe *)pa)->delay;
    double b = ((const probe *)pb)->delay;
    return (a > b) - (a < b);
}

/*
 * Skew is only believable over a decent baseline.  Below this span the slope
 * of a handful of probes is mostly fitting noise, and a wrong skew is worse
 * than none: it extrapolates.
 */
#define ALIGNED_SKEW_MIN_SPAN_NS (2 * ALIGNED_S)

int aligned_clock_model_fit(aligned_clock_model *m,
                            const aligned_clock_sample *samples, int n,
                            int keep_best)
{
    if (!m || !samples || n <= 0) {
        return ALIGNED_ERR_INVAL;
    }

    probe *p = calloc((size_t)n, sizeof(*p));
    if (!p) {
        return ALIGNED_ERR_NOMEM;
    }

    int np = 0;
    for (int i = 0; i < n; i++) {
        const aligned_clock_sample *s = &samples[i];
        double delay = (double)((s->t4 - s->t1) - (s->t3 - s->t2));
        if (delay < 0) {
            continue;  /* clocks stepped mid-probe, or a bogus sample */
        }
        p[np].delay  = delay;
        p[np].offset = ((double)(s->t2 - s->t1) + (double)(s->t3 - s->t4)) / 2.0;
        p[np].x      = (double)s->t1 + (double)(s->t4 - s->t1) / 2.0;
        np++;
    }
    if (np == 0) {
        free(p);
        return ALIGNED_ERR_INVAL;
    }

    double rtt_min = p[0].delay;
    for (int i = 1; i < np; i++) {
        if (p[i].delay < rtt_min) {
            rtt_min = p[i].delay;
        }
    }

    /*
     * Keep the lowest-RTT probes.  A probe's offset error is bounded by half
     * its one-way asymmetry, so the fastest exchanges are the honest ones;
     * slow ones carry queueing delay that shows up as pure offset bias.
     */
    int keep = keep_best;
    if (keep <= 0) {
        keep = np / 4;
        if (keep < 4) {
            keep = 4;
        }
    }
    if (keep > np) {
        keep = np;
    }
    qsort(p, (size_t)np, sizeof(*p), probe_by_delay);

    /* Regression origin: the earliest retained probe. */
    double x0 = p[0].x;
    for (int i = 1; i < keep; i++) {
        if (p[i].x < x0) {
            x0 = p[i].x;
        }
    }

    double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    double span_lo = p[0].x, span_hi = p[0].x;
    for (int i = 0; i < keep; i++) {
        /* Weight by RTT: a probe twice as slow gets half the say. */
        double w = 1.0 / (1.0 + p[i].delay / (rtt_min + 1.0));
        double x = (p[i].x - x0) / (double)ALIGNED_S;  /* seconds */
        double y = p[i].offset;
        sw  += w;
        sx  += w * x;
        sy  += w * y;
        sxx += w * x * x;
        sxy += w * x * y;
        if (p[i].x < span_lo) span_lo = p[i].x;
        if (p[i].x > span_hi) span_hi = p[i].x;
    }

    double a = sy / sw;   /* intercept: offset at x0 */
    double b = 0.0;       /* slope: ns of offset per second */
    double det = sw * sxx - sx * sx;
    if (keep >= 3 && (span_hi - span_lo) >= (double)ALIGNED_SKEW_MIN_SPAN_NS &&
        fabs(det) > 1e-9) {
        b = (sw * sxy - sx * sy) / det;
        a = (sy - b * sx) / sw;
    }

    double ss = 0;
    for (int i = 0; i < keep; i++) {
        double x = (p[i].x - x0) / (double)ALIGNED_S;
        double r = p[i].offset - (a + b * x);
        ss += r * r;
    }

    m->ref_ma       = (aligned_ns)x0;
    m->offset_ns    = a;
    m->skew         = b / (double)ALIGNED_S;  /* ns per s -> s per s */
    m->rtt_min_ns   = rtt_min;
    m->resid_rms_ns = sqrt(ss / (double)keep);
    m->nsamples     = keep;
    m->valid        = 1;

    free(p);
    return ALIGNED_OK;
}

double aligned_clock_offset_at(const aligned_clock_model *m, aligned_ns t_ma)
{
    if (!m || !m->valid) {
        return 0.0;
    }
    return m->offset_ns + m->skew * (double)(t_ma - m->ref_ma);
}

aligned_ns aligned_clock_to_ma(const aligned_clock_model *m, aligned_ns t_mb)
{
    if (!m || !m->valid) {
        return t_mb;
    }
    /*
     * We need offset at the *MA-domain* instant, but only hold the MB one.
     * Skew is parts-per-million at worst, so one refinement step converges
     * far below a nanosecond; a second costs nothing and removes the question.
     */
    aligned_ns guess = t_mb - (aligned_ns)llround(m->offset_ns);
    for (int i = 0; i < 2; i++) {
        guess = t_mb - (aligned_ns)llround(aligned_clock_offset_at(m, guess));
    }
    return guess;
}

aligned_ns aligned_clock_to_mb(const aligned_clock_model *m, aligned_ns t_ma)
{
    if (!m || !m->valid) {
        return t_ma;
    }
    return t_ma + (aligned_ns)llround(aligned_clock_offset_at(m, t_ma));
}

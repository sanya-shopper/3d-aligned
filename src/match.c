#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "aligned/match.h"

/*
 * Guard against a caller handing us two enormous timelines: the DP table is
 * (na+1)*(nb+1) bytes of backtrack choices plus two score rows.  At the
 * intended scale (hundreds of frames per side) this is a rounding error; the
 * limit exists so a mistake fails loudly instead of swapping the machine.
 */
#define ALIGNED_MATCH_MAX_CELLS ((size_t)64 << 20)

enum { FROM_UP = 0, FROM_LEFT = 1, FROM_DIAG = 2 };

typedef struct {
    uint32_t count;
    int64_t  sum;   /* total absolute error of the matched pairs */
} score;

/* More pairs always wins; among equal counts, tighter wins. */
static int score_better(score a, score b)
{
    if (a.count != b.count) {
        return a.count > b.count;
    }
    return a.sum < b.sum;
}

static int is_sorted(const aligned_ns *v, size_t n)
{
    for (size_t i = 1; i < n; i++) {
        if (v[i] < v[i - 1]) {
            return 0;
        }
    }
    return 1;
}

int aligned_match(const aligned_ns *a, size_t na,
                  const aligned_ns *b, size_t nb,
                  aligned_ns eps, aligned_ns tight,
                  aligned_match_result *out)
{
    if (!out || eps < 0 || (na && !a) || (nb && !b)) {
        return ALIGNED_ERR_INVAL;
    }
    if (!is_sorted(a, na) || !is_sorted(b, nb)) {
        return ALIGNED_ERR_INVAL;
    }

    memset(out, 0, sizeof(*out));
    if (na == 0 || nb == 0) {
        return ALIGNED_OK;
    }

    size_t rows = na + 1, cols = nb + 1;
    if (rows > ALIGNED_MATCH_MAX_CELLS / cols) {
        return ALIGNED_ERR_NOMEM;
    }

    unsigned char *choice = malloc(rows * cols);
    score *prev = calloc(cols, sizeof(*prev));
    score *cur  = calloc(cols, sizeof(*cur));
    if (!choice || !prev || !cur) {
        free(choice);
        free(prev);
        free(cur);
        return ALIGNED_ERR_NOMEM;
    }

    /* Row 0 and column 0 match nothing; the walk out of them is forced. */
    for (size_t j = 0; j < cols; j++) {
        choice[j] = FROM_LEFT;
    }

    for (size_t i = 1; i < rows; i++) {
        cur[0] = (score){ 0, 0 };
        choice[i * cols] = FROM_UP;

        for (size_t j = 1; j < cols; j++) {
            /* Skip this MB frame. */
            score best = prev[j];
            unsigned char from = FROM_UP;

            /* Skip this MA frame. */
            if (score_better(cur[j - 1], best)) {
                best = cur[j - 1];
                from = FROM_LEFT;
            }

            /* Pair them, if they are close enough to count as a pair. */
            int64_t d = (int64_t)(b[j - 1] - a[i - 1]);
            int64_t ad = d < 0 ? -d : d;
            if (ad <= (int64_t)eps) {
                score paired = { prev[j - 1].count + 1, prev[j - 1].sum + ad };
                if (score_better(paired, best)) {
                    best = paired;
                    from = FROM_DIAG;
                }
            }

            cur[j] = best;
            choice[i * cols + j] = from;
        }

        score *swap = prev;
        prev = cur;
        cur  = swap;
    }

    /* prev now holds the final row. */
    size_t npairs = prev[nb].count;
    aligned_pair *pairs = NULL;
    if (npairs) {
        pairs = calloc(npairs, sizeof(*pairs));
        if (!pairs) {
            free(choice);
            free(prev);
            free(cur);
            return ALIGNED_ERR_NOMEM;
        }
    }

    size_t i = na, j = nb, k = npairs;
    while (i > 0 || j > 0) {
        if (i == 0) {
            j--;
            continue;
        }
        if (j == 0) {
            i--;
            continue;
        }
        unsigned char from = choice[i * cols + j];
        if (from == FROM_DIAG) {
            aligned_pair *p = &pairs[--k];
            p->ai = i - 1;
            p->bi = j - 1;
            p->ta = a[i - 1];
            p->tb = b[j - 1];
            p->delta_ns = (int64_t)(b[j - 1] - a[i - 1]);
            i--;
            j--;
        } else if (from == FROM_UP) {
            i--;
        } else {
            j--;
        }
    }

    out->pairs  = pairs;
    out->npairs = npairs;
    for (size_t n = 0; n < npairs; n++) {
        int64_t ad = pairs[n].delta_ns < 0 ? -pairs[n].delta_ns : pairs[n].delta_ns;
        out->total_abs_ns += ad;
        if (ad > out->max_abs_ns) {
            out->max_abs_ns = ad;
        }
        if (tight > 0 && ad <= (int64_t)tight) {
            out->n_tight++;
        }
    }
    out->mean_abs_ns = npairs ? (double)out->total_abs_ns / (double)npairs : 0.0;

    free(choice);
    free(prev);
    free(cur);
    return ALIGNED_OK;
}

void aligned_match_result_free(aligned_match_result *r)
{
    if (!r) {
        return;
    }
    free(r->pairs);
    r->pairs = NULL;
    r->npairs = 0;
}

int aligned_match_residual_phase(const aligned_match_result *r,
                                 aligned_ns period, aligned_ns *phase_out)
{
    if (!r || !phase_out || period <= 0) {
        return ALIGNED_ERR_INVAL;
    }
    if (r->npairs == 0) {
        return ALIGNED_ERR_NOTFOUND;
    }

    /*
     * A plain mean is wrong here: the quantity is an angle on a circle of one
     * frame period, so deltas of +period/2 - 1 and -period/2 + 1 are adjacent,
     * not opposite.  Average unit vectors instead.
     */
    double sc = 0, ss = 0;
    const double two_pi = 6.283185307179586;
    for (size_t i = 0; i < r->npairs; i++) {
        double theta = two_pi * (double)r->pairs[i].delta_ns / (double)period;
        sc += cos(theta);
        ss += sin(theta);
    }
    double mean = atan2(ss, sc);           /* (-pi, pi] */
    *phase_out = (aligned_ns)llround(mean / two_pi * (double)period);
    return ALIGNED_OK;
}

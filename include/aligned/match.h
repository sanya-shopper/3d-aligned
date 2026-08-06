/*
 * Optimal one-dimensional bipartite matching between two frame timelines.
 *
 * Given MA's capture instants and MB's capture instants (both already mapped
 * into MA's clock domain and sorted ascending), find the pairing that
 * maximizes how many pairs fall within eps, breaking ties by minimizing total
 * absolute error.  Each frame is used at most once.
 *
 * Why not greedy nearest-neighbour: it is easy to construct timelines where
 * greedy consumes a frame that a later, tighter pair needed, and reports fewer
 * pairs than exist.  Since the cost is |ta - tb| on two sorted sequences, an
 * optimal matching is provably non-crossing -- swapping any crossed pair
 * neither raises the total error nor breaks the eps constraint -- so an
 * O(n*m) dynamic program over the two sequences finds the true optimum.
 */
#ifndef ALIGNED_MATCH_H
#define ALIGNED_MATCH_H

#include "aligned/aligned.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    size_t     ai, bi;      /* indices into the input arrays */
    aligned_ns ta, tb;
    int64_t    delta_ns;    /* tb - ta */
} aligned_pair;

typedef struct {
    aligned_pair *pairs;
    size_t        npairs;
    size_t        n_tight;         /* pairs with |delta| <= tight */
    int64_t       total_abs_ns;
    int64_t       max_abs_ns;
    double        mean_abs_ns;
} aligned_match_result;

/*
 * a and b must be sorted ascending.  tight is the "very closely matched"
 * threshold used for scoring; pass 0 to skip that count.  On success the
 * caller owns out->pairs and must release it with aligned_match_result_free.
 */
int  aligned_match(const aligned_ns *a, size_t na,
                   const aligned_ns *b, size_t nb,
                   aligned_ns eps, aligned_ns tight,
                   aligned_match_result *out);

void aligned_match_result_free(aligned_match_result *r);

/*
 * Residual phase of a set of pairs within one frame period, as a circular
 * mean of (delta mod period) folded to (-period/2, period/2].  The conductor
 * uses this to decide how far to nudge MB's next capture start.  Returns
 * ALIGNED_ERR_NOTFOUND when there are no pairs to measure.
 */
int aligned_match_residual_phase(const aligned_match_result *r,
                                 aligned_ns period, aligned_ns *phase_out);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_MATCH_H */

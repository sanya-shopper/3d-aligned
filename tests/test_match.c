/*
 * The matcher is the part of this library that is easiest to get subtly
 * wrong, so these tests pin down both the easy cases and the ones where a
 * greedy implementation would quietly return fewer pairs than exist.
 */
#include "aligned/match.h"
#include "harness.h"

static void test_empty(void)
{
    aligned_match_result m;
    aligned_ns a[1] = { 0 };

    CHECK_OK(aligned_match(NULL, 0, NULL, 0, 1000, 0, &m));
    CHECK_EQ_I(m.npairs, 0);
    aligned_match_result_free(&m);

    CHECK_OK(aligned_match(a, 1, NULL, 0, 1000, 0, &m));
    CHECK_EQ_I(m.npairs, 0);
    aligned_match_result_free(&m);
}

static void test_rejects_unsorted(void)
{
    aligned_ns a[] = { 10, 5 };
    aligned_ns b[] = { 1, 2 };
    aligned_match_result m;
    CHECK_EQ_I(aligned_match(a, 2, b, 2, 100, 0, &m), ALIGNED_ERR_INVAL);
}

static void test_simple(void)
{
    aligned_ns a[] = { 0, 100, 200 };
    aligned_ns b[] = { 5, 105, 205 };
    aligned_match_result m;

    CHECK_OK(aligned_match(a, 3, b, 3, 10, 6, &m));
    CHECK_EQ_I(m.npairs, 3);
    CHECK_EQ_I(m.n_tight, 3);
    CHECK_EQ_I(m.total_abs_ns, 15);
    CHECK_EQ_I(m.max_abs_ns, 5);
    for (size_t i = 0; i < m.npairs; i++) {
        CHECK_EQ_I(m.pairs[i].ai, i);
        CHECK_EQ_I(m.pairs[i].bi, i);
        CHECK_EQ_I(m.pairs[i].delta_ns, 5);
    }
    aligned_match_result_free(&m);
}

static void test_eps_excludes(void)
{
    aligned_ns a[] = { 0, 100 };
    aligned_ns b[] = { 50, 100 };
    aligned_match_result m;

    /* Only the exact pair is inside a 10-unit window. */
    CHECK_OK(aligned_match(a, 2, b, 2, 10, 0, &m));
    CHECK_EQ_I(m.npairs, 1);
    CHECK_EQ_I(m.pairs[0].ai, 1);
    CHECK_EQ_I(m.pairs[0].bi, 1);
    aligned_match_result_free(&m);
}

/*
 * The case that separates an optimal matcher from a greedy one.  Greedy
 * scanning of A would give a[0] its nearest partner b[0] (distance 4), which
 * leaves a[1] with nothing inside the window and yields one pair.  Pairing
 * a[0] with the further-but-still-legal b[0] is not the issue; the issue is
 * that b[0] is the only candidate for a[1] as well.
 */
static void test_beats_greedy(void)
{
    aligned_ns a[] = { 0, 10 };
    aligned_ns b[] = { 4, 20 };
    aligned_match_result m;

    CHECK_OK(aligned_match(a, 2, b, 2, 11, 0, &m));
    CHECK_EQ_I(m.npairs, 2);
    /* Two pairs beat one, even though the total error is larger. */
    CHECK_EQ_I(m.total_abs_ns, 4 + 10);
    aligned_match_result_free(&m);
}

/* Among equally-sized matchings, the tighter one must win. */
static void test_tie_break_on_error(void)
{
    aligned_ns a[] = { 0 };
    aligned_ns b[] = { -3, 1 };
    aligned_match_result m;

    CHECK_OK(aligned_match(a, 1, b, 2, 10, 0, &m));
    CHECK_EQ_I(m.npairs, 1);
    CHECK_EQ_I(m.pairs[0].bi, 1);
    CHECK_EQ_I(m.total_abs_ns, 1);
    aligned_match_result_free(&m);
}

/* Every frame may be used at most once, however tempting a reuse would be. */
static void test_no_reuse(void)
{
    aligned_ns a[] = { 0, 1, 2 };
    aligned_ns b[] = { 1 };
    aligned_match_result m;

    CHECK_OK(aligned_match(a, 3, b, 1, 100, 0, &m));
    CHECK_EQ_I(m.npairs, 1);
    aligned_match_result_free(&m);
}

/*
 * Brute-force cross-check on small random inputs: enumerate every matching
 * and confirm the DP found one that is at least as good.  This is the real
 * guarantee -- the hand-written cases above only cover what I thought of.
 */
static uint64_t rng_state = 12345;

static uint64_t rng_next(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

typedef struct {
    const aligned_ns *a, *b;
    size_t na, nb;
    aligned_ns eps;
    size_t best_count;
    int64_t best_sum;
} brute;

static void brute_rec(brute *st, size_t i, size_t j, size_t count, int64_t sum)
{
    if (i == st->na || j == st->nb) {
        if (count > st->best_count ||
            (count == st->best_count && sum < st->best_sum)) {
            st->best_count = count;
            st->best_sum   = sum;
        }
        return;
    }
    int64_t d = (int64_t)(st->b[j] - st->a[i]);
    if (d < 0) {
        d = -d;
    }
    if (d <= (int64_t)st->eps) {
        brute_rec(st, i + 1, j + 1, count + 1, sum + d);
    }
    brute_rec(st, i + 1, j, count, sum);
    brute_rec(st, i, j + 1, count, sum);
}

static int cmp_ns(const void *pa, const void *pb)
{
    aligned_ns a = *(const aligned_ns *)pa, b = *(const aligned_ns *)pb;
    return (a > b) - (a < b);
}

static void test_against_brute_force(void)
{
    for (int iter = 0; iter < 300; iter++) {
        aligned_ns a[7], b[7];
        size_t na = 1 + rng_next() % 7;
        size_t nb = 1 + rng_next() % 7;
        for (size_t i = 0; i < na; i++) {
            a[i] = (aligned_ns)(rng_next() % 60);
        }
        for (size_t i = 0; i < nb; i++) {
            b[i] = (aligned_ns)(rng_next() % 60);
        }
        qsort(a, na, sizeof(a[0]), cmp_ns);
        qsort(b, nb, sizeof(b[0]), cmp_ns);
        aligned_ns eps = (aligned_ns)(rng_next() % 12);

        aligned_match_result m;
        if (aligned_match(a, na, b, nb, eps, 0, &m) != ALIGNED_OK) {
            t_failures++;
            continue;
        }

        brute st;
        st.a = a; st.b = b; st.na = na; st.nb = nb; st.eps = eps;
        st.best_count = 0; st.best_sum = 0;
        brute_rec(&st, 0, 0, 0, 0);

        /*
         * The DP is restricted to non-crossing matchings; brute force is not.
         * If the DP ever loses, the non-crossing argument is wrong.
         */
        CHECK_EQ_I(m.npairs, st.best_count);
        if (m.npairs == st.best_count) {
            CHECK_EQ_I(m.total_abs_ns, st.best_sum);
        }

        /* Indices must be strictly increasing on both sides and in range. */
        for (size_t k = 1; k < m.npairs; k++) {
            CHECK(m.pairs[k].ai > m.pairs[k - 1].ai);
            CHECK(m.pairs[k].bi > m.pairs[k - 1].bi);
        }
        for (size_t k = 0; k < m.npairs; k++) {
            CHECK(m.pairs[k].ai < na);
            CHECK(m.pairs[k].bi < nb);
            CHECK(m.pairs[k].ta == a[m.pairs[k].ai]);
            CHECK(m.pairs[k].tb == b[m.pairs[k].bi]);
        }
        aligned_match_result_free(&m);
    }
}

static void test_residual_phase(void)
{
    /* Every pair offset by a quarter period should read back as a quarter. */
    aligned_ns period = 1000;
    aligned_ns a[] = { 0, 1000, 2000, 3000 };
    aligned_ns b[] = { 250, 1250, 2250, 3250 };
    aligned_match_result m;
    CHECK_OK(aligned_match(a, 4, b, 4, 400, 0, &m));
    CHECK_EQ_I(m.npairs, 4);

    aligned_ns phase = 0;
    CHECK_OK(aligned_match_residual_phase(&m, period, &phase));
    CHECK_NEAR(phase, 250, 1);
    aligned_match_result_free(&m);

    /*
     * The wrap case: deltas just either side of a full period must average to
     * roughly zero, not to half a period as a plain arithmetic mean would.
     */
    aligned_ns a2[] = { 0, 1000, 2000, 3000 };
    aligned_ns b2[] = { -10, 1010, 1990, 3010 };
    CHECK_OK(aligned_match(a2, 4, b2, 4, 400, 0, &m));
    CHECK_OK(aligned_match_residual_phase(&m, period, &phase));
    CHECK_NEAR(phase, 0, 10);
    aligned_match_result_free(&m);
}

int main(void)
{
    test_empty();
    test_rejects_unsorted();
    test_simple();
    test_eps_excludes();
    test_beats_greedy();
    test_tie_break_on_error();
    test_no_reuse();
    test_against_brute_force();
    test_residual_phase();
    TEST_MAIN_END();
}

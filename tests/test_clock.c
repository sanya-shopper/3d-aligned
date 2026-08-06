/*
 * Clock agreement.  These tests build probe sets from a known ground truth --
 * a chosen offset and skew, plus chosen one-way delays -- and check that the
 * fit recovers what was put in, including when some probes are deliberately
 * contaminated with asymmetric delay.
 */
#include <stdlib.h>

#include "aligned/aligned.h"
#include "harness.h"

typedef struct {
    aligned_ns ref;
    double     offset0;
    double     skew;
} truth;

static double true_offset(const truth *tr, aligned_ns t_ma)
{
    return tr->offset0 + tr->skew * (double)(t_ma - tr->ref);
}

/*
 * Build one probe.  Everything is laid out on MA's timeline first, then MB's
 * readings are derived by adding the true offset -- which is exactly the
 * relationship the fit is supposed to invert.
 */
static aligned_clock_sample make_probe(const truth *tr, aligned_ns send_at,
                                       aligned_ns d_out, aligned_ns proc,
                                       aligned_ns d_back)
{
    aligned_ns m1 = send_at;
    aligned_ns m2 = m1 + d_out;
    aligned_ns m3 = m2 + proc;
    aligned_ns m4 = m3 + d_back;

    aligned_clock_sample s;
    s.t1 = m1;
    s.t2 = m2 + (aligned_ns)true_offset(tr, m2);
    s.t3 = m3 + (aligned_ns)true_offset(tr, m3);
    s.t4 = m4;
    return s;
}

static void test_symmetric_offset(void)
{
    truth tr = { 1000000000LL, 5000000000.0, 0.0 };   /* MB is 5 s ahead */
    aligned_clock_sample s[32];
    for (int i = 0; i < 32; i++) {
        s[i] = make_probe(&tr, tr.ref + (aligned_ns)i * 10 * ALIGNED_MS,
                          60000, 5000, 60000);
    }

    aligned_clock_model m;
    aligned_clock_model_init(&m);
    CHECK_OK(aligned_clock_model_fit(&m, s, 32, 0));
    CHECK(m.valid);

    /* Symmetric delays mean the estimator has no bias left to have. */
    aligned_ns probe_at = tr.ref + 100 * ALIGNED_MS;
    CHECK_NEAR(aligned_clock_offset_at(&m, probe_at), true_offset(&tr, probe_at), 50.0);
    CHECK_NEAR(m.rtt_min_ns, 120000.0, 1.0);
}

static void test_asymmetry_is_bounded_by_half_rtt(void)
{
    truth tr = { 0, 250000000.0, 0.0 };
    aligned_clock_sample s[32];
    for (int i = 0; i < 32; i++) {
        /* Reply consistently slower than the request by 40 us. */
        s[i] = make_probe(&tr, (aligned_ns)i * 10 * ALIGNED_MS,
                          30000, 5000, 70000);
    }

    aligned_clock_model m;
    aligned_clock_model_init(&m);
    CHECK_OK(aligned_clock_model_fit(&m, s, 32, 0));

    /*
     * An NTP-style estimator cannot see one-way asymmetry: the error is
     * exactly (d_out - d_back)/2, so a reply 40 us slower than the request
     * biases the offset by -20 us.  Asserting that number rather than
     * pretending the error is zero is the point -- it documents the real
     * bound, and it is why the fit prefers the lowest-RTT probes, where the
     * imbalance has the least room to hide.
     */
    double err = aligned_clock_offset_at(&m, 0) - tr.offset0;
    CHECK_NEAR(err, -20000.0, 500.0);
}

static void test_min_rtt_filtering(void)
{
    truth tr = { 0, 1000000000.0, 0.0 };
    aligned_clock_sample s[40];

    /* Eight clean probes, buried among thirty-two badly congested ones. */
    for (int i = 0; i < 40; i++) {
        aligned_ns at = (aligned_ns)i * 10 * ALIGNED_MS;
        if (i % 5 == 0) {
            s[i] = make_probe(&tr, at, 50000, 5000, 50000);
        } else {
            s[i] = make_probe(&tr, at, 200000, 5000, 8000000);
        }
    }

    aligned_clock_model m;
    aligned_clock_model_init(&m);
    CHECK_OK(aligned_clock_model_fit(&m, s, 40, 8));

    /*
     * If filtering works, the congested probes -- which would drag the offset
     * by nearly 4 ms -- contribute nothing.
     */
    double err = aligned_clock_offset_at(&m, 0) - tr.offset0;
    CHECK_NEAR(err, 0.0, 20000.0);
    CHECK_EQ_I(m.nsamples, 8);
}

static void test_skew_recovery(void)
{
    /* 20 ppm is a realistic crystal difference between two laptops. */
    truth tr = { 0, 3000000000.0, 20e-6 };
    aligned_clock_sample s[60];
    for (int i = 0; i < 60; i++) {
        s[i] = make_probe(&tr, (aligned_ns)i * 200 * ALIGNED_MS,
                          40000, 5000, 40000);
    }

    aligned_clock_model m;
    aligned_clock_model_init(&m);
    CHECK_OK(aligned_clock_model_fit(&m, s, 60, 60));
    CHECK_NEAR(m.skew * 1e6, 20.0, 1.0);

    /* The whole point of modelling skew is extrapolating past the samples. */
    aligned_ns future = 30 * ALIGNED_S;
    CHECK_NEAR(aligned_clock_offset_at(&m, future), true_offset(&tr, future), 5000.0);
}

static void test_skew_suppressed_on_short_baseline(void)
{
    /*
     * Over a tenth of a second the slope of a few probes is noise.  A wrong
     * skew is worse than none because it extrapolates, so the fit must refuse
     * to estimate one.
     */
    truth tr = { 0, 1000000.0, 0.0 };
    aligned_clock_sample s[16];
    for (int i = 0; i < 16; i++) {
        s[i] = make_probe(&tr, (aligned_ns)i * 5 * ALIGNED_MS, 40000, 5000, 40000);
    }
    aligned_clock_model m;
    aligned_clock_model_init(&m);
    CHECK_OK(aligned_clock_model_fit(&m, s, 16, 16));
    CHECK_EQ_I(m.skew == 0.0, 1);
}

static void test_domain_round_trip(void)
{
    truth tr = { 500000000LL, -1234567890.0, 15e-6 };
    aligned_clock_sample s[40];
    for (int i = 0; i < 40; i++) {
        s[i] = make_probe(&tr, tr.ref + (aligned_ns)i * 200 * ALIGNED_MS,
                          40000, 5000, 40000);
    }
    aligned_clock_model m;
    aligned_clock_model_init(&m);
    CHECK_OK(aligned_clock_model_fit(&m, s, 40, 40));

    for (int i = -5; i <= 5; i++) {
        aligned_ns t_ma = tr.ref + (aligned_ns)i * ALIGNED_S;
        aligned_ns t_mb = aligned_clock_to_mb(&m, t_ma);
        aligned_ns back = aligned_clock_to_ma(&m, t_mb);
        /* The fixed-point refinement in to_ma must close to within a tick. */
        CHECK_NEAR(back, t_ma, 1.0);
    }
}

static void test_invalid_model_is_identity(void)
{
    /* An unfitted model must not silently invent an offset. */
    aligned_clock_model m;
    aligned_clock_model_init(&m);
    CHECK_EQ_I(aligned_clock_to_ma(&m, 12345), 12345);
    CHECK_EQ_I(aligned_clock_to_mb(&m, 12345), 12345);
    CHECK_EQ_I(aligned_clock_model_fit(&m, NULL, 0, 0), ALIGNED_ERR_INVAL);
}

static void test_monotonic_clock_advances(void)
{
    aligned_ns t0 = aligned_now();
    aligned_sleep_ns(2 * ALIGNED_MS);
    aligned_ns t1 = aligned_now();
    CHECK(t1 > t0);
    CHECK(t1 - t0 >= 2 * ALIGNED_MS);
    /* Sleeping 2 ms should not take 200 ms on an idle machine. */
    CHECK(t1 - t0 < 200 * ALIGNED_MS);

    aligned_ns target = aligned_now() + 5 * ALIGNED_MS;
    aligned_sleep_until(target);
    CHECK(aligned_now() >= target);
}

int main(void)
{
    test_symmetric_offset();
    test_asymmetry_is_bounded_by_half_rtt();
    test_min_rtt_filtering();
    test_skew_recovery();
    test_skew_suppressed_on_short_baseline();
    test_domain_round_trip();
    test_invalid_model_is_identity();
    test_monotonic_clock_advances();
    TEST_MAIN_END();
}

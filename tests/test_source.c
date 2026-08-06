/*
 * The synthetic camera.  It stands in for real hardware in every other test,
 * so if its cadence, jitter bounds or in-frame stamps were wrong, those tests
 * would be measuring the wrong thing.
 */
#include <stdlib.h>
#include <string.h>

#include "aligned/source.h"
#include "harness.h"

static void test_info_and_geometry(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 320;
    cfg.height = 240;
    cfg.realtime = 0;

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));

    uint32_t w = 0, h = 0, f = 0;
    double fps = 0;
    CHECK_OK(aligned_source_info(s, &w, &h, &f, &fps));
    CHECK_EQ_I(w, 320);
    CHECK_EQ_I(h, 240);
    CHECK_EQ_I(f, ALIGNED_FMT_NV12);
    CHECK_NEAR(fps, 30.0, 1e-9);

    aligned_source_free(s);
}

static void test_rejects_impossible_geometry(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    aligned_source *s = NULL;

    /* NV12 chroma is subsampled 2x2, so odd dimensions have no layout. */
    cfg.width = 3;
    cfg.height = 3;
    CHECK_EQ_I(aligned_synth_source_new(&cfg, &s), ALIGNED_ERR_UNSUPPORTED);

    aligned_synth_cfg_default(&cfg);
    cfg.fps = 0;
    CHECK_EQ_I(aligned_synth_source_new(&cfg, &s), ALIGNED_ERR_INVAL);
}

static void test_cadence_and_stamp(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 16;
    cfg.height = 16;
    cfg.fps = 100.0;
    cfg.jitter_ns = 0;
    cfg.realtime = 0;      /* no pacing: we are checking arithmetic, not sleep */

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));

    size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    unsigned char *buf = malloc(fb);
    CHECK(buf != NULL);

    /* Start deadlines are absolute instants on the monotonic clock, so they
     * must be in the future -- a past deadline is clamped to "now". */
    CHECK_OK(aligned_source_start(s, aligned_now() + 50 * ALIGNED_MS));

    aligned_ns prev = 0;
    for (int i = 0; i < 20; i++) {
        aligned_frame_meta m;
        CHECK_OK(aligned_source_next(s, &m, buf, fb, 1000));
        CHECK_EQ_I(m.seq, i);
        CHECK_EQ_I(m.bytes, fb);
        CHECK_EQ_I(m.width, 16);

        /* With no jitter the cadence is exactly one period. */
        if (i > 0) {
            CHECK_EQ_I(m.capture_ts - prev, 10 * ALIGNED_MS);
        }
        prev = m.capture_ts;

        /* The frame carries its own identity; it must agree with the meta. */
        uint64_t seq = 0;
        aligned_ns ts = 0;
        CHECK_OK(aligned_synth_decode_frame(buf, fb, &seq, &ts));
        CHECK_EQ_I(seq, m.seq);
        CHECK_EQ_I(ts, m.capture_ts);
    }

    free(buf);
    aligned_source_free(s);
}

static void test_start_at_is_respected(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 16; cfg.height = 16;
    cfg.jitter_ns = 0;
    cfg.realtime = 0;
    cfg.phase_ns = 3 * ALIGNED_MS;

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));
    size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    unsigned char *buf = malloc(fb);

    aligned_ns start = aligned_now() + 50 * ALIGNED_MS;
    CHECK_OK(aligned_source_start(s, start));

    aligned_frame_meta m;
    CHECK_OK(aligned_source_next(s, &m, buf, fb, 1000));
    /* Frame 0 lands at the start deadline plus the configured sensor phase. */
    CHECK_EQ_I(m.capture_ts, start + cfg.phase_ns);

    free(buf);
    aligned_source_free(s);
}

static void test_jitter_stays_in_bounds(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 16; cfg.height = 16;
    cfg.fps = 1000.0;
    cfg.jitter_ns = 50000;
    cfg.realtime = 0;

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));
    size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    unsigned char *buf = malloc(fb);

    aligned_ns base = aligned_now() + 50 * ALIGNED_MS;
    CHECK_OK(aligned_source_start(s, base));

    int saw_negative = 0, saw_positive = 0;
    for (int i = 0; i < 500; i++) {
        aligned_frame_meta m;
        CHECK_OK(aligned_source_next(s, &m, buf, fb, 1000));
        aligned_ns nominal = base + (aligned_ns)i * ALIGNED_MS;
        aligned_ns err = m.capture_ts - nominal;
        CHECK(err >= -cfg.jitter_ns && err <= cfg.jitter_ns);
        if (err < 0) saw_negative = 1;
        if (err > 0) saw_positive = 1;
    }
    /* Jitter that is always one sign would not be jitter. */
    CHECK(saw_negative && saw_positive);

    free(buf);
    aligned_source_free(s);
}

static void test_drops_are_gaps_not_shifts(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 16; cfg.height = 16;
    cfg.fps = 1000.0;
    cfg.jitter_ns = 0;
    cfg.drop_rate = 0.3;
    cfg.realtime = 0;

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));
    size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    unsigned char *buf = malloc(fb);

    aligned_ns base = aligned_now() + 50 * ALIGNED_MS;
    CHECK_OK(aligned_source_start(s, base));

    int gaps = 0;
    aligned_ns prev = 0;
    for (int i = 0; i < 200; i++) {
        aligned_frame_meta m;
        CHECK_OK(aligned_source_next(s, &m, buf, fb, 1000));
        /*
         * A dropped frame must leave a hole in the timeline, not slide the
         * remaining frames earlier -- a real sensor keeps its cadence when a
         * frame is lost, and pairing depends on that being modelled.
         */
        CHECK_EQ_I((m.capture_ts - base) % ALIGNED_MS, 0);
        if (i > 0 && m.capture_ts - prev > ALIGNED_MS) {
            gaps++;
        }
        prev = m.capture_ts;
        /* seq counts delivered frames, so it stays dense. */
        CHECK_EQ_I(m.seq, i);
    }
    CHECK(gaps > 10);   /* 30% drop over 200 frames; some gaps are certain */

    free(buf);
    aligned_source_free(s);
}

static void test_deterministic_for_a_seed(void)
{
    aligned_ns first[40];
    /* Both passes must share a start deadline; the cadence is relative to it. */
    aligned_ns base = aligned_now() + 100 * ALIGNED_MS;
    for (int pass = 0; pass < 2; pass++) {
        aligned_synth_cfg cfg;
        aligned_synth_cfg_default(&cfg);
        cfg.width = 16; cfg.height = 16;
        cfg.fps = 1000.0;
        cfg.drop_rate = 0.2;
        cfg.seed = 0xABCDEF;
        cfg.realtime = 0;

        aligned_source *s = NULL;
        CHECK_OK(aligned_synth_source_new(&cfg, &s));
        size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
        unsigned char *buf = malloc(fb);
        CHECK_OK(aligned_source_start(s, base));
        for (int i = 0; i < 40; i++) {
            aligned_frame_meta m;
            CHECK_OK(aligned_source_next(s, &m, buf, fb, 1000));
            if (pass == 0) {
                first[i] = m.capture_ts;
            } else {
                CHECK_EQ_I(m.capture_ts, first[i]);
            }
        }
        free(buf);
        aligned_source_free(s);
    }
}

static void test_bias_shifts_capture_ts(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 16; cfg.height = 16;
    cfg.jitter_ns = 0;
    cfg.realtime = 0;

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));
    size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    unsigned char *buf = malloc(fb);

    aligned_ns base = aligned_now() + 50 * ALIGNED_MS;
    aligned_source_set_bias(s, 3 * ALIGNED_MS);
    CHECK_EQ_I(aligned_source_bias(s), 3 * ALIGNED_MS);
    CHECK_OK(aligned_source_start(s, base));

    aligned_frame_meta m;
    CHECK_OK(aligned_source_next(s, &m, buf, fb, 1000));
    /* Calibration moves the estimate earlier: the photons landed before the
     * pipeline said they did. */
    CHECK_EQ_I(m.capture_ts, base - 3 * ALIGNED_MS);

    /* The in-frame stamp is written pre-bias, so it must NOT have moved. */
    aligned_ns ts = 0;
    CHECK_OK(aligned_synth_decode_frame(buf, fb, NULL, &ts));
    CHECK_EQ_I(ts, base);

    free(buf);
    aligned_source_free(s);
}

static void test_realtime_pacing(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 16; cfg.height = 16;
    cfg.fps = 200.0;
    cfg.latency_ns = 0;
    cfg.realtime = 1;

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));
    size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    unsigned char *buf = malloc(fb);

    CHECK_OK(aligned_source_start(s, 0));
    aligned_ns t0 = aligned_now();
    for (int i = 0; i < 10; i++) {
        aligned_frame_meta m;
        CHECK_OK(aligned_source_next(s, &m, buf, fb, 2000));
    }
    aligned_ns elapsed = aligned_now() - t0;
    /* Ten frames at 200 fps is 45 ms of gaps; allow generous scheduling slop. */
    CHECK(elapsed >= 40 * ALIGNED_MS);
    CHECK(elapsed < 1500 * ALIGNED_MS);

    free(buf);
    aligned_source_free(s);
}

static void test_timeout_does_not_consume(void)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width = 16; cfg.height = 16;
    cfg.fps = 2.0;              /* half a second apart */
    cfg.jitter_ns = 0;          /* so the timestamp is exactly predictable */
    cfg.latency_ns = 0;
    cfg.realtime = 1;

    aligned_source *s = NULL;
    CHECK_OK(aligned_synth_source_new(&cfg, &s));
    size_t fb = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    unsigned char *buf = malloc(fb);

    aligned_ns start = aligned_now() + 300 * ALIGNED_MS;
    CHECK_OK(aligned_source_start(s, start));

    aligned_frame_meta m;
    CHECK_EQ_I(aligned_source_next(s, &m, buf, fb, 50), ALIGNED_ERR_TIMEOUT);
    /* The frame we timed out waiting for must still be the next one. */
    CHECK_OK(aligned_source_next(s, &m, buf, fb, 2000));
    CHECK_EQ_I(m.seq, 0);
    CHECK_EQ_I(m.capture_ts, start);

    free(buf);
    aligned_source_free(s);
}

static void test_decode_rejects_garbage(void)
{
    unsigned char junk[64];
    memset(junk, 0, sizeof(junk));
    CHECK_EQ_I(aligned_synth_decode_frame(junk, sizeof(junk), NULL, NULL),
               ALIGNED_ERR_PROTO);
    CHECK_EQ_I(aligned_synth_decode_frame(junk, 4, NULL, NULL), ALIGNED_ERR_INVAL);
}

int main(void)
{
    test_info_and_geometry();
    test_rejects_impossible_geometry();
    test_cadence_and_stamp();
    test_start_at_is_respected();
    test_jitter_stays_in_bounds();
    test_drops_are_gaps_not_shifts();
    test_deterministic_for_a_seed();
    test_bias_shifts_capture_ts();
    test_realtime_pacing();
    test_timeout_does_not_consume();
    test_decode_rejects_garbage();
    TEST_MAIN_END();
}

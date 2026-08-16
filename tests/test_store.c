/*
 * Storage: the preallocated slab, slot reuse under culling, and the full
 * write-then-read round trip that a downstream app depends on.
 */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "aligned/store.h"
#include "harness.h"

static char tmpdir[512];

static void tmp_setup(void)
{
    /* The build tree lives outside the repo (CLAUDE.md T2); the Makefile
       exports BUILD so the scratch dir follows it. */
    snprintf(tmpdir, sizeof(tmpdir), "%s/test_store_XXXXXX",
             getenv("BUILD") ? getenv("BUILD") : "build");
    if (!mkdtemp(tmpdir)) {
        fprintf(stderr, "cannot create temp dir\n");
        exit(1);
    }
}

static void tmp_teardown(void)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) {
        fprintf(stderr, "warning: could not clean %s\n", tmpdir);
    }
}

static aligned_frame_meta mk_meta(uint64_t seq, aligned_ns ts, uint32_t bytes)
{
    aligned_frame_meta m;
    memset(&m, 0, sizeof(m));
    m.seq        = seq;
    m.capture_ts = ts;
    m.arrival_ts = ts + 5 * ALIGNED_MS;
    m.width      = 4;
    m.height     = 4;
    m.format     = ALIGNED_FMT_GRAY8;
    m.bytes      = bytes;
    return m;
}

static void test_slab_basics(void)
{
    aligned_fstore *fs = NULL;
    CHECK_OK(aligned_fstore_create(tmpdir, "basics", 16, 8, &fs));
    CHECK_EQ_I(aligned_fstore_capacity(fs), 8);
    CHECK_EQ_I(aligned_fstore_slot_bytes(fs), 16);
    CHECK_EQ_I(aligned_fstore_count(fs), 0);

    unsigned char frame[16];
    for (int i = 0; i < 8; i++) {
        memset(frame, i, sizeof(frame));
        aligned_frame_meta m = mk_meta((uint64_t)i, (aligned_ns)i * ALIGNED_MS, 16);
        size_t slot = SIZE_MAX;
        CHECK_OK(aligned_fstore_put(fs, &m, frame, sizeof(frame), &slot));
        CHECK_EQ_I(slot, i);
    }
    CHECK_EQ_I(aligned_fstore_count(fs), 8);

    /* The slab is exactly as big as it promised, so the ninth must fail. */
    aligned_frame_meta m9 = mk_meta(9, 9 * ALIGNED_MS, 16);
    CHECK_EQ_I(aligned_fstore_put(fs, &m9, frame, sizeof(frame), NULL),
               ALIGNED_ERR_NOSPACE);

    for (int i = 0; i < 8; i++) {
        unsigned char got[16];
        CHECK_OK(aligned_fstore_read(fs, (size_t)i, got, sizeof(got)));
        unsigned char want[16];
        memset(want, i, sizeof(want));
        CHECK_EQ_I(memcmp(got, want, sizeof(got)), 0);
    }

    aligned_fstore_close(fs);
}

static void test_drop_reuses_slot(void)
{
    aligned_fstore *fs = NULL;
    CHECK_OK(aligned_fstore_create(tmpdir, "reuse", 16, 4, &fs));

    unsigned char frame[16];
    for (int i = 0; i < 4; i++) {
        memset(frame, i, sizeof(frame));
        aligned_frame_meta m = mk_meta((uint64_t)i, (aligned_ns)i, 16);
        CHECK_OK(aligned_fstore_put(fs, &m, frame, sizeof(frame), NULL));
    }
    CHECK_OK(aligned_fstore_drop(fs, 1));
    CHECK_EQ_I(aligned_fstore_count(fs), 3);
    CHECK_EQ_I(aligned_fstore_read(fs, 1, frame, sizeof(frame)), ALIGNED_ERR_NOTFOUND);

    aligned_frame_meta m4;
    unsigned char newer[16];
    memset(newer, 0xAB, sizeof(newer));
    m4 = mk_meta(4, 4, 16);
    size_t slot = SIZE_MAX;
    /* The freed slot must come back, not push the slab past its capacity. */
    CHECK_OK(aligned_fstore_put(fs, &m4, newer, sizeof(newer), &slot));
    CHECK_EQ_I(slot, 1);
    CHECK_EQ_I(aligned_fstore_count(fs), 4);

    unsigned char got[16];
    CHECK_OK(aligned_fstore_read(fs, 4, got, sizeof(got)));
    CHECK_EQ_I(memcmp(got, newer, sizeof(got)), 0);

    aligned_fstore_close(fs);
}

static void test_timeline_is_sorted(void)
{
    aligned_fstore *fs = NULL;
    CHECK_OK(aligned_fstore_create(tmpdir, "timeline", 16, 8, &fs));

    /* Deliberately out of order: frames can arrive reordered off the wire. */
    aligned_ns order[] = { 50, 10, 40, 20, 30 };
    unsigned char frame[16] = { 0 };
    for (size_t i = 0; i < 5; i++) {
        aligned_frame_meta m = mk_meta(i, order[i], 16);
        CHECK_OK(aligned_fstore_put(fs, &m, frame, sizeof(frame), NULL));
    }

    aligned_ns ts[8];
    size_t idx[8], n = 0;
    CHECK_OK(aligned_fstore_timeline(fs, ts, idx, 8, &n));
    CHECK_EQ_I(n, 5);
    for (size_t i = 1; i < n; i++) {
        CHECK(ts[i] > ts[i - 1]);
    }
    CHECK_EQ_I(ts[0], 10);
    CHECK_EQ_I(idx[0], 1);

    aligned_fstore_close(fs);
}

static void test_cull(void)
{
    aligned_fstore *fs = NULL;
    CHECK_OK(aligned_fstore_create(tmpdir, "cull", 16, 8, &fs));

    unsigned char frame[16] = { 0 };
    aligned_ns times[] = { 100, 200, 5000, 300, 6000 };
    for (size_t i = 0; i < 5; i++) {
        aligned_frame_meta m = mk_meta(i, times[i], 16);
        CHECK_OK(aligned_fstore_put(fs, &m, frame, sizeof(frame), NULL));
    }

    aligned_ns refs[] = { 90, 210, 305 };   /* sorted, as required */
    size_t dropped = 0;

    /*
     * Horizon 1000 means only frames at or before 1000 are judged; the ones
     * at 5000 and 6000 might still find a partner in an MA frame that has not
     * arrived yet, so culling them now would be throwing away real pairs.
     */
    CHECK_OK(aligned_fstore_cull(fs, refs, 3, 50, 1000, &dropped));
    CHECK_EQ_I(dropped, 0);
    CHECK_EQ_I(aligned_fstore_count(fs), 5);

    /* With no horizon, the two far frames have no possible partner. */
    CHECK_OK(aligned_fstore_cull(fs, refs, 3, 50, INT64_MAX, &dropped));
    CHECK_EQ_I(dropped, 2);
    CHECK_EQ_I(aligned_fstore_count(fs), 3);

    aligned_fstore_close(fs);
}

static void test_manifest_written(void)
{
    aligned_fstore *fs = NULL;
    CHECK_OK(aligned_fstore_create(tmpdir, "man", 16, 4, &fs));
    unsigned char frame[16] = { 0 };
    aligned_frame_meta m = mk_meta(7, 1234, 16);
    CHECK_OK(aligned_fstore_put(fs, &m, frame, sizeof(frame), NULL));

    char path[600];
    snprintf(path, sizeof(path), "%s/man.csv", tmpdir);
    CHECK_OK(aligned_fstore_write_manifest(fs, path, "a note"));

    FILE *f = fopen(path, "r");
    CHECK(f != NULL);
    if (f) {
        char buf[4096];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);
        CHECK(strstr(buf, "aligned-frames 1") != NULL);
        CHECK(strstr(buf, "a note") != NULL);
        CHECK(strstr(buf, "1234") != NULL);
    }
    aligned_fstore_close(fs);
}

/*
 * The round trip that matters: store frames on both sides, match them, write
 * pairs.csv, then read it all back through the public reader API and confirm
 * the pixels that come out belong to the metadata they arrived with.
 */
static void test_pairs_round_trip(void)
{
    char trial[600];
    snprintf(trial, sizeof(trial), "%s/trial-000", tmpdir);

    aligned_fstore *ma = NULL, *mb = NULL;
    CHECK_OK(aligned_fstore_create(trial, "ma", 16, 8, &ma));
    CHECK_OK(aligned_fstore_create(trial, "mb", 16, 8, &mb));

    const int N = 6;
    for (int i = 0; i < N; i++) {
        unsigned char fa[16], fb[16];
        memset(fa, 0x10 + i, sizeof(fa));
        memset(fb, 0x40 + i, sizeof(fb));
        aligned_frame_meta a = mk_meta((uint64_t)i, (aligned_ns)i * 1000000, 16);
        aligned_frame_meta b = mk_meta((uint64_t)(100 + i),
                                       (aligned_ns)i * 1000000 + 200000, 16);
        CHECK_OK(aligned_fstore_put(ma, &a, fa, sizeof(fa), NULL));
        CHECK_OK(aligned_fstore_put(mb, &b, fb, sizeof(fb), NULL));
    }

    aligned_ns a_ts[8], b_ts[8], b_raw[8];
    size_t a_idx[8], b_idx[8], na = 0, nb = 0;
    CHECK_OK(aligned_fstore_timeline(ma, a_ts, a_idx, 8, &na));
    CHECK_OK(aligned_fstore_timeline(mb, b_ts, b_idx, 8, &nb));
    for (size_t i = 0; i < nb; i++) {
        /* Pretend MB's own clock ran 7 s behind MA's. */
        b_raw[i] = b_ts[i] - 7 * ALIGNED_S;
    }

    aligned_match_result m;
    CHECK_OK(aligned_match(a_ts, na, b_ts, nb, 500000, 250000, &m));
    CHECK_EQ_I(m.npairs, N);

    CHECK_OK(aligned_run_write_pairs(trial, &m, ma, a_idx, mb, b_idx, b_raw,
                                     500000, 250000));

    aligned_fstore_close(ma);
    aligned_fstore_close(mb);

    aligned_reader *r = NULL;
    CHECK_OK(aligned_reader_open(trial, &r));
    CHECK_EQ_I(aligned_reader_count(r), N);
    CHECK_EQ_I(aligned_reader_frame_bytes(r), 16);

    for (size_t i = 0; i < aligned_reader_count(r); i++) {
        aligned_pair_info info;
        CHECK_OK(aligned_reader_info(r, i, &info));
        CHECK_EQ_I(info.a.seq, i);
        CHECK_EQ_I(info.b.seq, 100 + i);
        CHECK_EQ_I(info.delta_ns, 200000);
        /* Both the MA-domain estimate and MB's original reading survive. */
        CHECK_EQ_I(info.b.capture_ts - info.b_capture_ts_raw, 7 * ALIGNED_S);
        CHECK_EQ_I(info.a.width, 4);
        CHECK_EQ_I(info.a.format, ALIGNED_FMT_GRAY8);

        unsigned char ga[16], gb[16], wa[16], wb[16];
        CHECK_OK(aligned_reader_load(r, i, ga, sizeof(ga), gb, sizeof(gb)));
        memset(wa, (int)(0x10 + i), sizeof(wa));
        memset(wb, (int)(0x40 + i), sizeof(wb));
        CHECK_EQ_I(memcmp(ga, wa, sizeof(ga)), 0);
        CHECK_EQ_I(memcmp(gb, wb, sizeof(gb)), 0);
    }

    CHECK_EQ_I(aligned_reader_info(r, 999, NULL), ALIGNED_ERR_INVAL);
    aligned_reader_close(r);
    aligned_match_result_free(&m);
}

static int count_cb(const aligned_pair_info *info, const void *a, const void *b,
                    size_t frame_bytes, void *user)
{
    (void)a; (void)b; (void)frame_bytes;
    size_t *n = user;
    (*n)++;
    /* Indices must be handed out in order. */
    CHECK_EQ_I(info->index, *n - 1);
    return 0;
}

static int stop_cb(const aligned_pair_info *info, const void *a, const void *b,
                   size_t frame_bytes, void *user)
{
    (void)a; (void)b; (void)frame_bytes; (void)user;
    return info->index == 2 ? 42 : 0;
}

static void test_reader_foreach(void)
{
    char trial[600];
    snprintf(trial, sizeof(trial), "%s/trial-000", tmpdir);

    aligned_reader *r = NULL;
    CHECK_OK(aligned_reader_open(trial, &r));
    size_t n = 0;
    CHECK_OK(aligned_reader_foreach(r, count_cb, &n));
    CHECK_EQ_I(n, 6);
    /* A non-zero return stops the walk and reaches the caller intact. */
    CHECK_EQ_I(aligned_reader_foreach(r, stop_cb, NULL), 42);
    aligned_reader_close(r);
}

static void test_reader_rejects_missing(void)
{
    aligned_reader *r = NULL;
    CHECK_EQ_I(aligned_reader_open("build/definitely-not-a-run-dir", &r),
               ALIGNED_ERR_NOTFOUND);
}

/*
 * The aggregate reservoir.  Its whole job is to end up holding the best N
 * pairs offered across an arbitrary number of trials, without ever growing
 * past the disk it reserved.
 */
static void agg_offer(aligned_aggregate *ag, uint32_t trial, uint64_t seq,
                      aligned_ns a_ts, int64_t delta, int *accepted)
{
    unsigned char fa[16], fb[16];
    memset(fa, (int)(seq & 0xFF), sizeof(fa));
    memset(fb, (int)((seq + 128) & 0xFF), sizeof(fb));
    aligned_frame_meta a = mk_meta(seq, a_ts, 16);
    aligned_frame_meta b = mk_meta(seq + 1000, a_ts + delta, 16);
    CHECK_OK(aligned_aggregate_add(ag, trial, &a, fa, &b, fb,
                                   a_ts + delta - 7 * ALIGNED_S, delta, accepted));
}

static void test_aggregate_keeps_the_best(void)
{
    char dir[600];
    snprintf(dir, sizeof(dir), "%s/agg", tmpdir);

    aligned_aggregate *ag = NULL;
    CHECK_OK(aligned_aggregate_open(dir, 16, 4, &ag));
    CHECK_EQ_I(aligned_aggregate_count(ag), 0);
    /* Nothing held yet, so nothing has to be displaced. */
    CHECK(aligned_aggregate_worst(ag) == INT64_MAX);

    int acc = 0;
    /* Fill it with deliberately poor pairs. */
    for (int i = 0; i < 4; i++) {
        agg_offer(ag, 0, (uint64_t)i, (aligned_ns)i * ALIGNED_MS,
                  (int64_t)(9000 - i * 1000), &acc);
        CHECK_EQ_I(acc, 1);
    }
    CHECK_EQ_I(aligned_aggregate_count(ag), 4);
    CHECK_EQ_I(aligned_aggregate_worst(ag), 9000);

    /* A better pair from a later trial displaces the worst held one. */
    agg_offer(ag, 1, 100, 10 * ALIGNED_MS, 50, &acc);
    CHECK_EQ_I(acc, 1);
    CHECK_EQ_I(aligned_aggregate_count(ag), 4);   /* capacity respected */
    CHECK_EQ_I(aligned_aggregate_worst(ag), 8000);

    /* A worse one is declined without disturbing anything. */
    agg_offer(ag, 1, 101, 11 * ALIGNED_MS, 500000, &acc);
    CHECK_EQ_I(acc, 0);
    CHECK_EQ_I(aligned_aggregate_count(ag), 4);
    CHECK_EQ_I(aligned_aggregate_worst(ag), 8000);

    /* Tight counting is what a target is measured against. */
    CHECK_EQ_I(aligned_aggregate_tight_count(ag, 100), 1);
    CHECK_EQ_I(aligned_aggregate_tight_count(ag, 7500), 3);

    double mean = 0;
    int64_t maxa = 0;
    aligned_aggregate_stats(ag, &mean, &maxa);
    CHECK_EQ_I(maxa, 8000);

    CHECK_OK(aligned_aggregate_finish(ag, ALIGNED_MS, 100));
    aligned_aggregate_close(ag);

    /* It must read back through the ordinary reader, in time order. */
    aligned_reader *r = NULL;
    CHECK_OK(aligned_reader_open(dir, &r));
    CHECK_EQ_I(aligned_reader_count(r), 4);
    aligned_pair_info prev, cur;
    CHECK_OK(aligned_reader_info(r, 0, &prev));
    for (size_t i = 1; i < aligned_reader_count(r); i++) {
        CHECK_OK(aligned_reader_info(r, i, &cur));
        CHECK(cur.a.capture_ts >= prev.a.capture_ts);
        prev = cur;
    }
    /* Provenance survives: the displacing pair came from trial 1. */
    int saw_trial1 = 0;
    for (size_t i = 0; i < aligned_reader_count(r); i++) {
        CHECK_OK(aligned_reader_info(r, i, &cur));
        if (cur.trial == 1) {
            saw_trial1 = 1;
            CHECK_EQ_I(cur.delta_ns, 50);
        }
    }
    CHECK(saw_trial1);

    /* And the pixels still belong to the metadata they are filed under. */
    unsigned char ga[16], gb[16];
    CHECK_OK(aligned_reader_info(r, 0, &cur));
    CHECK_OK(aligned_reader_load(r, 0, ga, sizeof(ga), gb, sizeof(gb)));
    CHECK_EQ_I(ga[0], (int)(cur.a.seq & 0xFF));
    aligned_reader_close(r);
}

int main(void)
{
    tmp_setup();
    test_slab_basics();
    test_drop_reuses_slot();
    test_timeline_is_sorted();
    test_cull();
    test_manifest_written();
    test_pairs_round_trip();
    test_reader_foreach();
    test_reader_rejects_missing();
    test_aggregate_keeps_the_best();
    tmp_teardown();
    TEST_MAIN_END();
}

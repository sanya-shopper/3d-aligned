/*
 * End to end, as two real processes over a real socket.
 *
 * Only one machine is available, so the second host is simulated -- but only
 * where a simulation is honest.  The child process shifts its entire
 * monotonic clock domain, so its capture timestamps, its clock-probe replies
 * and its start deadlines are all consistently foreign, exactly as they would
 * be on another laptop.  Nothing in the library knows this is happening;
 * there is no test-only branch in the code under test.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "aligned/session.h"
#include "harness.h"

/* Small and fast: the logic under test is timing, not throughput. */
#define W          32
#define H          32
#define FPS        120.0
#define FRAMES     40
#define PERIOD_NS  ((aligned_ns)(ALIGNED_S / (int64_t)FPS))

/* Deliberately awkward numbers so an accidental identity mapping shows up. */
#define PEER_CLOCK_OFFSET_NS  9876543210LL
#define PEER_CLOCK_SKEW       12e-6
#define PEER_SENSOR_PHASE_NS  (3 * ALIGNED_MS)

static char tmpdir[512];

static void tmp_setup(void)
{
    /* The build tree lives outside the repo (CLAUDE.md T2); the Makefile
       exports BUILD so the scratch dir follows it. */
    snprintf(tmpdir, sizeof(tmpdir), "%s/test_e2e_XXXXXX",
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

static int make_synth(aligned_source **out, aligned_ns phase, double drop)
{
    aligned_synth_cfg cfg;
    aligned_synth_cfg_default(&cfg);
    cfg.width     = W;
    cfg.height    = H;
    cfg.fps       = FPS;
    cfg.phase_ns  = phase;
    cfg.jitter_ns = 100000;          /* 0.1 ms of timestamp noise */
    cfg.latency_ns = 4 * ALIGNED_MS; /* delivery lag, which must not matter */
    cfg.drop_rate = drop;
    cfg.realtime  = 1;
    cfg.seed      = phase ? 99 : 7;
    return aligned_synth_source_new(&cfg, out);
}

/* ------------------------------------------------------------ the run --- */

static int verify_pairs_on_disk(const char *dir, uint32_t expect_pairs)
{
    aligned_reader *r = NULL;
    int rc = aligned_reader_open(dir, &r);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "reader_open(%s): %s\n", dir, aligned_strstatus(rc));
        return 1;
    }

    int bad = 0;
    CHECK_EQ_I(aligned_reader_count(r), expect_pairs);
    CHECK_EQ_I(aligned_reader_frame_bytes(r),
               aligned_format_frame_bytes(ALIGNED_FMT_NV12, W, H));

    size_t n = aligned_reader_count(r);
    void *abuf = malloc(aligned_reader_frame_bytes(r));
    void *bbuf = malloc(aligned_reader_frame_bytes(r));
    for (size_t i = 0; i < n; i++) {
        aligned_pair_info info;
        if (aligned_reader_info(r, i, &info) != ALIGNED_OK) {
            bad++;
            continue;
        }
        if (aligned_reader_load(r, i, abuf, aligned_reader_frame_bytes(r),
                                bbuf, aligned_reader_frame_bytes(r)) != ALIGNED_OK) {
            bad++;
            continue;
        }

        /*
         * The synthetic camera stamps each frame's own identity into its
         * pixels.  Checking it here proves the bytes that came back off the
         * slab are the frames the metadata claims -- a slot-indexing bug
         * would sail past any check that only compares numbers to numbers.
         */
        uint64_t seq_a = 0, seq_b = 0;
        aligned_ns ts_a = 0, ts_b = 0;
        if (aligned_synth_decode_frame(abuf, aligned_reader_frame_bytes(r),
                                       &seq_a, &ts_a) != ALIGNED_OK ||
            aligned_synth_decode_frame(bbuf, aligned_reader_frame_bytes(r),
                                       &seq_b, &ts_b) != ALIGNED_OK) {
            bad++;
            continue;
        }
        if (seq_a != info.a.seq || seq_b != info.b.seq) {
            bad++;
        }
        if (ts_a != info.a.capture_ts) {
            bad++;   /* MA's frames are stored in MA's own domain, unmodified */
        }
        if (ts_b != info.b_capture_ts_raw) {
            bad++;   /* MB's raw stamp must survive the domain conversion */
        }
        /* And the conversion must actually have moved it. */
        if (info.b.capture_ts == info.b_capture_ts_raw) {
            bad++;
        }
    }
    free(abuf);
    free(bbuf);
    aligned_reader_close(r);

    CHECK_EQ_I(bad, 0);
    return bad;
}

static void test_full_run(void)
{
    int lfd = -1;
    CHECK_OK(aligned_tcp_listen("127.0.0.1", 0, &lfd));
    uint16_t port = 0;
    CHECK_OK(aligned_tcp_listener_port(lfd, &port));

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* --- MB ------------------------------------------------------- */
        close(lfd);
        aligned_clock_set_simulation(PEER_CLOCK_OFFSET_NS, PEER_CLOCK_SKEW);

        aligned_source *src = NULL;
        if (make_synth(&src, PEER_SENSOR_PHASE_NS, 0.0) != ALIGNED_OK) {
            _exit(3);
        }
        aligned_transport *t = NULL;
        if (aligned_tcp_connect("127.0.0.1", port, 5000, &t) != ALIGNED_OK) {
            _exit(4);
        }
        aligned_follower_cfg fcfg;
        aligned_follower_cfg_default(&fcfg);
        fcfg.verbose = 0;
        int rc = aligned_follower_run(t, src, &fcfg);
        aligned_transport_free(t);
        aligned_source_free(src);
        _exit(rc == ALIGNED_OK ? 0 : 5);
    }

    /* --- MA ----------------------------------------------------------- */
    aligned_transport *t = NULL;
    CHECK_OK(aligned_tcp_accept(lfd, 10000, &t));
    aligned_tcp_close_listener(lfd);

    aligned_source *src = NULL;
    CHECK_OK(make_synth(&src, 0, 0.0));

    aligned_conductor_cfg cfg;
    aligned_conductor_cfg_default(&cfg);
    cfg.store_root       = tmpdir;
    cfg.frames_per_trial = FRAMES;
    cfg.trials           = 2;
    cfg.fps              = FPS;
    cfg.width            = W;
    cfg.height           = H;
    cfg.format           = ALIGNED_FMT_NV12;
    cfg.tight_ns         = 500000;      /* 0.5 ms */
    cfg.warmup_ns        = 200 * ALIGNED_MS;
    cfg.clock_probes     = 20;
    cfg.verbose          = 0;
    cfg.keep_all_trials  = 1;           /* so both trials can be inspected */

    aligned_run_report rep;
    int rc = aligned_conductor_run(t, src, &cfg, &rep);
    CHECK_OK(rc);

    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status));
    CHECK_EQ_I(WEXITSTATUS(status), 0);

    if (rc != ALIGNED_OK) {
        aligned_run_report_free(&rep);
        aligned_transport_free(t);
        aligned_source_free(src);
        return;
    }

    CHECK_EQ_I(rep.trials_run, 2);

    /* Both sides should have captured close to everything we asked for. */
    for (uint32_t i = 0; i < rep.trials_run; i++) {
        CHECK(rep.trials[i].ma_frames >= FRAMES * 3 / 4);
        CHECK(rep.trials[i].mb_frames_received >= FRAMES * 3 / 4);
    }

    /* The clock model must have found the offset we injected. */
    CHECK(rep.clock.valid);
    double off = aligned_clock_offset_at(&rep.clock, aligned_now());
    CHECK_NEAR(off, (double)PEER_CLOCK_OFFSET_NS, 5.0e6);   /* within 5 ms */

    /*
     * Most frames should pair.  Anything less means the domain conversion or
     * the matcher is broken, not that the timing was unlucky.
     */
    CHECK(rep.pairs >= FRAMES * 2 / 3);

    /*
     * The point of repeating the experiment: MB's sensor starts 3 ms into the
     * frame period, so trial 0 cannot produce tightly matched pairs.  Trial 1
     * is armed with the residual phase subtracted, and should.
     */
    CHECK_EQ_I(rep.trials[0].pairs_tight, 0);
    CHECK_NEAR((double)rep.trials[0].residual_phase_ns,
               (double)PEER_SENSOR_PHASE_NS, 1.0e6);
    CHECK_NEAR((double)rep.trials[1].start_nudge_ns,
               -(double)PEER_SENSOR_PHASE_NS, 1.0e6);
    CHECK(rep.trials[1].pairs_tight > rep.trials[0].pairs_tight);
    CHECK(rep.trials[1].mean_abs_ns < rep.trials[0].mean_abs_ns);

    /*
     * The reported directory is the run-level aggregate, not any one trial,
     * and it must hold at least as many tight pairs as the best single trial
     * -- collecting across trials can only add.
     */
    CHECK(strstr(rep.pairs_dir, "/pairs") != NULL);
    CHECK_EQ_I(rep.best_trial, 1);
    CHECK(rep.pairs_tight >= rep.trials[1].pairs_tight);
    CHECK_EQ_I(rep.stop_reason, ALIGNED_STOP_TRIALS_DONE);
    CHECK(rep.elapsed_ns > 0);

    verify_pairs_on_disk(rep.pairs_dir, rep.pairs);

    /* The run summary must exist and name the winning directory. */
    char summary[600];
    snprintf(summary, sizeof(summary), "%s/run.txt", rep.run_dir);
    FILE *f = fopen(summary, "r");
    CHECK(f != NULL);
    if (f) {
        char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);
        CHECK(strstr(buf, "aggregate across all trials") != NULL);
        CHECK(strstr(buf, "matched pairs kept") != NULL);
        CHECK(strstr(buf, "stopped because") != NULL);
    }

    aligned_run_report_free(&rep);
    aligned_transport_free(t);
    aligned_source_free(src);
}

/*
 * A run where MB loses a third of its frames.  The pair count must fall, but
 * the pairs that survive must still be good ones -- a matcher that started
 * pairing across gaps would show up here as inflated counts and bad deltas.
 */
static void test_run_with_drops(void)
{
    int lfd = -1;
    CHECK_OK(aligned_tcp_listen("127.0.0.1", 0, &lfd));
    uint16_t port = 0;
    CHECK_OK(aligned_tcp_listener_port(lfd, &port));

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(lfd);
        aligned_clock_set_simulation(-4242424242LL, 0.0);
        aligned_source *src = NULL;
        if (make_synth(&src, 0, 0.34) != ALIGNED_OK) {
            _exit(3);
        }
        aligned_transport *t = NULL;
        if (aligned_tcp_connect("127.0.0.1", port, 5000, &t) != ALIGNED_OK) {
            _exit(4);
        }
        aligned_follower_cfg fcfg;
        aligned_follower_cfg_default(&fcfg);
        fcfg.verbose = 0;
        int rc = aligned_follower_run(t, src, &fcfg);
        aligned_transport_free(t);
        aligned_source_free(src);
        _exit(rc == ALIGNED_OK ? 0 : 5);
    }

    aligned_transport *t = NULL;
    CHECK_OK(aligned_tcp_accept(lfd, 10000, &t));
    aligned_tcp_close_listener(lfd);

    aligned_source *src = NULL;
    CHECK_OK(make_synth(&src, 0, 0.0));

    aligned_conductor_cfg cfg;
    aligned_conductor_cfg_default(&cfg);
    cfg.store_root       = tmpdir;
    cfg.frames_per_trial = FRAMES;
    cfg.trials           = 1;
    cfg.fps              = FPS;
    cfg.width  = W; cfg.height = H; cfg.format = ALIGNED_FMT_NV12;
    cfg.tight_ns   = 1 * ALIGNED_MS;
    cfg.warmup_ns  = 200 * ALIGNED_MS;
    cfg.clock_probes = 16;
    cfg.verbose = 0;

    aligned_run_report rep;
    int rc = aligned_conductor_run(t, src, &cfg, &rep);
    CHECK_OK(rc);

    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status));

    if (rc == ALIGNED_OK) {
        /* MB dropped a third of its frames, so MA has frames with no partner. */
        CHECK(rep.pairs > 0);
        CHECK(rep.pairs <= rep.trials[0].ma_frames);
        CHECK(rep.pairs <= rep.trials[0].mb_frames_received);
        /*
         * Whatever did pair must be inside the window; drops leave gaps, not
         * bad pairs.  The window comes from the report because the config
         * left it at its "half a frame period" default.
         */
        CHECK_EQ_I(rep.eps_ns, PERIOD_NS / 2);
        CHECK(rep.max_abs_ns <= rep.eps_ns);
        verify_pairs_on_disk(rep.pairs_dir, rep.pairs);
    }

    aligned_run_report_free(&rep);
    aligned_transport_free(t);
    aligned_source_free(src);
}

/* ------------------------------------------------------- handshake ------ */

typedef struct {
    aligned_transport *t;
    aligned_source    *src;
    int                rc;
} follower_arg;

static void *follower_thread(void *arg)
{
    follower_arg *fa = arg;
    aligned_follower_cfg cfg;
    aligned_follower_cfg_default(&cfg);
    cfg.verbose = 0;
    fa->rc = aligned_follower_run(fa->t, fa->src, &cfg);
    return NULL;
}

/*
 * Mismatched geometry must fail the handshake on both sides.  Quietly
 * accepting it would produce a run full of frames that cannot be compared,
 * and the damage would only surface when someone looked at the pixels.
 */
static void test_handshake_rejects_mismatch(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    aligned_synth_cfg scfg;
    aligned_synth_cfg_default(&scfg);
    scfg.width = 320; scfg.height = 240; scfg.realtime = 0;
    aligned_source *peer_src = NULL;
    CHECK_OK(aligned_synth_source_new(&scfg, &peer_src));

    follower_arg fa = { b, peer_src, ALIGNED_OK };
    pthread_t th;
    CHECK_EQ_I(pthread_create(&th, NULL, follower_thread, &fa), 0);

    aligned_synth_cfg lcfg;
    aligned_synth_cfg_default(&lcfg);
    lcfg.width = 640; lcfg.height = 480; lcfg.realtime = 0;
    aligned_source *local = NULL;
    CHECK_OK(aligned_synth_source_new(&lcfg, &local));

    aligned_conductor_cfg cfg;
    aligned_conductor_cfg_default(&cfg);
    cfg.store_root = tmpdir;
    cfg.width = 640; cfg.height = 480; cfg.format = ALIGNED_FMT_NV12;
    cfg.trials = 1;
    cfg.frames_per_trial = 4;
    cfg.verbose = 0;

    aligned_run_report rep;
    CHECK_EQ_I(aligned_conductor_run(a, local, &cfg, &rep), ALIGNED_ERR_UNSUPPORTED);
    /* Nothing was captured, so no run directory should have been created. */
    CHECK_EQ_I(rep.trials_run, 0);

    pthread_join(th, NULL);
    CHECK_EQ_I(fa.rc, ALIGNED_ERR_UNSUPPORTED);

    aligned_run_report_free(&rep);
    aligned_source_free(local);
    aligned_source_free(peer_src);
    aligned_transport_free(a);
    aligned_transport_free(b);
}

/* The conductor must refuse a local camera that disagrees with its config. */
static void test_local_geometry_mismatch(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    aligned_synth_cfg scfg;
    aligned_synth_cfg_default(&scfg);
    scfg.width = 320; scfg.height = 240; scfg.realtime = 0;
    aligned_source *local = NULL;
    CHECK_OK(aligned_synth_source_new(&scfg, &local));

    aligned_conductor_cfg cfg;
    aligned_conductor_cfg_default(&cfg);
    cfg.store_root = tmpdir;
    cfg.width = 640; cfg.height = 480;
    cfg.verbose = 0;

    aligned_run_report rep;
    CHECK_EQ_I(aligned_conductor_run(a, local, &cfg, &rep), ALIGNED_ERR_UNSUPPORTED);

    aligned_source_free(local);
    aligned_transport_free(a);
    aligned_transport_free(b);
}

/*
 * A caller that asks for a number of pairs rather than a number of trials.
 * The loop must stop as soon as the aggregate holds them, and say why.
 */
static void test_target_stops_early(void)
{
    int lfd = -1;
    CHECK_OK(aligned_tcp_listen("127.0.0.1", 0, &lfd));
    uint16_t port = 0;
    CHECK_OK(aligned_tcp_listener_port(lfd, &port));

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(lfd);
        aligned_clock_set_simulation(555000000LL, 0.0);
        aligned_source *src = NULL;
        if (make_synth(&src, 0, 0.0) != ALIGNED_OK) {
            _exit(3);
        }
        aligned_transport *t = NULL;
        if (aligned_tcp_connect("127.0.0.1", port, 5000, &t) != ALIGNED_OK) {
            _exit(4);
        }
        aligned_follower_cfg fcfg;
        aligned_follower_cfg_default(&fcfg);
        fcfg.verbose = 0;
        int rc = aligned_follower_run(t, src, &fcfg);
        aligned_transport_free(t);
        aligned_source_free(src);
        _exit(rc == ALIGNED_OK ? 0 : 5);
    }

    aligned_transport *t = NULL;
    CHECK_OK(aligned_tcp_accept(lfd, 10000, &t));
    aligned_tcp_close_listener(lfd);
    aligned_source *src = NULL;
    CHECK_OK(make_synth(&src, 0, 0.0));

    aligned_conductor_cfg cfg;
    aligned_conductor_cfg_default(&cfg);
    cfg.store_root         = tmpdir;
    cfg.frames_per_trial   = FRAMES;
    cfg.trials             = 20;      /* a ceiling we should never reach */
    cfg.target_tight_pairs = 10;
    cfg.fps    = FPS;
    cfg.width  = W; cfg.height = H; cfg.format = ALIGNED_FMT_NV12;
    cfg.tight_ns  = 2 * ALIGNED_MS;
    cfg.warmup_ns = 200 * ALIGNED_MS;
    cfg.clock_probes = 12;
    cfg.verbose = 0;

    aligned_run_report rep;
    int rc = aligned_conductor_run(t, src, &cfg, &rep);
    CHECK_OK(rc);

    int status = 0;
    waitpid(pid, &status, 0);

    if (rc == ALIGNED_OK) {
        CHECK_EQ_I(rep.stop_reason, ALIGNED_STOP_TARGET_REACHED);
        CHECK(rep.pairs_tight >= cfg.target_tight_pairs);
        /* Both cameras are in phase here, so one trial should suffice. */
        CHECK(rep.trials_run < cfg.trials);
        verify_pairs_on_disk(rep.pairs_dir, rep.pairs);
    }

    aligned_run_report_free(&rep);
    aligned_transport_free(t);
    aligned_source_free(src);
}

/* A run with no stopping condition at all must be refused, not run forever. */
static void test_unbounded_run_refused(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));
    aligned_synth_cfg scfg;
    aligned_synth_cfg_default(&scfg);
    scfg.width = W; scfg.height = H; scfg.fps = FPS; scfg.realtime = 0;
    aligned_source *local = NULL;
    CHECK_OK(aligned_synth_source_new(&scfg, &local));

    aligned_conductor_cfg cfg;
    aligned_conductor_cfg_default(&cfg);
    cfg.store_root = tmpdir;
    cfg.width = W; cfg.height = H; cfg.fps = FPS;
    cfg.trials = 0;
    cfg.target_tight_pairs = 0;
    cfg.time_budget_ns = 0;
    cfg.verbose = 0;

    aligned_run_report rep;
    CHECK_EQ_I(aligned_conductor_run(a, local, &cfg, &rep), ALIGNED_ERR_INVAL);

    aligned_source_free(local);
    aligned_transport_free(a);
    aligned_transport_free(b);
}

int main(void)
{
    tmp_setup();
    test_unbounded_run_refused();
    test_local_geometry_mismatch();
    test_handshake_rejects_mismatch();
    test_full_run();
    test_run_with_drops();
    test_target_stops_early();
    tmp_teardown();
    TEST_MAIN_END();
}

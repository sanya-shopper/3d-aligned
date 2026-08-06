/*
 * The two session roles.
 *
 * MA runs the conductor: it waits for MB, agrees on capture parameters,
 * measures the clock offset, runs trials, stores and pairs the frames, and
 * reports where the pairs landed.  MB runs the follower: it answers clock
 * probes, captures on command, and streams frames.
 *
 * A trial is: probe the clock, arm both sides with a start deadline, capture
 * N frames each, cull, pair, score.  Trials repeat because the phase between
 * two free-running sensors is not directly commandable -- see the note on
 * phase nudging below.
 */
#ifndef ALIGNED_SESSION_H
#define ALIGNED_SESSION_H

#include "aligned/aligned.h"
#include "aligned/source.h"
#include "aligned/store.h"
#include "aligned/transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ALIGNED_PATH_MAX 1024

typedef struct {
    const char *store_root;      /* where run directories are created */
    uint32_t    frames_per_trial;

    /*
     * Three independent ways to stop, whichever comes first.  At least one
     * must be set, or the run would never end.
     *
     *   trials            maximum number of trials; 0 means no limit
     *   target_tight_pairs stop as soon as the aggregate holds this many pairs
     *                     within tight_ns; 0 means no target
     *   time_budget_ns    wall-clock cap on the whole run; 0 means no cap
     *
     * Asking for a number of pairs is usually what a caller actually wants:
     * how long it takes to collect them depends on how far apart the two
     * cameras' frame rates drift, which is not knowable in advance.
     */
    uint32_t    trials;
    uint32_t    target_tight_pairs;
    aligned_ns  time_budget_ns;

    /*
     * The run-level reservoir of best pairs.  capacity 0 means "enough for
     * one trial, or the target, whichever is larger".  Space is reserved up
     * front, so this is also the run's disk budget for kept frames.
     */
    uint32_t    aggregate_capacity;
    double      fps;
    uint32_t    width, height, format;

    aligned_ns  match_eps_ns;    /* a pair beyond this is not a pair at all */
    aligned_ns  tight_ns;        /* "very closely matched"; the score */
    aligned_ns  cull_ns;         /* drop MB frames this far from any MA frame */

    /*
     * Lead time between arming MB and the agreed capture start.  It has to
     * cover ARM's flight over the wire plus however long the slower camera
     * takes to actually be running -- an AVCaptureSession is not instant.
     */
    aligned_ns  warmup_ns;

    int         clock_probes;    /* probes per sync round */
    int         keep_all_trials; /* 0: delete losing trials to save disk */
    int         verbose;

    /* Per-machine calibration, applied to the local source. */
    aligned_ns  capture_bias_ns;
} aligned_conductor_cfg;

void aligned_conductor_cfg_default(aligned_conductor_cfg *cfg);

typedef struct {
    uint32_t   trial;
    uint32_t   ma_frames;
    uint32_t   mb_frames_received;
    uint32_t   mb_frames_culled;
    uint32_t   pairs;
    uint32_t   pairs_tight;
    /*
     * Rate each camera actually achieved, from the median gap between its own
     * capture timestamps.  Requested rate and delivered rate are different
     * things -- a camera that quietly drops to a slower rate makes the two
     * sensors beat against each other, and without this you see only the
     * consequence (few tight pairs) and not the cause.
     */
    double     ma_fps;
    double     mb_fps;
    double     mean_abs_ns;
    int64_t    max_abs_ns;
    aligned_ns residual_phase_ns;
    aligned_ns start_nudge_ns;
    char       dir[ALIGNED_PATH_MAX];
} aligned_trial_report;

/* Why the trial loop stopped. */
enum {
    ALIGNED_STOP_TARGET_REACHED = 0,
    ALIGNED_STOP_TRIALS_DONE,
    ALIGNED_STOP_TIME_BUDGET,
    ALIGNED_STOP_ERROR
};
const char *aligned_stop_reason_name(int reason);

typedef struct {
    char                  run_dir[ALIGNED_PATH_MAX];   /* the run root */
    /*
     * The aggregate: the best pairs collected across every trial, and what a
     * caller should actually consume.  Open it with aligned_reader_open().
     */
    char                  pairs_dir[ALIGNED_PATH_MAX];
    int                   stop_reason;
    aligned_ns            elapsed_ns;
    uint32_t              trials_run;
    uint32_t              best_trial;
    uint32_t              pairs;        /* pairs in the best trial */
    uint32_t              pairs_tight;
    double                mean_abs_ns;
    int64_t               max_abs_ns;
    /*
     * The thresholds actually in force.  The config lets these default to
     * "half a frame period" and "one frame period", so reporting the resolved
     * values saves every caller from re-deriving them -- and from getting it
     * wrong if the defaults ever change.
     */
    aligned_ns            eps_ns;
    aligned_ns            tight_ns;
    aligned_ns            cull_ns;
    aligned_clock_model   clock;
    aligned_trial_report *trials;       /* trials_run entries; caller frees */
} aligned_run_report;

void aligned_run_report_free(aligned_run_report *r);

/*
 * Run the whole experiment.  Blocks until every trial is done.  `t` must
 * already be connected; `local` is MA's own camera.
 */
int aligned_conductor_run(aligned_transport *t, aligned_source *local,
                          const aligned_conductor_cfg *cfg,
                          aligned_run_report *out);

typedef struct {
    aligned_ns capture_bias_ns;
    int        verbose;
} aligned_follower_cfg;

void aligned_follower_cfg_default(aligned_follower_cfg *cfg);

/*
 * Serve the conductor until it says goodbye.  Returns ALIGNED_OK on a clean
 * shutdown.  The source's advertised geometry is what the conductor must
 * agree to; a mismatch fails the handshake rather than silently rescaling.
 */
int aligned_follower_run(aligned_transport *t, aligned_source *local,
                         const aligned_follower_cfg *cfg);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_SESSION_H */

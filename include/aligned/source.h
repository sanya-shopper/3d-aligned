/*
 * Frame sources.
 *
 * A source is a pull-model camera: start it, then block for frames one at a
 * time.  Pull rather than push keeps the session state machines linear and
 * makes the synthetic source in tests behave exactly like the real one.
 *
 * The AVFoundation backend lives in platform/source_avf.m and is compiled
 * into the binaries, not into the library -- the library stays C99.
 */
#ifndef ALIGNED_SOURCE_H
#define ALIGNED_SOURCE_H

#include "aligned/frame.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct aligned_source aligned_source;

typedef struct {
    /*
     * Begin capturing.  start_at is a local monotonic deadline; the source
     * should arrange for the sensor to be running by then and must not
     * report frames stamped before it.  0 means "as soon as possible".
     */
    int (*start)(void *ctx, aligned_ns start_at);
    int (*stop)(void *ctx);
    /*
     * Block until the next frame is available, then copy it into buf.
     * Returns ALIGNED_OK, ALIGNED_ERR_TIMEOUT if none arrived in time, or
     * ALIGNED_ERR_STATE if the source is stopped.
     */
    int (*next)(void *ctx, aligned_frame_meta *meta, void *buf, size_t cap,
                int timeout_ms);
    int (*info)(void *ctx, uint32_t *w, uint32_t *h, uint32_t *format,
                double *fps);
    void (*destroy)(void *ctx);
} aligned_source_vtbl;

aligned_source *aligned_source_new(const aligned_source_vtbl *vtbl, void *ctx);
void            aligned_source_free(aligned_source *s);

int aligned_source_start(aligned_source *s, aligned_ns start_at);
int aligned_source_stop(aligned_source *s);
int aligned_source_next(aligned_source *s, aligned_frame_meta *meta, void *buf,
                        size_t cap, int timeout_ms);
int aligned_source_info(aligned_source *s, uint32_t *w, uint32_t *h,
                        uint32_t *format, double *fps);

/*
 * Per-machine calibration constant, subtracted from every capture_ts this
 * source reports.  This is the hook for correcting residual sensor pipeline
 * latency that the timestamp itself does not account for -- measure it once
 * against an external strobe visible to both cameras, then set it here.
 * Defaults to 0.
 */
void       aligned_source_set_bias(aligned_source *s, aligned_ns bias_ns);
aligned_ns aligned_source_bias(const aligned_source *s);

/* ------------------------------------------------------ synthetic source */

/*
 * Deterministic fake camera, for tests and for dry runs without hardware.
 *
 * It models the parts of a real camera that make alignment hard: a
 * free-running sensor phase that the caller cannot command, per-frame
 * timestamp jitter, dropped frames, and a delivery latency between the
 * nominal capture instant and when next() returns.  The first bytes of each
 * frame encode seq and capture_ts, so a test can verify that the pixels which
 * came out the far end belong to the metadata they were paired under.
 */
typedef struct {
    uint32_t   width, height, format;
    double     fps;
    aligned_ns phase_ns;        /* sensor phase offset within a frame period */
    aligned_ns jitter_ns;       /* +/- uniform jitter on capture_ts */
    aligned_ns latency_ns;      /* capture_ts -> next() returns */
    double     drop_rate;       /* 0..1, fraction of frames never delivered */
    double     clock_skew;      /* fake clock skew, dimensionless */
    uint64_t   seed;
    int        realtime;        /* 1: pace to fps; 0: return frames instantly */
} aligned_synth_cfg;

void aligned_synth_cfg_default(aligned_synth_cfg *cfg);
int  aligned_synth_source_new(const aligned_synth_cfg *cfg, aligned_source **out);

/* Read back what the synthetic source stamped into the pixel data. */
int aligned_synth_decode_frame(const void *data, size_t n, uint64_t *seq_out,
                               aligned_ns *ts_out);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_SOURCE_H */

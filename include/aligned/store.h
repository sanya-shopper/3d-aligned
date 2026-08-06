/*
 * On-disk frame storage and the reader API downstream apps use.
 *
 * Layout of a run:
 *
 *   <root>/run-<wallclock>-<pid>/
 *       run.txt                 human-readable summary; best trial named here
 *       trial-000/
 *           ma.slab             preallocated, capacity * slot_bytes
 *           mb.slab
 *           frames_ma.csv       slot -> metadata
 *           frames_mb.csv
 *           pairs.csv           the matched pairs
 *           trial.txt           per-trial parameters and results
 *       trial-001/ ...
 *
 * Frames of a fixed-size format occupy fixed slots, so the space for ~500
 * frames per side is genuinely reserved up front rather than grown as we go,
 * random access is a single pread, and culling a frame is a slot handed back
 * to a free list instead of a file rewrite.
 */
#ifndef ALIGNED_STORE_H
#define ALIGNED_STORE_H

#include <stdio.h>

#include "aligned/frame.h"
#include "aligned/match.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ frame store */

typedef struct aligned_fstore aligned_fstore;

/*
 * Create (or reopen) a slab of `capacity` fixed-size slots at
 * <dir>/<name>.slab.  Fails with ALIGNED_ERR_NOSPACE if the filesystem does
 * not have room for the whole slab -- better to know before the experiment
 * than halfway through it.
 */
int    aligned_fstore_create(const char *dir, const char *name,
                             size_t slot_bytes, size_t capacity,
                             aligned_fstore **out);
void   aligned_fstore_close(aligned_fstore *fs);

/* Append a frame; the assigned slot comes back in slot_out. */
int    aligned_fstore_put(aligned_fstore *fs, const aligned_frame_meta *meta,
                          const void *data, size_t n, size_t *slot_out);
/* Drop entry i (not slot i), returning its slot to the free list. */
int    aligned_fstore_drop(aligned_fstore *fs, size_t index);
int    aligned_fstore_read(aligned_fstore *fs, size_t index, void *buf, size_t cap);

size_t aligned_fstore_count(const aligned_fstore *fs);      /* live entries */
/* Entries ever appended, including dropped ones; entry indices run [0,this). */
size_t aligned_fstore_entry_count(const aligned_fstore *fs);
size_t aligned_fstore_capacity(const aligned_fstore *fs);
size_t aligned_fstore_slot_bytes(const aligned_fstore *fs);
int    aligned_fstore_meta(const aligned_fstore *fs, size_t index,
                           aligned_frame_meta *out);
/* Slab slot backing entry `index`; this is what pairs.csv records. */
int    aligned_fstore_slot(const aligned_fstore *fs, size_t index, size_t *slot_out);
/* Live entries, ascending by capture_ts, into a caller array of >= count. */
int    aligned_fstore_timeline(const aligned_fstore *fs, aligned_ns *ts,
                               size_t *index_of, size_t cap, size_t *n_out);
/*
 * Revise an entry's capture timestamp.  Used once per trial, when the clock
 * model is refit with probes taken after the capture window and MB's frames
 * can be remapped into MA's domain more accurately than was possible live.
 */
int    aligned_fstore_set_capture_ts(aligned_fstore *fs, size_t index, aligned_ns ts);

/* `note` is written into the manifest header; pass NULL for none. */
int    aligned_fstore_write_manifest(const aligned_fstore *fs, const char *path,
                                     const char *note);

/*
 * Free every entry whose capture_ts is farther than window from all of the
 * given reference instants, considering only entries older than horizon (so a
 * frame is never culled before its potential partner has had time to arrive).
 * refs must be sorted ascending.  Returns the number of entries dropped.
 */
int aligned_fstore_cull(aligned_fstore *fs, const aligned_ns *refs, size_t nrefs,
                        aligned_ns window, aligned_ns horizon, size_t *dropped_out);

/* ------------------------------------------------------------ run writing */

typedef struct aligned_run_writer aligned_run_writer;

int aligned_run_writer_open(const char *root, aligned_run_writer **out);
const char *aligned_run_writer_dir(const aligned_run_writer *w);
int aligned_run_writer_trial_dir(aligned_run_writer *w, uint32_t trial,
                                 char *out, size_t cap);
/* Discard a trial that lost, to keep peak disk use to about two trials. */
int aligned_run_writer_drop_trial(aligned_run_writer *w, uint32_t trial);
int aligned_run_writer_close(aligned_run_writer *w);

/* Persist a trial's pair list next to the two slabs it references. */
int aligned_run_write_pairs(const char *trial_dir,
                            const aligned_match_result *m,
                            const aligned_fstore *ma, const size_t *ma_index_of,
                            const aligned_fstore *mb, const size_t *mb_index_of,
                            const aligned_ns *mb_raw_ts,
                            aligned_ns eps, aligned_ns tight);

/* ------------------------------------------------------------ run reading */

/*
 * The downstream API.  Point it at a trial directory -- the pathname BA
 * reports at the end of a run -- and iterate the matched pairs.
 */
typedef struct aligned_reader aligned_reader;

typedef struct {
    size_t             index;
    aligned_frame_meta a;              /* MA frame */
    aligned_frame_meta b;              /* MB frame; capture_ts in MA's domain */
    aligned_ns         b_capture_ts_raw;  /* as MB originally stamped it */
    int64_t            delta_ns;       /* b - a, in MA's domain */
    uint32_t           trial;          /* which trial produced this pair */
} aligned_pair_info;

/* ------------------------------------------------------- aggregate ----- */

/*
 * A run-level reservoir of the best pairs found across every trial.
 *
 * This exists because of how the hardware actually behaves.  When the two
 * cameras settle on slightly different frame rates -- which they do, and which
 * no API setting reliably prevents -- their relative phase sweeps through the
 * whole frame period rather than sitting still.  Each trial therefore sweeps
 * through perfect alignment once and yields a burst of very closely matched
 * pairs around that crossing.  Keeping only the single best trial throws the
 * other crossings away; collecting across trials is what actually maximises
 * the count of near-simultaneous pairs.
 *
 * Capacity is fixed and space is reserved up front, exactly like a trial's
 * slabs.  Once full, a new pair is admitted only by displacing the worst one
 * currently held, so disk stays bounded no matter how long the run goes on
 * and quality only ever improves.
 *
 * The result is written as an ordinary pairs directory, so aligned_reader
 * consumes it with no special case.
 */
typedef struct aligned_aggregate aligned_aggregate;

int aligned_aggregate_open(const char *dir, size_t slot_bytes, size_t capacity,
                           aligned_aggregate **out);

/*
 * Offer a pair.  Accepted if there is room, or if it is tighter than the
 * worst pair held.  *accepted (optional) reports which happened.  The frame
 * bytes are copied, so the caller's buffers are free afterwards.
 */
int aligned_aggregate_add(aligned_aggregate *ag, uint32_t trial,
                          const aligned_frame_meta *a, const void *a_data,
                          const aligned_frame_meta *b, const void *b_data,
                          aligned_ns b_raw_ts, int64_t delta_ns,
                          int *accepted);

size_t   aligned_aggregate_count(const aligned_aggregate *ag);
/* How many held pairs are within `tight`; this is the number a target counts. */
uint32_t aligned_aggregate_tight_count(const aligned_aggregate *ag, aligned_ns tight);
void     aligned_aggregate_stats(const aligned_aggregate *ag,
                                 double *mean_abs_ns, int64_t *max_abs_ns);
/* Worst |delta| currently held; INT64_MAX when not yet full. */
int64_t aligned_aggregate_worst(const aligned_aggregate *ag);
/* Write pairs.csv and the manifests. Call once, at the end of the run. */
int     aligned_aggregate_finish(aligned_aggregate *ag, aligned_ns eps,
                                 aligned_ns tight);
void    aligned_aggregate_close(aligned_aggregate *ag);

int    aligned_reader_open(const char *trial_dir, aligned_reader **out);
void   aligned_reader_close(aligned_reader *r);
size_t aligned_reader_count(const aligned_reader *r);
int    aligned_reader_info(const aligned_reader *r, size_t i, aligned_pair_info *out);

/* Copy both frames of pair i into caller buffers of at least frame_bytes. */
int    aligned_reader_load(aligned_reader *r, size_t i,
                           void *a_buf, size_t a_cap,
                           void *b_buf, size_t b_cap);
size_t aligned_reader_frame_bytes(const aligned_reader *r);

/*
 * Convenience iteration: the reader owns the pixel buffers, which stay valid
 * only for the duration of the callback.  Returning non-zero stops the walk
 * and is passed back to the caller.
 */
typedef int (*aligned_pair_fn)(const aligned_pair_info *info,
                               const void *a_data, const void *b_data,
                               size_t frame_bytes, void *user);
int aligned_reader_foreach(aligned_reader *r, aligned_pair_fn fn, void *user);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_STORE_H */

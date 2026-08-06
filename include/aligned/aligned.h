/*
 * aligned -- pairing camera frames captured on two hosts by the instant the
 *            photons hit each sensor.
 *
 * This umbrella header pulls in the whole public API.  The core is portable
 * C99 + POSIX.1-2008; nothing in the library links AVFoundation, Objective-C,
 * or any other macOS framework.  Platform capture backends plug in through
 * the frame-source vtable in <aligned/source.h>.
 */
#ifndef ALIGNED_ALIGNED_H
#define ALIGNED_ALIGNED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ALIGNED_VERSION_MAJOR 0
#define ALIGNED_VERSION_MINOR 1
#define ALIGNED_VERSION_PATCH 0

/* ---------------------------------------------------------------- status */

/*
 * Every fallible entry point returns int: 0 on success, one of these negative
 * values on failure.  No errno smuggling, no global error state.
 */
enum {
    ALIGNED_OK              =   0,
    ALIGNED_ERR_INVAL       =  -1,  /* bad argument */
    ALIGNED_ERR_NOMEM       =  -2,  /* allocation failed */
    ALIGNED_ERR_IO          =  -3,  /* filesystem or socket I/O failed */
    ALIGNED_ERR_PROTO       =  -4,  /* peer sent something unparseable */
    ALIGNED_ERR_TIMEOUT     =  -5,  /* deadline expired */
    ALIGNED_ERR_CLOSED      =  -6,  /* peer hung up */
    ALIGNED_ERR_NOSPACE     =  -7,  /* not enough free disk for the run */
    ALIGNED_ERR_STATE       =  -8,  /* call made in the wrong order */
    ALIGNED_ERR_UNSUPPORTED =  -9,  /* backend cannot do this */
    ALIGNED_ERR_NOTFOUND    = -10,  /* no such run, trial, or frame */
    ALIGNED_ERR_AGAIN       = -11   /* nothing available yet, retry */
};

const char *aligned_strstatus(int status);

/* ------------------------------------------------------------------ time */

/*
 * All timestamps are signed nanoseconds on a host-local monotonic clock.
 * On macOS this is deliberately mach_absolute_time() scaled to nanoseconds,
 * because that is the same domain AVFoundation stamps CMSampleBuffers in --
 * so a capture timestamp and an aligned_now() reading are directly
 * comparable without a conversion step that could silently drift.
 */
typedef int64_t aligned_ns;

#define ALIGNED_MS ((aligned_ns)1000000)
#define ALIGNED_S  ((aligned_ns)1000000000)

aligned_ns aligned_now(void);          /* monotonic, host-local */

/*
 * Shift this process's whole monotonic domain.  This exists so that two
 * processes on ONE machine can stand in for two hosts with genuinely
 * unrelated clocks: everything downstream -- capture timestamps, clock
 * probe replies, start deadlines -- moves together, which is precisely what
 * makes the simulation faithful rather than a special case in the code under
 * test.  Defaults to no shift; production binaries never call it.
 */
void aligned_clock_set_simulation(aligned_ns offset_ns, double skew);
aligned_ns aligned_wall_ns(void);      /* realtime, for naming runs only */
void       aligned_sleep_ns(aligned_ns duration);
void       aligned_sleep_until(aligned_ns deadline);

/* ------------------------------------------------------- clock agreement */

/*
 * MA and MB have unrelated monotonic clock origins, so MB's capture
 * timestamps mean nothing to MA until they are mapped into MA's domain.
 *
 * One probe is an NTP-style four-timestamp exchange:
 *
 *     t1  MA sends PING            (MA domain)
 *     t2  MB receives it           (MB domain)
 *     t3  MB sends PONG            (MB domain)
 *     t4  MA receives it           (MA domain)
 *
 * giving  round-trip = (t4-t1) - (t3-t2)  and  offset = ((t2-t1)+(t3-t4))/2,
 * where offset is (MB clock - MA clock).  Any single probe is contaminated by
 * asymmetric queueing delay, so the fit keeps only the lowest-RTT samples --
 * those are the ones least distorted -- and regresses offset against time to
 * recover clock skew as well.
 */
typedef struct {
    aligned_ns t1, t2, t3, t4;
} aligned_clock_sample;

typedef struct {
    aligned_ns ref_ma;        /* regression origin, MA domain */
    double     offset_ns;     /* (MB - MA) at ref_ma */
    double     skew;          /* d(offset)/dt, dimensionless (s per s) */
    double     rtt_min_ns;    /* best round trip seen; bounds the error */
    double     resid_rms_ns;  /* fit residual; a quality signal, not a bound */
    int        nsamples;      /* probes retained by the fit */
    int        valid;
} aligned_clock_model;

void aligned_clock_model_init(aligned_clock_model *m);

/*
 * Fit a model from raw probes.  keep_best selects how many of the lowest-RTT
 * samples survive filtering (<= 0 means "a quarter of them, at least 4").
 * Skew is only estimated when the retained samples span enough wall time to
 * make the slope meaningful; otherwise it stays 0 and the model is a pure
 * offset.
 */
int aligned_clock_model_fit(aligned_clock_model *m,
                            const aligned_clock_sample *samples, int n,
                            int keep_best);

/* Offset (MB - MA) predicted at an instant expressed in MA's domain. */
double aligned_clock_offset_at(const aligned_clock_model *m, aligned_ns t_ma);

/* Domain conversions.  Both are exact inverses to within a nanosecond. */
aligned_ns aligned_clock_to_ma(const aligned_clock_model *m, aligned_ns t_mb);
aligned_ns aligned_clock_to_mb(const aligned_clock_model *m, aligned_ns t_ma);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_ALIGNED_H */

/* Shared option parsing and setup for BA and BB. */
#ifndef ALIGNED_APPCOMMON_H
#define ALIGNED_APPCOMMON_H

#include <stdio.h>

#include "aligned/session.h"
#include "aligned/source.h"

typedef struct {
    int      synthetic;
    uint32_t width, height, format;
    double   fps;
    aligned_ns bias_ns;

    /* synthetic-only knobs */
    aligned_ns synth_phase_ns;
    aligned_ns synth_jitter_ns;
    aligned_ns synth_latency_ns;
    double     synth_drop;
    double     synth_skew;
    uint64_t   synth_seed;

    /* Whole-process clock simulation, so one machine can play two hosts. */
    aligned_ns sim_offset_ns;
    double     sim_skew;
} app_src_opts;

void app_src_opts_default(app_src_opts *o);

/*
 * One option parser for the flags BA and BB share.  Returns 1 if it consumed
 * the argument, 0 if the caller should handle it, negative on a bad value.
 * *i is advanced past any value the flag took.
 */
int app_parse_common(app_src_opts *o, int argc, char **argv, int *i);
void app_print_common_usage(FILE *f);

int app_make_source(const app_src_opts *o, aligned_source **out);

/*
 * Print the local addresses, flagging the ones that look like a
 * Thunderbolt/USB4 bridge -- that is the address BB needs and it is not
 * obvious which one it is.
 */
void app_print_interfaces(FILE *f);

int app_parse_double(const char *s, double *out);
int app_parse_i64(const char *s, long long *out);

#endif /* ALIGNED_APPCOMMON_H */

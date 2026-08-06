/*
 * BA -- the conductor.  Runs on MA.
 *
 * Start this first.  It waits for BB to connect over the cable, then drives
 * the trials and reports where the matched pairs ended up.
 */
#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include "appcommon.h"

static void usage(FILE *f, const char *argv0)
{
    fprintf(f,
"usage: %s [options]\n"
"\n"
"Conductor for a two-host frame alignment run.  Waits for BB, then captures\n"
"and pairs frames, repeating the experiment to improve the count of closely\n"
"matched pairs.\n"
"\n"
"connection:\n"
"  --bind ADDR            address to listen on (default: all interfaces)\n"
"  --port N               TCP port (default 47800)\n"
"  --wait-sec N           how long to wait for BB (default 600)\n"
"\n"
"experiment:\n"
"  --root DIR             where run directories go (default aligned-runs)\n"
"  --frames N             frames per side per trial (default 500)\n"
"  --trials N             maximum trials; 0 for no limit (default 3)\n"
"  --want N               stop once N pairs within --tight-us have been\n"
"                         collected across all trials\n"
"  --time-budget-sec N    stop after N seconds regardless\n"
"  --keep N               how many pairs the run keeps at most; this is the\n"
"                         disk budget (default: max of --frames and --want)\n"
"  --eps-us US            pair window; beyond this is not a pair (default: half a frame)\n"
"  --tight-us US          the 'very closely matched' bar (default 2000)\n"
"  --cull-us US           drop MB frames this far from any MA frame (default: one frame)\n"
"  --warmup-ms MS         lead time between arming BB and capture start (default 1200)\n"
"  --probes N             clock probes per sync round (default 24)\n"
"  --keep-all             keep every trial's frames, not just the best\n"
"  --quiet                only print the final report\n"
"\n"
"camera:\n", argv0);
    app_print_common_usage(f);
}

int main(int argc, char **argv)
{
    /* A dead peer mid-write must surface as an error, not kill the process. */
    signal(SIGPIPE, SIG_IGN);

    app_src_opts sopt;
    app_src_opts_default(&sopt);

    aligned_conductor_cfg cfg;
    aligned_conductor_cfg_default(&cfg);

    const char *bind_addr = NULL;
    long long port = 47800;
    long long wait_sec = 600;
    long long n = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int c = app_parse_common(&sopt, argc, argv, &i);
        if (c < 0) {
            return 2;
        }
        if (c > 0) {
            continue;
        }

        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(stdout, argv[0]);
            return 0;
        }
#define VAL()                                                        \
        do {                                                         \
            if (i + 1 >= argc) {                                     \
                fprintf(stderr, "%s needs a value\n", a);            \
                return 2;                                            \
            }                                                        \
        } while (0)

        if (strcmp(a, "--bind") == 0)            { VAL(); bind_addr = argv[++i]; }
        else if (strcmp(a, "--port") == 0)       { VAL(); if (app_parse_i64(argv[++i], &port)) return 2; }
        else if (strcmp(a, "--wait-sec") == 0)   { VAL(); if (app_parse_i64(argv[++i], &wait_sec)) return 2; }
        else if (strcmp(a, "--root") == 0)       { VAL(); cfg.store_root = argv[++i]; }
        else if (strcmp(a, "--frames") == 0)     { VAL(); if (app_parse_i64(argv[++i], &n) || n <= 0) return 2; cfg.frames_per_trial = (uint32_t)n; }
        else if (strcmp(a, "--trials") == 0)     { VAL(); if (app_parse_i64(argv[++i], &n) || n < 0) return 2; cfg.trials = (uint32_t)n; }
        else if (strcmp(a, "--want") == 0)       { VAL(); if (app_parse_i64(argv[++i], &n) || n < 0) return 2; cfg.target_tight_pairs = (uint32_t)n; }
        else if (strcmp(a, "--time-budget-sec") == 0) { VAL(); if (app_parse_i64(argv[++i], &n) || n < 0) return 2; cfg.time_budget_ns = (aligned_ns)n * ALIGNED_S; }
        else if (strcmp(a, "--keep") == 0)       { VAL(); if (app_parse_i64(argv[++i], &n) || n <= 0) return 2; cfg.aggregate_capacity = (uint32_t)n; }
        else if (strcmp(a, "--eps-us") == 0)     { VAL(); if (app_parse_i64(argv[++i], &n) || n < 0) return 2; cfg.match_eps_ns = (aligned_ns)n * 1000; }
        else if (strcmp(a, "--tight-us") == 0)   { VAL(); if (app_parse_i64(argv[++i], &n) || n < 0) return 2; cfg.tight_ns = (aligned_ns)n * 1000; }
        else if (strcmp(a, "--cull-us") == 0)    { VAL(); if (app_parse_i64(argv[++i], &n) || n < 0) return 2; cfg.cull_ns = (aligned_ns)n * 1000; }
        else if (strcmp(a, "--warmup-ms") == 0)  { VAL(); if (app_parse_i64(argv[++i], &n) || n < 0) return 2; cfg.warmup_ns = (aligned_ns)n * ALIGNED_MS; }
        else if (strcmp(a, "--probes") == 0)     { VAL(); if (app_parse_i64(argv[++i], &n) || n <= 0) return 2; cfg.clock_probes = (int)n; }
        else if (strcmp(a, "--keep-all") == 0)   { cfg.keep_all_trials = 1; }
        else if (strcmp(a, "--quiet") == 0)      { cfg.verbose = 0; }
        else {
            fprintf(stderr, "unknown option '%s' (try --help)\n", a);
            return 2;
        }
#undef VAL
    }

    cfg.width  = sopt.width;
    cfg.height = sopt.height;
    cfg.format = sopt.format;
    cfg.fps    = sopt.fps;
    cfg.capture_bias_ns = sopt.bias_ns;

    aligned_source *src = NULL;
    int rc = app_make_source(&sopt, &src);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "camera: %s\n", aligned_strstatus(rc));
        return 1;
    }

    int lfd = -1;
    rc = aligned_tcp_listen(bind_addr, (uint16_t)port, &lfd);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "listen on port %lld: %s\n", port, aligned_strstatus(rc));
        aligned_source_free(src);
        return 1;
    }
    uint16_t actual = (uint16_t)port;
    aligned_tcp_listener_port(lfd, &actual);

    if (cfg.verbose) {
        fprintf(stderr, "BA listening on port %u\n", (unsigned)actual);
        app_print_interfaces(stderr);
        fprintf(stderr, "waiting up to %llds for BB...\n", wait_sec);
    }

    aligned_transport *t = NULL;
    rc = aligned_tcp_accept(lfd, (int)(wait_sec * 1000), &t);
    aligned_tcp_close_listener(lfd);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "accept: %s\n", aligned_strstatus(rc));
        aligned_source_free(src);
        return 1;
    }

    aligned_run_report rep;
    rc = aligned_conductor_run(t, src, &cfg, &rep);

    /*
     * Report whatever completed even if a later trial failed -- a run that
     * died on trial 3 still produced usable pairs in trials 1 and 2, and
     * saying nothing about them would just lose the data.
     */
    if (rep.trials_run > 0) {
        printf("\n");
        printf("matched pairs directory : %s\n", rep.pairs_dir);
        printf("matched pairs           : %u\n", rep.pairs);
        printf("  within %lld us        : %u\n",
               (long long)(cfg.tight_ns / 1000), rep.pairs_tight);
        printf("mean |delta|            : %.1f us\n", rep.mean_abs_ns / 1000.0);
        printf("max  |delta|            : %.1f us\n", rep.max_abs_ns / 1000.0);
        printf("collected over          : %u trial(s) in %.1f s\n",
               rep.trials_run, (double)rep.elapsed_ns / 1e9);
        printf("stopped because         : %s\n",
               aligned_stop_reason_name(rep.stop_reason));
        printf("run directory           : %s\n", rep.run_dir);

        if (cfg.target_tight_pairs && rep.pairs_tight < cfg.target_tight_pairs) {
            printf("\nNOTE: asked for %u pairs within %lld us and collected %u.\n",
                   cfg.target_tight_pairs, (long long)(cfg.tight_ns / 1000),
                   rep.pairs_tight);
            printf("      Check the per-trial frame rates in run.txt -- if the two\n");
            printf("      cameras disagree, more trials will help but slowly.\n");
        }
    }
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "run ended early: %s\n", aligned_strstatus(rc));
    }

    aligned_run_report_free(&rep);
    aligned_transport_free(t);
    aligned_source_free(src);
    return rc == ALIGNED_OK ? 0 : 1;
}

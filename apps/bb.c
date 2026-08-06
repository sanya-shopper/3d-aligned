/*
 * BB -- the follower.  Runs on MB.
 *
 * Start this after BA.  It answers clock probes, captures on command, and
 * streams its frames to MA; MA does all the storing and pairing.
 */
#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include "appcommon.h"

static void usage(FILE *f, const char *argv0)
{
    fprintf(f,
"usage: %s --host ADDR [options]\n"
"\n"
"Follower for a two-host frame alignment run.  Connects to BA, then captures\n"
"and streams frames whenever BA asks for them.\n"
"\n"
"connection:\n"
"  --host ADDR            BA's address on the bridge interface (required)\n"
"  --port N               TCP port (default 47800)\n"
"  --connect-sec N        how long to keep retrying the connection (default 120)\n"
"  --quiet                suppress progress output\n"
"\n"
"camera:\n", argv0);
    app_print_common_usage(f);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    app_src_opts sopt;
    app_src_opts_default(&sopt);

    aligned_follower_cfg cfg;
    aligned_follower_cfg_default(&cfg);

    const char *host = NULL;
    long long port = 47800;
    long long connect_sec = 120;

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

        if (strcmp(a, "--host") == 0)             { VAL(); host = argv[++i]; }
        else if (strcmp(a, "--port") == 0)        { VAL(); if (app_parse_i64(argv[++i], &port)) return 2; }
        else if (strcmp(a, "--connect-sec") == 0) { VAL(); if (app_parse_i64(argv[++i], &connect_sec)) return 2; }
        else if (strcmp(a, "--quiet") == 0)       { cfg.verbose = 0; }
        else {
            fprintf(stderr, "unknown option '%s' (try --help)\n", a);
            return 2;
        }
#undef VAL
    }

    if (!host) {
        fprintf(stderr, "--host is required (try --help)\n");
        return 2;
    }
    cfg.capture_bias_ns = sopt.bias_ns;

    aligned_source *src = NULL;
    int rc = app_make_source(&sopt, &src);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "camera: %s\n", aligned_strstatus(rc));
        return 1;
    }

    /*
     * Retry rather than failing immediately: the operator will usually start
     * BB by hand a moment before or after BA is ready, and a race between two
     * laptops is not an error worth aborting a run for.
     */
    aligned_transport *t = NULL;
    aligned_ns give_up = aligned_now() + (aligned_ns)connect_sec * ALIGNED_S;
    for (;;) {
        rc = aligned_tcp_connect(host, (uint16_t)port, 5000, &t);
        if (rc == ALIGNED_OK) {
            break;
        }
        if (aligned_now() >= give_up) {
            fprintf(stderr, "connect to %s:%lld: %s\n", host, port,
                    aligned_strstatus(rc));
            aligned_source_free(src);
            return 1;
        }
        aligned_sleep_ns(500 * ALIGNED_MS);
    }

    if (cfg.verbose) {
        fprintf(stderr, "BB connected to %s:%lld\n", host, port);
    }

    rc = aligned_follower_run(t, src, &cfg);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "session ended: %s\n", aligned_strstatus(rc));
    } else if (cfg.verbose) {
        fprintf(stderr, "done\n");
    }

    aligned_transport_free(t);
    aligned_source_free(src);
    return rc == ALIGNED_OK ? 0 : 1;
}

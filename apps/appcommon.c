#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "appcommon.h"

#ifdef ALIGNED_HAVE_AVF
#include "source_avf.h"
#endif

void app_src_opts_default(app_src_opts *o)
{
    memset(o, 0, sizeof(*o));
    o->width  = 640;
    o->height = 480;
    o->format = ALIGNED_FMT_NV12;
    o->fps    = 30.0;
    o->synth_jitter_ns  = 200000;
    o->synth_latency_ns = 8 * ALIGNED_MS;
    o->synth_seed       = 1;
}

int app_parse_double(const char *s, double *out)
{
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || !end || *end != '\0' || end == s) {
        return -1;
    }
    *out = v;
    return 0;
}

int app_parse_i64(const char *s, long long *out)
{
    char *end = NULL;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || end == s) {
        return -1;
    }
    *out = v;
    return 0;
}

#define NEEDVAL()                                        \
    do {                                                 \
        if (*i + 1 >= argc) {                            \
            fprintf(stderr, "%s needs a value\n", a);    \
            return -1;                                   \
        }                                                \
        v = argv[++(*i)];                                \
    } while (0)

int app_parse_common(app_src_opts *o, int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    const char *v = NULL;
    long long n = 0;
    double d = 0;

    if (strcmp(a, "--synthetic") == 0) {
        o->synthetic = 1;
        return 1;
    }
    if (strcmp(a, "--width") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n) || n <= 0) return -1;
        o->width = (uint32_t)n;
        return 1;
    }
    if (strcmp(a, "--height") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n) || n <= 0) return -1;
        o->height = (uint32_t)n;
        return 1;
    }
    if (strcmp(a, "--format") == 0) {
        NEEDVAL();
        if (aligned_format_from_name(v, &o->format) != ALIGNED_OK) {
            fprintf(stderr, "unknown format '%s'\n", v);
            return -1;
        }
        return 1;
    }
    if (strcmp(a, "--fps") == 0) {
        NEEDVAL();
        if (app_parse_double(v, &d) || d <= 0) return -1;
        o->fps = d;
        return 1;
    }
    if (strcmp(a, "--bias-us") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n)) return -1;
        o->bias_ns = (aligned_ns)n * 1000;
        return 1;
    }
    /*
     * Both simulation knobs are only recorded here and applied together in
     * app_make_source: aligned_clock_set_simulation takes the full state, so
     * applying them one at a time would have each flag clear the other.
     */
    if (strcmp(a, "--clock-offset-ms") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n)) return -1;
        o->sim_offset_ns = (aligned_ns)n * ALIGNED_MS;
        return 1;
    }
    if (strcmp(a, "--clock-skew-ppm") == 0) {
        NEEDVAL();
        if (app_parse_double(v, &d)) return -1;
        o->sim_skew = d * 1e-6;
        return 1;
    }
    if (strcmp(a, "--synth-phase-us") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n)) return -1;
        o->synth_phase_ns = (aligned_ns)n * 1000;
        return 1;
    }
    if (strcmp(a, "--synth-jitter-us") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n) || n < 0) return -1;
        o->synth_jitter_ns = (aligned_ns)n * 1000;
        return 1;
    }
    if (strcmp(a, "--synth-latency-ms") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n) || n < 0) return -1;
        o->synth_latency_ns = (aligned_ns)n * ALIGNED_MS;
        return 1;
    }
    if (strcmp(a, "--synth-drop") == 0) {
        NEEDVAL();
        if (app_parse_double(v, &d) || d < 0 || d >= 1) return -1;
        o->synth_drop = d;
        return 1;
    }
    if (strcmp(a, "--synth-skew-ppm") == 0) {
        NEEDVAL();
        if (app_parse_double(v, &d)) return -1;
        o->synth_skew = d * 1e-6;
        return 1;
    }
    if (strcmp(a, "--synth-seed") == 0) {
        NEEDVAL();
        if (app_parse_i64(v, &n)) return -1;
        o->synth_seed = (uint64_t)n;
        return 1;
    }
    return 0;
}

void app_print_common_usage(FILE *f)
{
    fprintf(f,
"  --synthetic            use the built-in fake camera instead of hardware\n"
"  --width N  --height N  frame geometry (default 640x480)\n"
"  --format NAME          nv12 | gray8 | bgra (default nv12)\n"
"  --fps F                nominal capture rate (default 30)\n"
"  --bias-us US           per-machine capture latency calibration\n"
"  --clock-offset-ms MS   shift this process's monotonic clock (simulation)\n"
"  --clock-skew-ppm PPM   add clock skew (simulation)\n"
"  --synth-phase-us US    fake sensor phase offset\n"
"  --synth-jitter-us US   fake timestamp jitter\n"
"  --synth-latency-ms MS  fake delivery latency\n"
"  --synth-drop F         fake dropped-frame fraction (0..1)\n"
"  --synth-skew-ppm PPM   fake sensor clock skew\n"
"  --synth-seed N         fake camera PRNG seed\n");
}

int app_make_source(const app_src_opts *o, aligned_source **out)
{
    if (o->sim_offset_ns != 0 || o->sim_skew != 0.0) {
        aligned_clock_set_simulation(o->sim_offset_ns, o->sim_skew);
    }
    if (o->synthetic) {
        aligned_synth_cfg cfg;
        aligned_synth_cfg_default(&cfg);
        cfg.width      = o->width;
        cfg.height     = o->height;
        cfg.format     = o->format;
        cfg.fps        = o->fps;
        cfg.phase_ns   = o->synth_phase_ns;
        cfg.jitter_ns  = o->synth_jitter_ns;
        cfg.latency_ns = o->synth_latency_ns;
        cfg.drop_rate  = o->synth_drop;
        cfg.clock_skew = o->synth_skew;
        cfg.seed       = o->synth_seed;
        cfg.realtime   = 1;
        return aligned_synth_source_new(&cfg, out);
    }
#ifdef ALIGNED_HAVE_AVF
    return aligned_avf_source_new(o->width, o->height, o->format, o->fps, out);
#else
    fprintf(stderr, "built without camera support; use --synthetic\n");
    return ALIGNED_ERR_UNSUPPORTED;
#endif
}

/*
 * Two different things can carry a Mac-to-Mac cable, and the operator needs
 * to be told which address to dial:
 *
 *   - The Thunderbolt bridge, which macOS names "bridge0".
 *   - A USB CDC-NCM peer link, which appears as an ordinary "enN" with no
 *     hint in its name that it is the cable at all.
 *
 * The NCM case cannot be recognised from the interface name, so fall back to
 * the signature that actually distinguishes a direct cable: a self-assigned
 * IPv4 link-local address, which is what you get when two machines are wired
 * together with no DHCP server between them.
 */
static int looks_like_bridge(const char *ifname)
{
    return strncmp(ifname, "bridge", 6) == 0;
}

static int is_ipv4_link_local(int family, const char *host)
{
    return family == AF_INET && strncmp(host, "169.254.", 8) == 0;
}

void app_print_interfaces(FILE *f)
{
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0) {
        return;
    }
    fprintf(f, "local addresses (BB should dial the one on the cable):\n");
    for (struct ifaddrs *ifa = list; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr) {
            continue;
        }
        int fam = ifa->ifa_addr->sa_family;
        if (fam != AF_INET && fam != AF_INET6) {
            continue;
        }
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) {
            continue;
        }
        socklen_t sl = (fam == AF_INET) ? sizeof(struct sockaddr_in)
                                        : sizeof(struct sockaddr_in6);
        char host[NI_MAXHOST];
        if (getnameinfo(ifa->ifa_addr, sl, host, sizeof(host), NULL, 0,
                        NI_NUMERICHOST) != 0) {
            continue;
        }
        const char *tag = "";
        if (looks_like_bridge(ifa->ifa_name)) {
            tag = "  <-- Thunderbolt/USB4 bridge";
        } else if (is_ipv4_link_local(fam, host)) {
            tag = "  <-- self-assigned: likely the direct cable";
        }
        fprintf(f, "  %-10s %-46s%s\n", ifa->ifa_name, host, tag);
    }
    freeifaddrs(list);
}

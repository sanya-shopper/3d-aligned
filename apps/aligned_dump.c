/*
 * aligned-dump -- worked example of the downstream reader API.
 *
 * Point it at the pairs directory BA reports and it walks every matched pair.
 * This is the shape any consuming app takes: open, iterate, do your own work
 * with the two frames, close.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aligned/source.h"
#include "aligned/store.h"

typedef struct {
    size_t   n;
    int64_t  sum_abs;
    int64_t  max_abs;
    size_t   within_1ms;
    int      verify_synth;
    size_t   synth_bad;
    int      list;
    long     extract;
    const char *out_dir;
} walk_state;

static int write_pgm(const char *path, const unsigned char *y,
                     uint32_t w, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    fprintf(f, "P5\n%u %u\n255\n", w, h);
    size_t n = (size_t)w * h;
    int ok = fwrite(y, 1, n, f) == n;
    if (fclose(f) != 0) {
        ok = 0;
    }
    return ok ? 0 : -1;
}

static int on_pair(const aligned_pair_info *info, const void *a, const void *b,
                   size_t frame_bytes, void *user)
{
    walk_state *st = user;
    int64_t d = info->delta_ns < 0 ? -info->delta_ns : info->delta_ns;

    st->n++;
    st->sum_abs += d;
    if (d > st->max_abs) {
        st->max_abs = d;
    }
    if (d <= 1000000) {
        st->within_1ms++;
    }

    if (st->list) {
        printf("%6zu  ma_seq=%-6llu mb_seq=%-6llu  ma=%lld  mb=%lld  delta=%+.3f ms\n",
               info->index,
               (unsigned long long)info->a.seq, (unsigned long long)info->b.seq,
               (long long)info->a.capture_ts, (long long)info->b.capture_ts,
               (double)info->delta_ns / 1e6);
    }

    /*
     * The synthetic camera stamps each frame's identity into its own pixels,
     * so this proves the bytes that came back off the disk belong to the
     * metadata they were paired under -- not merely that the numbers agree.
     */
    if (st->verify_synth) {
        uint64_t seq_a = 0, seq_b = 0;
        aligned_ns ts_a = 0, ts_b = 0;
        if (aligned_synth_decode_frame(a, frame_bytes, &seq_a, &ts_a) != ALIGNED_OK ||
            aligned_synth_decode_frame(b, frame_bytes, &seq_b, &ts_b) != ALIGNED_OK ||
            seq_a != info->a.seq || seq_b != info->b.seq ||
            ts_a != info->a.capture_ts ||
            ts_b != info->b_capture_ts_raw) {
            st->synth_bad++;
        }
    }

    if (st->extract >= 0 && (size_t)st->extract == info->index && st->out_dir) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/pair-%05zu-ma.pgm", st->out_dir, info->index);
        if (write_pgm(path, a, info->a.width, info->a.height) != 0) {
            fprintf(stderr, "could not write %s\n", path);
        } else {
            printf("wrote %s\n", path);
        }
        snprintf(path, sizeof(path), "%s/pair-%05zu-mb.pgm", st->out_dir, info->index);
        if (write_pgm(path, b, info->b.width, info->b.height) != 0) {
            fprintf(stderr, "could not write %s\n", path);
        } else {
            printf("wrote %s\n", path);
        }
    }
    return 0;
}

static void usage(FILE *f, const char *argv0)
{
    fprintf(f,
"usage: %s [options] TRIAL_DIR\n"
"\n"
"Walk the matched frame pairs in a trial directory.\n"
"\n"
"  --list             print one line per pair\n"
"  --verify-synth     check the synthetic camera's in-frame stamps\n"
"  --extract N        write pair N's luma planes as PGM files\n"
"  --out DIR          where --extract writes (default: the trial directory)\n",
        argv0);
}

int main(int argc, char **argv)
{
    walk_state st;
    memset(&st, 0, sizeof(st));
    st.extract = -1;

    const char *dir = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--list") == 0) {
            st.list = 1;
        } else if (strcmp(a, "--verify-synth") == 0) {
            st.verify_synth = 1;
        } else if (strcmp(a, "--extract") == 0 && i + 1 < argc) {
            st.extract = strtol(argv[++i], NULL, 10);
        } else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
            st.out_dir = argv[++i];
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(stdout, argv[0]);
            return 0;
        } else if (a[0] == '-') {
            fprintf(stderr, "unknown option '%s'\n", a);
            return 2;
        } else {
            dir = a;
        }
    }
    if (!dir) {
        usage(stderr, argv[0]);
        return 2;
    }
    if (!st.out_dir) {
        st.out_dir = dir;
    }

    aligned_reader *r = NULL;
    int rc = aligned_reader_open(dir, &r);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "open %s: %s\n", dir, aligned_strstatus(rc));
        return 1;
    }

    printf("pairs: %zu   frame bytes: %zu\n",
           aligned_reader_count(r), aligned_reader_frame_bytes(r));

    rc = aligned_reader_foreach(r, on_pair, &st);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "walk: %s\n", aligned_strstatus(rc));
        aligned_reader_close(r);
        return 1;
    }

    if (st.n > 0) {
        printf("\nmean |delta| : %.1f us\n", (double)st.sum_abs / (double)st.n / 1000.0);
        printf("max  |delta| : %.1f us\n", (double)st.max_abs / 1000.0);
        printf("within 1 ms  : %zu of %zu\n", st.within_1ms, st.n);
    }
    if (st.verify_synth) {
        printf("synthetic stamp mismatches: %zu\n", st.synth_bad);
    }

    aligned_reader_close(r);
    return (st.verify_synth && st.synth_bad > 0) ? 1 : 0;
}

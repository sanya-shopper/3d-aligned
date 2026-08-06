#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aligned/session.h"
#include "proto.h"

#define CTRL_TIMEOUT_MS   15000
#define HELLO_TIMEOUT_MS  600000   /* BA may sit waiting for a human at BB */
#define FRAME_TIMEOUT_MS  20000

static void logf_if(int on, const char *fmt, ...);

#include <stdarg.h>

static void logf_if(int on, const char *fmt, ...)
{
    if (!on) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

/* ------------------------------------------------------------- defaults - */

void aligned_conductor_cfg_default(aligned_conductor_cfg *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->store_root       = "aligned-runs";
    cfg->frames_per_trial = 500;
    cfg->trials           = 3;
    cfg->target_tight_pairs = 0;      /* no target; run the trials and stop */
    cfg->time_budget_ns     = 0;
    cfg->aggregate_capacity = 0;      /* derived below from frames and target */
    cfg->fps              = 30.0;
    cfg->width            = 640;
    cfg->height           = 480;
    cfg->format           = ALIGNED_FMT_NV12;
    cfg->match_eps_ns     = 0;              /* 0 -> half a frame period */
    cfg->tight_ns         = 2 * ALIGNED_MS;
    cfg->cull_ns          = 0;              /* 0 -> one frame period */
    cfg->warmup_ns        = 1200 * ALIGNED_MS;
    cfg->clock_probes     = 24;
    cfg->keep_all_trials  = 0;
    cfg->verbose          = 1;
}

const char *aligned_stop_reason_name(int reason)
{
    switch (reason) {
    case ALIGNED_STOP_TARGET_REACHED: return "target reached";
    case ALIGNED_STOP_TRIALS_DONE:    return "trial limit reached";
    case ALIGNED_STOP_TIME_BUDGET:    return "time budget exhausted";
    case ALIGNED_STOP_ERROR:          return "stopped by an error";
    default:                          return "unknown";
    }
}

void aligned_follower_cfg_default(aligned_follower_cfg *cfg)
{
    if (cfg) {
        memset(cfg, 0, sizeof(*cfg));
        cfg->verbose = 1;
    }
}

void aligned_run_report_free(aligned_run_report *r)
{
    if (r) {
        free(r->trials);
        r->trials = NULL;
    }
}

/* --------------------------------------------------------- clock probing */

typedef struct {
    aligned_clock_sample *v;
    int                   n;
    int                   cap;
} sample_bag;

static int bag_push(sample_bag *b, aligned_clock_sample s)
{
    if (b->n == b->cap) {
        int ncap = b->cap ? b->cap * 2 : 64;
        aligned_clock_sample *nv = realloc(b->v, (size_t)ncap * sizeof(*nv));
        if (!nv) {
            return ALIGNED_ERR_NOMEM;
        }
        b->v   = nv;
        b->cap = ncap;
    }
    b->v[b->n++] = s;
    return ALIGNED_OK;
}

/*
 * One round of clock probes.  Probes are spaced slightly apart so they do not
 * all queue behind one another and report the same congestion; the fit
 * discards all but the fastest anyway.
 */
static int clock_round(aligned_transport *t, int probes, sample_bag *bag, int verbose)
{
    unsigned char payload[12];
    unsigned char reply[28];

    for (int i = 0; i < probes; i++) {
        aligned_put_u32(payload, (uint32_t)i);
        aligned_ns t1 = aligned_now();
        aligned_put_i64(payload + 4, t1);

        int rc = aligned_proto_write(t, ALIGNED_MSG_PING, payload, sizeof(payload),
                                     CTRL_TIMEOUT_MS);
        if (rc != ALIGNED_OK) {
            return rc;
        }

        aligned_msg_hdr hdr;
        rc = aligned_proto_read_hdr(t, &hdr, CTRL_TIMEOUT_MS);
        if (rc != ALIGNED_OK) {
            return rc;
        }
        aligned_ns t4 = aligned_now();
        if (hdr.type != ALIGNED_MSG_PONG || hdr.len != sizeof(reply)) {
            return ALIGNED_ERR_PROTO;
        }
        rc = aligned_proto_read_body(t, reply, hdr.len, CTRL_TIMEOUT_MS);
        if (rc != ALIGNED_OK) {
            return rc;
        }
        if (aligned_get_u32(reply) != (uint32_t)i) {
            return ALIGNED_ERR_PROTO;
        }

        aligned_clock_sample s;
        s.t1 = aligned_get_i64(reply + 4);
        s.t2 = aligned_get_i64(reply + 12);
        s.t3 = aligned_get_i64(reply + 20);
        s.t4 = t4;
        if (s.t1 != t1) {
            return ALIGNED_ERR_PROTO;
        }
        rc = bag_push(bag, s);
        if (rc != ALIGNED_OK) {
            return rc;
        }
        aligned_sleep_ns(2 * ALIGNED_MS);
    }
    logf_if(verbose, "  clock: %d probes this round (%d total)\n", probes, bag->n);
    return ALIGNED_OK;
}

static int ns_cmp(const void *pa, const void *pb)
{
    aligned_ns a = *(const aligned_ns *)pa, b = *(const aligned_ns *)pb;
    return (a > b) - (a < b);
}

/*
 * Achieved frame rate from the median gap between consecutive timestamps.
 * Median, not mean, so a few dropped frames widen one gap without dragging
 * the estimate: we want the cadence the sensor actually ran at.
 */
static double achieved_fps(const aligned_ns *ts, size_t n)
{
    if (n < 3) {
        return 0.0;
    }
    aligned_ns *gaps = calloc(n - 1, sizeof(*gaps));
    if (!gaps) {
        return 0.0;
    }
    for (size_t i = 1; i < n; i++) {
        gaps[i - 1] = ts[i] - ts[i - 1];
    }
    qsort(gaps, n - 1, sizeof(*gaps), ns_cmp);
    aligned_ns med = gaps[(n - 1) / 2];
    free(gaps);
    return med > 0 ? (double)ALIGNED_S / (double)med : 0.0;
}

/* ------------------------------------------------- MA's own capture loop */

typedef struct {
    aligned_source  *src;
    aligned_fstore  *fs;
    size_t           frame_bytes;
    uint32_t         target;
    aligned_ns       start_at;
    aligned_ns       deadline;

    pthread_mutex_t  lock;
    aligned_ns      *ts;        /* capture instants so far, ascending */
    size_t           nts;
    uint32_t         captured;
    int              rc;
    int              stop;
} local_cap;

static void *local_cap_thread(void *arg)
{
    local_cap *lc = arg;
    void *buf = malloc(lc->frame_bytes);
    if (!buf) {
        lc->rc = ALIGNED_ERR_NOMEM;
        return NULL;
    }

    while (lc->captured < lc->target) {
        pthread_mutex_lock(&lc->lock);
        int stop = lc->stop;
        pthread_mutex_unlock(&lc->lock);
        if (stop) {
            break;
        }

        aligned_ns remain = lc->deadline - aligned_now();
        if (remain <= 0) {
            lc->rc = ALIGNED_ERR_TIMEOUT;
            break;
        }
        int wait_ms = (int)(remain / ALIGNED_MS);
        if (wait_ms > 1000) {
            wait_ms = 1000;   /* wake often enough to notice a stop request */
        }

        aligned_frame_meta meta;
        int rc = aligned_source_next(lc->src, &meta, buf, lc->frame_bytes, wait_ms);
        if (rc == ALIGNED_ERR_TIMEOUT) {
            continue;
        }
        if (rc != ALIGNED_OK) {
            lc->rc = rc;
            break;
        }
        /* A source must not report frames from before the agreed start. */
        if (meta.capture_ts < lc->start_at) {
            continue;
        }

        rc = aligned_fstore_put(lc->fs, &meta, buf, meta.bytes, NULL);
        if (rc != ALIGNED_OK) {
            lc->rc = rc;
            break;
        }
        pthread_mutex_lock(&lc->lock);
        lc->ts[lc->nts++] = meta.capture_ts;
        lc->captured++;
        pthread_mutex_unlock(&lc->lock);
    }

    free(buf);
    return NULL;
}

/* ------------------------------------------------------------- conductor */

typedef struct {
    aligned_ns *raw;      /* MB's own timestamps, by fstore entry index */
    size_t      n;
    size_t      cap;
} raw_ts_list;

static int raw_push(raw_ts_list *l, aligned_ns t)
{
    if (l->n == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 512;
        aligned_ns *nv = realloc(l->raw, ncap * sizeof(*nv));
        if (!nv) {
            return ALIGNED_ERR_NOMEM;
        }
        l->raw = nv;
        l->cap = ncap;
    }
    l->raw[l->n++] = t;
    return ALIGNED_OK;
}

static int handshake(aligned_transport *t, const aligned_conductor_cfg *cfg,
                     uint32_t *w, uint32_t *h, uint32_t *fmt, double *fps)
{
    aligned_msg_hdr hdr;
    int rc = aligned_proto_read_hdr(t, &hdr, HELLO_TIMEOUT_MS);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    if (hdr.type != ALIGNED_MSG_HELLO || hdr.len != 20) {
        return ALIGNED_ERR_PROTO;
    }
    unsigned char p[20];
    rc = aligned_proto_read_body(t, p, hdr.len, CTRL_TIMEOUT_MS);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    *w   = aligned_get_u32(p);
    *h   = aligned_get_u32(p + 4);
    *fmt = aligned_get_u32(p + 8);
    *fps = aligned_get_f64(p + 12);

    /*
     * Geometry has to match exactly.  Silently rescaling or reinterpreting
     * MB's frames would make every downstream comparison quietly wrong, and
     * the failure would show up as bad pixels long after the run.
     */
    uint32_t status = 0;
    if (*w != cfg->width || *h != cfg->height || *fmt != cfg->format) {
        status = 1;
    }
    unsigned char ack[4];
    aligned_put_u32(ack, status);
    int wrc = aligned_proto_write(t, ALIGNED_MSG_HELLO_ACK, ack, sizeof(ack),
                                  CTRL_TIMEOUT_MS);
    if (wrc != ALIGNED_OK) {
        return wrc;
    }
    return status == 0 ? ALIGNED_OK : ALIGNED_ERR_UNSUPPORTED;
}

static int write_run_summary(const char *run_dir, const aligned_conductor_cfg *cfg,
                             const aligned_run_report *rep)
{
    char path[ALIGNED_PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/run.txt", run_dir) >= (int)sizeof(path)) {
        return ALIGNED_ERR_INVAL;
    }
    FILE *f = fopen(path, "w");
    if (!f) {
        return ALIGNED_ERR_IO;
    }
    fprintf(f, "aligned run summary\n");
    fprintf(f, "===================\n\n");
    fprintf(f, "frames requested per side : %u\n", cfg->frames_per_trial);
    fprintf(f, "trials run                : %u\n", rep->trials_run);
    if (cfg->target_tight_pairs) {
        fprintf(f, "target (tight pairs)      : %u\n", cfg->target_tight_pairs);
    }
    if (cfg->time_budget_ns > 0) {
        fprintf(f, "time budget               : %.1f s\n",
                (double)cfg->time_budget_ns / 1e9);
    }
    fprintf(f, "aggregate capacity        : %u pairs\n", cfg->aggregate_capacity);
    fprintf(f, "geometry                  : %ux%u %s @ %.3f fps\n",
            cfg->width, cfg->height, aligned_format_name(cfg->format), cfg->fps);
    fprintf(f, "pair window (eps)         : %lld ns\n", (long long)cfg->match_eps_ns);
    fprintf(f, "tight threshold           : %lld ns\n", (long long)cfg->tight_ns);
    fprintf(f, "\nclock model (MB - MA)\n");
    fprintf(f, "  offset at ref           : %.0f ns\n", rep->clock.offset_ns);
    fprintf(f, "  skew                    : %.3f ppm\n", rep->clock.skew * 1e6);
    fprintf(f, "  best round trip         : %.0f ns\n", rep->clock.rtt_min_ns);
    fprintf(f, "  fit residual rms        : %.0f ns\n", rep->clock.resid_rms_ns);
    fprintf(f, "  probes retained         : %d\n", rep->clock.nsamples);

    fprintf(f, "\nper-trial results\n");
    fprintf(f, "%-6s %7s %8s %7s %8s %7s %7s %8s %11s %11s\n",
            "trial", "ma", "ma_fps", "mb", "mb_fps", "culled", "pairs",
            "tight", "mean|dt|ns", "nudge_ns");
    for (uint32_t i = 0; i < rep->trials_run; i++) {
        const aligned_trial_report *tr = &rep->trials[i];
        fprintf(f, "%-6u %7u %8.2f %7u %8.2f %7u %7u %8u %11.0f %11lld\n",
                tr->trial, tr->ma_frames, tr->ma_fps,
                tr->mb_frames_received, tr->mb_fps,
                tr->mb_frames_culled, tr->pairs, tr->pairs_tight,
                tr->mean_abs_ns, (long long)tr->start_nudge_ns);
    }

    fprintf(f, "\naggregate across all trials\n");
    fprintf(f, "  matched pairs kept      : %u\n", rep->pairs);
    fprintf(f, "  within tight threshold  : %u\n", rep->pairs_tight);
    fprintf(f, "  mean |delta|            : %.0f ns\n", rep->mean_abs_ns);
    fprintf(f, "  max  |delta|            : %lld ns\n", (long long)rep->max_abs_ns);
    fprintf(f, "  pairs directory         : %s\n", rep->pairs_dir);
    fprintf(f, "\nrichest single trial      : %u\n", rep->best_trial);
    fprintf(f, "stopped because           : %s\n",
            aligned_stop_reason_name(rep->stop_reason));
    fprintf(f, "elapsed                   : %.1f s\n",
            (double)rep->elapsed_ns / 1e9);

    int rc = (ferror(f) || fclose(f) != 0) ? ALIGNED_ERR_IO : ALIGNED_OK;
    return rc;
}

int aligned_conductor_run(aligned_transport *t, aligned_source *local,
                          const aligned_conductor_cfg *cfg_in,
                          aligned_run_report *out)
{
    if (!t || !local || !cfg_in || !out) {
        return ALIGNED_ERR_INVAL;
    }

    aligned_conductor_cfg cfg = *cfg_in;
    if (cfg.frames_per_trial == 0 || cfg.fps <= 0.0) {
        return ALIGNED_ERR_INVAL;
    }
    /*
     * Refuse a run with no way to end.  Silently substituting a limit would
     * be worse: the caller would think they had asked for something they had
     * not, and find out an hour later.
     */
    if (cfg.trials == 0 && cfg.target_tight_pairs == 0 && cfg.time_budget_ns <= 0) {
        return ALIGNED_ERR_INVAL;
    }
    if (cfg.aggregate_capacity == 0) {
        cfg.aggregate_capacity = cfg.frames_per_trial;
        if (cfg.target_tight_pairs > cfg.aggregate_capacity) {
            cfg.aggregate_capacity = cfg.target_tight_pairs;
        }
    }

    aligned_ns period = (aligned_ns)((double)ALIGNED_S / cfg.fps);
    if (cfg.match_eps_ns <= 0) {
        cfg.match_eps_ns = period / 2;
    }
    if (cfg.cull_ns <= 0) {
        cfg.cull_ns = period;
    }

    size_t frame_bytes = aligned_format_frame_bytes(cfg.format, cfg.width, cfg.height);
    if (frame_bytes == 0) {
        return ALIGNED_ERR_UNSUPPORTED;  /* variable-size formats need a slab redesign */
    }

    /* MA's own camera must agree with the configuration too. */
    uint32_t lw, lh, lfmt;
    double   lfps;
    int rc = aligned_source_info(local, &lw, &lh, &lfmt, &lfps);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    if (lw != cfg.width || lh != cfg.height || lfmt != cfg.format) {
        return ALIGNED_ERR_UNSUPPORTED;
    }
    aligned_source_set_bias(local, cfg.capture_bias_ns);

    memset(out, 0, sizeof(*out));
    out->eps_ns   = cfg.match_eps_ns;
    out->tight_ns = cfg.tight_ns;
    out->cull_ns  = cfg.cull_ns;

    uint32_t rw, rh, rfmt;
    double   rfps;
    logf_if(cfg.verbose, "waiting for the other side...\n");
    rc = handshake(t, &cfg, &rw, &rh, &rfmt, &rfps);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    logf_if(cfg.verbose, "peer connected on %s: %ux%u %s @ %.2f fps\n",
            aligned_transport_name(t), rw, rh, aligned_format_name(rfmt), rfps);

    aligned_run_writer *writer = NULL;
    rc = aligned_run_writer_open(cfg.store_root, &writer);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    snprintf(out->run_dir, sizeof(out->run_dir), "%s", aligned_run_writer_dir(writer));

    char agg_dir[ALIGNED_PATH_MAX];
    snprintf(agg_dir, sizeof(agg_dir), "%s/pairs", out->run_dir);
    aligned_aggregate *agg = NULL;
    rc = aligned_aggregate_open(agg_dir, frame_bytes, cfg.aggregate_capacity, &agg);
    if (rc != ALIGNED_OK) {
        aligned_run_writer_close(writer);
        return rc;
    }
    snprintf(out->pairs_dir, sizeof(out->pairs_dir), "%s", agg_dir);

    /*
     * Trial reports grow with the run when there is no fixed trial count, so
     * the array cannot simply be sized to cfg.trials.
     */
    uint32_t trial_cap = cfg.trials ? cfg.trials : 16;
    out->trials = calloc(trial_cap, sizeof(*out->trials));
    if (!out->trials) {
        aligned_aggregate_close(agg);
        aligned_run_writer_close(writer);
        return ALIGNED_ERR_NOMEM;
    }

    sample_bag bag = { NULL, 0, 0 };
    aligned_clock_model model;
    aligned_clock_model_init(&model);

    aligned_ns nudge = 0;
    /* Tracked only so the report can say which trial happened to be richest;
     * nothing selects on it any more -- the aggregate spans all of them. */
    size_t best_tight = 0;
    uint32_t agg_tight = 0;

    aligned_ns run_started = aligned_now();
    int reached_target = 0;
    out->stop_reason = ALIGNED_STOP_TRIALS_DONE;

    for (uint32_t trial = 0; ; trial++) {
        if (cfg.trials && trial >= cfg.trials) {
            out->stop_reason = ALIGNED_STOP_TRIALS_DONE;
            break;
        }
        if (cfg.time_budget_ns > 0 &&
            aligned_now() - run_started >= cfg.time_budget_ns) {
            out->stop_reason = ALIGNED_STOP_TIME_BUDGET;
            break;
        }
        if (trial >= trial_cap) {
            uint32_t ncap = trial_cap * 2;
            aligned_trial_report *nt = realloc(out->trials, ncap * sizeof(*nt));
            if (!nt) {
                rc = ALIGNED_ERR_NOMEM;
                goto done;
            }
            memset(nt + trial_cap, 0, (ncap - trial_cap) * sizeof(*nt));
            out->trials = nt;
            trial_cap = ncap;
        }

        aligned_trial_report *tr = &out->trials[trial];
        tr->trial = trial;
        tr->start_nudge_ns = nudge;

        if (cfg.trials) {
            logf_if(cfg.verbose, "\ntrial %u/%u (start nudge %+lld us)\n",
                    trial + 1, cfg.trials, (long long)(nudge / 1000));
        } else {
            logf_if(cfg.verbose, "\ntrial %u (start nudge %+lld us)\n",
                    trial + 1, (long long)(nudge / 1000));
        }

        /* --- clock, before ------------------------------------------- */
        rc = clock_round(t, cfg.clock_probes, &bag, cfg.verbose);
        if (rc != ALIGNED_OK) {
            goto done;
        }
        rc = aligned_clock_model_fit(&model, bag.v, bag.n, 0);
        if (rc != ALIGNED_OK) {
            goto done;
        }

        /* --- storage -------------------------------------------------- */
        char trial_dir[ALIGNED_PATH_MAX];
        rc = aligned_run_writer_trial_dir(writer, trial, trial_dir, sizeof(trial_dir));
        if (rc != ALIGNED_OK) {
            goto done;
        }
        snprintf(tr->dir, sizeof(tr->dir), "%s", trial_dir);

        aligned_fstore *fs_ma = NULL, *fs_mb = NULL;
        rc = aligned_fstore_create(trial_dir, "ma", frame_bytes,
                                   cfg.frames_per_trial, &fs_ma);
        if (rc != ALIGNED_OK) {
            goto done;
        }
        rc = aligned_fstore_create(trial_dir, "mb", frame_bytes,
                                   cfg.frames_per_trial, &fs_mb);
        if (rc != ALIGNED_OK) {
            aligned_fstore_close(fs_ma);
            goto done;
        }

        raw_ts_list raws = { NULL, 0, 0 };
        aligned_ns *ma_ts_live = calloc(cfg.frames_per_trial, sizeof(*ma_ts_live));
        void *rxbuf = malloc(frame_bytes);
        if (!ma_ts_live || !rxbuf) {
            rc = ALIGNED_ERR_NOMEM;
            goto trial_cleanup;
        }

        /* --- arm both sides ------------------------------------------- */
        aligned_ns start_ma = aligned_now() + cfg.warmup_ns;
        aligned_ns start_mb = aligned_clock_to_mb(&model, start_ma + nudge);
        aligned_ns cap_span = (aligned_ns)((double)cfg.frames_per_trial /
                                           cfg.fps * (double)ALIGNED_S);
        aligned_ns deadline = start_ma + cap_span * 2 + 5 * ALIGNED_S;

        unsigned char arm[28];
        aligned_put_u32(arm, trial);
        aligned_put_u32(arm + 4, cfg.frames_per_trial);
        aligned_put_i64(arm + 8, start_mb);
        aligned_put_f64(arm + 16, cfg.fps);
        aligned_put_u32(arm + 24, (uint32_t)(cap_span / ALIGNED_MS + 10000));
        rc = aligned_proto_write(t, ALIGNED_MSG_ARM, arm, sizeof(arm), CTRL_TIMEOUT_MS);
        if (rc != ALIGNED_OK) {
            goto trial_cleanup;
        }

        /* --- capture -------------------------------------------------- */
        local_cap lc;
        memset(&lc, 0, sizeof(lc));
        lc.src         = local;
        lc.fs          = fs_ma;
        lc.frame_bytes = frame_bytes;
        lc.target      = cfg.frames_per_trial;
        lc.start_at    = start_ma;
        lc.deadline    = deadline;
        lc.ts          = ma_ts_live;
        pthread_mutex_init(&lc.lock, NULL);

        rc = aligned_source_start(local, start_ma);
        if (rc != ALIGNED_OK) {
            pthread_mutex_destroy(&lc.lock);
            goto trial_cleanup;
        }

        pthread_t th;
        if (pthread_create(&th, NULL, local_cap_thread, &lc) != 0) {
            aligned_source_stop(local);
            pthread_mutex_destroy(&lc.lock);
            rc = ALIGNED_ERR_IO;
            goto trial_cleanup;
        }

        uint32_t mb_received = 0;
        size_t   mb_culled   = 0;
        int      trial_ended = 0;
        unsigned char metabuf[ALIGNED_META_WIRE];

        while (!trial_ended) {
            if (aligned_now() > deadline) {
                rc = ALIGNED_ERR_TIMEOUT;
                break;
            }
            aligned_msg_hdr hdr;
            rc = aligned_proto_read_hdr(t, &hdr, FRAME_TIMEOUT_MS);
            if (rc != ALIGNED_OK) {
                break;
            }

            if (hdr.type == ALIGNED_MSG_TRIAL_END) {
                unsigned char te[8];
                if (hdr.len != sizeof(te)) {
                    rc = ALIGNED_ERR_PROTO;
                    break;
                }
                rc = aligned_proto_read_body(t, te, hdr.len, CTRL_TIMEOUT_MS);
                if (rc != ALIGNED_OK) {
                    break;
                }
                trial_ended = 1;
                continue;
            }

            if (hdr.type != ALIGNED_MSG_FRAME || hdr.len < ALIGNED_META_WIRE) {
                rc = aligned_proto_skip_body(t, hdr.len, FRAME_TIMEOUT_MS);
                if (rc != ALIGNED_OK) {
                    break;
                }
                continue;
            }

            rc = aligned_proto_read_body(t, metabuf, ALIGNED_META_WIRE, FRAME_TIMEOUT_MS);
            if (rc != ALIGNED_OK) {
                break;
            }
            aligned_frame_meta rmeta;
            aligned_meta_decode(&rmeta, metabuf);
            uint32_t payload = hdr.len - ALIGNED_META_WIRE;
            if (payload != rmeta.bytes || payload > frame_bytes) {
                rc = ALIGNED_ERR_PROTO;
                break;
            }
            rc = aligned_proto_read_body(t, rxbuf, payload, FRAME_TIMEOUT_MS);
            if (rc != ALIGNED_OK) {
                break;
            }
            mb_received++;

            aligned_ns raw = rmeta.capture_ts;
            aligned_frame_meta stored = rmeta;
            stored.capture_ts = aligned_clock_to_ma(&model, raw);

            size_t entry = 0;
            rc = aligned_fstore_put(fs_mb, &stored, rxbuf, payload, NULL);
            if (rc == ALIGNED_ERR_NOSPACE) {
                /* Should not happen -- the slab is sized for the request --
                 * but if MB oversends, cull hard rather than lose the run. */
                pthread_mutex_lock(&lc.lock);
                size_t nma = lc.nts;
                pthread_mutex_unlock(&lc.lock);
                size_t freed = 0;
                aligned_fstore_cull(fs_mb, ma_ts_live, nma, cfg.cull_ns,
                                    (aligned_ns)INT64_MAX, &freed);
                mb_culled += freed;
                rc = aligned_fstore_put(fs_mb, &stored, rxbuf, payload, NULL);
            }
            if (rc != ALIGNED_OK) {
                break;
            }
            entry = aligned_fstore_count(fs_mb);
            (void)entry;
            rc = raw_push(&raws, raw);
            if (rc != ALIGNED_OK) {
                break;
            }

            /*
             * Cull as we go: any MB frame older than MA's newest frame by
             * more than the cull window can never find a partner, because
             * every future MA frame is later still.
             */
            if ((mb_received % 32) == 0) {
                pthread_mutex_lock(&lc.lock);
                size_t nma = lc.nts;
                aligned_ns newest = nma ? lc.ts[nma - 1] : 0;
                pthread_mutex_unlock(&lc.lock);
                if (nma > 0) {
                    size_t freed = 0;
                    aligned_fstore_cull(fs_mb, ma_ts_live, nma, cfg.cull_ns,
                                        newest - cfg.cull_ns, &freed);
                    mb_culled += freed;
                }
            }
        }

        pthread_mutex_lock(&lc.lock);
        lc.stop = 1;
        pthread_mutex_unlock(&lc.lock);
        pthread_join(th, NULL);
        aligned_source_stop(local);
        pthread_mutex_destroy(&lc.lock);

        if (rc == ALIGNED_OK && lc.rc != ALIGNED_OK && lc.rc != ALIGNED_ERR_TIMEOUT) {
            rc = lc.rc;
        }
        if (rc != ALIGNED_OK) {
            goto trial_cleanup;
        }

        tr->ma_frames          = lc.captured;
        tr->mb_frames_received = mb_received;

        /* --- clock, after --------------------------------------------- */
        rc = clock_round(t, cfg.clock_probes, &bag, cfg.verbose);
        if (rc != ALIGNED_OK) {
            goto trial_cleanup;
        }
        rc = aligned_clock_model_fit(&model, bag.v, bag.n, 0);
        if (rc != ALIGNED_OK) {
            goto trial_cleanup;
        }

        /*
         * Remap MB's frames with the refit model.  The probes taken after the
         * capture window bracket it, so this estimate is better than the one
         * available live -- and it is the one the pairing actually uses.
         */
        {
            size_t nent = raws.n;
            for (size_t i = 0; i < nent; i++) {
                aligned_fstore_set_capture_ts(fs_mb, i,
                                              aligned_clock_to_ma(&model, raws.raw[i]));
            }
        }

        /* --- final cull and match -------------------------------------- */
        size_t nma = 0, nmb = 0;
        aligned_ns *ma_ts = calloc(cfg.frames_per_trial + 1, sizeof(*ma_ts));
        size_t *ma_idx    = calloc(cfg.frames_per_trial + 1, sizeof(*ma_idx));
        aligned_ns *mb_ts = calloc(raws.n + 1, sizeof(*mb_ts));
        size_t *mb_idx    = calloc(raws.n + 1, sizeof(*mb_idx));
        aligned_ns *mb_raw_sorted = calloc(raws.n + 1, sizeof(*mb_raw_sorted));
        if (!ma_ts || !ma_idx || !mb_ts || !mb_idx || !mb_raw_sorted) {
            free(ma_ts); free(ma_idx); free(mb_ts); free(mb_idx); free(mb_raw_sorted);
            rc = ALIGNED_ERR_NOMEM;
            goto trial_cleanup;
        }

        rc = aligned_fstore_timeline(fs_ma, ma_ts, ma_idx,
                                     cfg.frames_per_trial + 1, &nma);
        if (rc == ALIGNED_OK) {
            size_t freed = 0;
            aligned_fstore_cull(fs_mb, ma_ts, nma, cfg.cull_ns,
                                (aligned_ns)INT64_MAX, &freed);
            mb_culled += freed;
            rc = aligned_fstore_timeline(fs_mb, mb_ts, mb_idx, raws.n + 1, &nmb);
        }
        if (rc != ALIGNED_OK) {
            free(ma_ts); free(ma_idx); free(mb_ts); free(mb_idx); free(mb_raw_sorted);
            goto trial_cleanup;
        }
        for (size_t i = 0; i < nmb; i++) {
            mb_raw_sorted[i] = raws.raw[mb_idx[i]];
        }
        tr->mb_frames_culled = (uint32_t)mb_culled;

        aligned_match_result m;
        rc = aligned_match(ma_ts, nma, mb_ts, nmb, cfg.match_eps_ns, cfg.tight_ns, &m);
        if (rc != ALIGNED_OK) {
            free(ma_ts); free(ma_idx); free(mb_ts); free(mb_idx); free(mb_raw_sorted);
            goto trial_cleanup;
        }

        tr->pairs        = (uint32_t)m.npairs;
        tr->pairs_tight  = (uint32_t)m.n_tight;
        tr->mean_abs_ns  = m.mean_abs_ns;
        tr->max_abs_ns   = m.max_abs_ns;
        tr->ma_fps       = achieved_fps(ma_ts, nma);
        tr->mb_fps       = achieved_fps(mb_ts, nmb);

        /*
         * Two cameras at different rates cannot be fixed by any amount of
         * retrying: their relative phase sweeps the whole frame period, so
         * only the fraction of pairs that happen to fall near a crossing will
         * ever be tight.  Say so plainly rather than letting the operator
         * infer it from a disappointing tight count.
         */
        if (tr->ma_fps > 0 && tr->mb_fps > 0) {
            double rel = (tr->ma_fps - tr->mb_fps) / tr->mb_fps;
            if (rel < 0) {
                rel = -rel;
            }
            if (rel > 0.01) {
                logf_if(cfg.verbose,
                    "  WARNING: cameras are running at different rates "
                    "(MA %.2f fps, MB %.2f fps, %.1f%% apart).\n"
                    "           Their relative phase will sweep the whole frame "
                    "period, so retrying cannot help.\n",
                    tr->ma_fps, tr->mb_fps, rel * 100.0);
            }
        }

        aligned_ns phase = 0;
        if (aligned_match_residual_phase(&m, period, &phase) == ALIGNED_OK) {
            tr->residual_phase_ns = phase;
        }

        char mpath[ALIGNED_PATH_MAX];
        snprintf(mpath, sizeof(mpath), "%s/frames_ma.csv", trial_dir);
        aligned_fstore_write_manifest(fs_ma, mpath, "capture_ns is MA's own clock");
        snprintf(mpath, sizeof(mpath), "%s/frames_mb.csv", trial_dir);
        aligned_fstore_write_manifest(fs_mb, mpath,
            "capture_ns has been mapped into MA's clock domain; "
            "pairs.csv also records MB's raw timestamps");

        rc = aligned_run_write_pairs(trial_dir, &m, fs_ma, ma_idx, fs_mb, mb_idx,
                                     mb_raw_sorted, cfg.match_eps_ns, cfg.tight_ns);

        logf_if(cfg.verbose,
                "  ma=%u @%.2ffps  mb=%u @%.2ffps  culled=%u -> %zu pairs "
                "(%zu within %lld us), mean |dt| %.0f us, phase %+lld us\n",
                tr->ma_frames, tr->ma_fps, tr->mb_frames_received, tr->mb_fps,
                tr->mb_frames_culled,
                m.npairs, m.n_tight, (long long)(cfg.tight_ns / 1000),
                m.mean_abs_ns / 1000.0, (long long)(phase / 1000));

        /*
         * Feed every pair into the run-level reservoir.  The reservoir keeps
         * the best `aggregate_capacity` of them and displaces its own worst,
         * so what survives is the best of the whole run rather than the best
         * of any single trial.  This is the part that matters when the two
         * cameras run at slightly different rates: each trial sweeps through
         * alignment once, and each sweep contributes a different burst of
         * tight pairs.
         */
        {
            void *abuf = malloc(frame_bytes);
            void *bbuf = malloc(frame_bytes);
            uint32_t added = 0;
            if (abuf && bbuf) {
                for (size_t i = 0; i < m.npairs; i++) {
                    size_t ai = ma_idx[m.pairs[i].ai];
                    size_t bi = mb_idx[m.pairs[i].bi];
                    aligned_frame_meta am, bm;
                    if (aligned_fstore_meta(fs_ma, ai, &am) != ALIGNED_OK ||
                        aligned_fstore_meta(fs_mb, bi, &bm) != ALIGNED_OK) {
                        continue;
                    }
                    /* Cheap rejection before paying for two slab reads. */
                    int64_t d = m.pairs[i].delta_ns < 0
                              ? -m.pairs[i].delta_ns : m.pairs[i].delta_ns;
                    if (d >= aligned_aggregate_worst(agg)) {
                        continue;
                    }
                    if (aligned_fstore_read(fs_ma, ai, abuf, frame_bytes) != ALIGNED_OK ||
                        aligned_fstore_read(fs_mb, bi, bbuf, frame_bytes) != ALIGNED_OK) {
                        continue;
                    }
                    int accepted = 0;
                    aligned_aggregate_add(agg, trial, &am, abuf, &bm, bbuf,
                                          mb_raw_sorted[m.pairs[i].bi],
                                          m.pairs[i].delta_ns, &accepted);
                    added += (uint32_t)accepted;
                }
            }
            free(abuf);
            free(bbuf);

            agg_tight = aligned_aggregate_tight_count(agg, cfg.tight_ns);

            logf_if(cfg.verbose,
                    "  aggregate: +%u kept, %zu held, %u within %lld us\n",
                    added, aligned_aggregate_count(agg), agg_tight,
                    (long long)(cfg.tight_ns / 1000));
        }

        if (m.n_tight > best_tight) {
            best_tight = m.n_tight;
            out->best_trial = trial;
        }

        if (!cfg.keep_all_trials) {
            /* The pairs worth keeping are already in the aggregate. */
            aligned_run_writer_drop_trial(writer, trial);
        }

        /*
         * Aim the next trial.  Two free-running sensors cannot be told to
         * change phase, but restarting a capture session re-seeds it, so
         * shifting the commanded start by the residual we just measured is a
         * guided search rather than a servo.  When the two cameras also
         * disagree on rate this cannot converge at all -- the phase is moving
         * on its own -- which is why the aggregate, not the nudge, is what
         * actually accumulates good pairs.
         */
        nudge -= phase;
        if (nudge > period / 2) {
            nudge -= period;
        } else if (nudge < -period / 2) {
            nudge += period;
        }

        aligned_match_result_free(&m);
        free(ma_ts); free(ma_idx); free(mb_ts); free(mb_idx); free(mb_raw_sorted);

        if (cfg.target_tight_pairs && agg_tight >= cfg.target_tight_pairs) {
            reached_target = 1;
        }

trial_cleanup:
        free(raws.raw);
        raws.raw = NULL;
        raws.n = raws.cap = 0;
        free(ma_ts_live);
        free(rxbuf);
        aligned_fstore_close(fs_ma);
        aligned_fstore_close(fs_mb);
        out->trials_run = trial + 1;
        if (rc != ALIGNED_OK) {
            goto done;
        }
        if (reached_target) {
            out->stop_reason = ALIGNED_STOP_TARGET_REACHED;
            break;
        }
    }

done:
    out->clock = model;
    out->elapsed_ns = aligned_now() - run_started;
    if (rc != ALIGNED_OK) {
        out->stop_reason = ALIGNED_STOP_ERROR;
    }
    aligned_proto_write(t, ALIGNED_MSG_BYE, NULL, 0, CTRL_TIMEOUT_MS);

    /*
     * Report the aggregate, not any single trial: it is what the caller
     * consumes and it is the answer to "how many near-simultaneous pairs did
     * this run collect".
     */
    aligned_aggregate_finish(agg, cfg.match_eps_ns, cfg.tight_ns);
    out->pairs       = (uint32_t)aligned_aggregate_count(agg);
    out->pairs_tight = aligned_aggregate_tight_count(agg, cfg.tight_ns);
    aligned_aggregate_stats(agg, &out->mean_abs_ns, &out->max_abs_ns);
    aligned_aggregate_close(agg);

    if (out->trials_run > 0) {
        write_run_summary(out->run_dir, &cfg, out);
    }
    free(bag.v);
    aligned_run_writer_close(writer);
    return rc;
}

/* -------------------------------------------------------------- follower */

int aligned_follower_run(aligned_transport *t, aligned_source *local,
                         const aligned_follower_cfg *cfg_in)
{
    if (!t || !local) {
        return ALIGNED_ERR_INVAL;
    }
    aligned_follower_cfg cfg;
    if (cfg_in) {
        cfg = *cfg_in;
    } else {
        aligned_follower_cfg_default(&cfg);
    }
    aligned_source_set_bias(local, cfg.capture_bias_ns);

    uint32_t w, h, fmt;
    double fps;
    int rc = aligned_source_info(local, &w, &h, &fmt, &fps);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    size_t frame_bytes = aligned_format_frame_bytes(fmt, w, h);
    if (frame_bytes == 0) {
        return ALIGNED_ERR_UNSUPPORTED;
    }

    unsigned char hello[20];
    aligned_put_u32(hello, w);
    aligned_put_u32(hello + 4, h);
    aligned_put_u32(hello + 8, fmt);
    aligned_put_f64(hello + 12, fps);
    rc = aligned_proto_write(t, ALIGNED_MSG_HELLO, hello, sizeof(hello), CTRL_TIMEOUT_MS);
    if (rc != ALIGNED_OK) {
        return rc;
    }

    void *buf = malloc(frame_bytes);
    unsigned char *txmeta = malloc(ALIGNED_META_WIRE);
    if (!buf || !txmeta) {
        free(buf);
        free(txmeta);
        return ALIGNED_ERR_NOMEM;
    }

    for (;;) {
        aligned_msg_hdr hdr;
        rc = aligned_proto_read_hdr(t, &hdr, HELLO_TIMEOUT_MS);
        if (rc != ALIGNED_OK) {
            break;
        }

        if (hdr.type == ALIGNED_MSG_BYE) {
            rc = ALIGNED_OK;
            break;
        }

        if (hdr.type == ALIGNED_MSG_HELLO_ACK) {
            unsigned char ack[4];
            if (hdr.len != sizeof(ack)) {
                rc = ALIGNED_ERR_PROTO;
                break;
            }
            rc = aligned_proto_read_body(t, ack, hdr.len, CTRL_TIMEOUT_MS);
            if (rc != ALIGNED_OK) {
                break;
            }
            if (aligned_get_u32(ack) != 0) {
                logf_if(cfg.verbose,
                        "conductor rejected our geometry (%ux%u %s); nothing to do\n",
                        w, h, aligned_format_name(fmt));
                rc = ALIGNED_ERR_UNSUPPORTED;
                break;
            }
            logf_if(cfg.verbose, "handshake accepted: %ux%u %s @ %.2f fps\n",
                    w, h, aligned_format_name(fmt), fps);
            continue;
        }

        if (hdr.type == ALIGNED_MSG_PING) {
            unsigned char p[12];
            if (hdr.len != sizeof(p)) {
                rc = ALIGNED_ERR_PROTO;
                break;
            }
            rc = aligned_proto_read_body(t, p, hdr.len, CTRL_TIMEOUT_MS);
            /* t2 immediately after the message is fully in hand. */
            aligned_ns t2 = aligned_now();
            if (rc != ALIGNED_OK) {
                break;
            }
            unsigned char reply[28];
            memcpy(reply, p, 4);              /* echo the probe id */
            memcpy(reply + 4, p + 4, 8);      /* echo t1 */
            aligned_put_i64(reply + 12, t2);
            aligned_put_i64(reply + 20, aligned_now());
            rc = aligned_proto_write(t, ALIGNED_MSG_PONG, reply, sizeof(reply),
                                     CTRL_TIMEOUT_MS);
            if (rc != ALIGNED_OK) {
                break;
            }
            continue;
        }

        if (hdr.type == ALIGNED_MSG_ARM) {
            unsigned char a[28];
            if (hdr.len != sizeof(a)) {
                rc = ALIGNED_ERR_PROTO;
                break;
            }
            rc = aligned_proto_read_body(t, a, hdr.len, CTRL_TIMEOUT_MS);
            if (rc != ALIGNED_OK) {
                break;
            }
            uint32_t   trial    = aligned_get_u32(a);
            uint32_t   frames   = aligned_get_u32(a + 4);
            aligned_ns start_at = aligned_get_i64(a + 8);
            uint32_t   budget   = aligned_get_u32(a + 24);
            aligned_ns deadline = aligned_now() + (aligned_ns)budget * ALIGNED_MS;

            logf_if(cfg.verbose, "trial %u: %u frames, starting in %lld ms\n",
                    trial, frames, (long long)((start_at - aligned_now()) / ALIGNED_MS));

            rc = aligned_source_start(local, start_at);
            if (rc != ALIGNED_OK) {
                break;
            }

            uint32_t sent = 0;
            int saw_bye = 0;
            while (sent < frames) {
                if (aligned_now() > deadline) {
                    rc = ALIGNED_ERR_TIMEOUT;
                    break;
                }
                /*
                 * Peek for a STOP without blocking.  This is the only control
                 * traffic that can legitimately arrive mid-trial; clock probes
                 * are deliberately confined to the gaps between trials so this
                 * loop stays a straight line.
                 */
                if (aligned_transport_readable(t, 0) == ALIGNED_OK) {
                    aligned_msg_hdr ih;
                    rc = aligned_proto_read_hdr(t, &ih, CTRL_TIMEOUT_MS);
                    if (rc != ALIGNED_OK) {
                        break;
                    }
                    rc = aligned_proto_skip_body(t, ih.len, CTRL_TIMEOUT_MS);
                    if (rc != ALIGNED_OK) {
                        break;
                    }
                    if (ih.type == ALIGNED_MSG_BYE) {
                        saw_bye = 1;
                        break;
                    }
                    if (ih.type == ALIGNED_MSG_STOP) {
                        break;
                    }
                }

                aligned_frame_meta meta;
                rc = aligned_source_next(local, &meta, buf, frame_bytes, 1000);
                if (rc == ALIGNED_ERR_TIMEOUT) {
                    rc = ALIGNED_OK;
                    continue;
                }
                if (rc != ALIGNED_OK) {
                    break;
                }
                if (meta.capture_ts < start_at) {
                    continue;
                }

                aligned_meta_encode(txmeta, &meta);
                rc = aligned_proto_write2(t, ALIGNED_MSG_FRAME,
                                          txmeta, ALIGNED_META_WIRE,
                                          buf, meta.bytes, FRAME_TIMEOUT_MS);
                if (rc != ALIGNED_OK) {
                    break;
                }
                sent++;
            }

            aligned_source_stop(local);
            if (rc != ALIGNED_OK) {
                break;
            }
            if (saw_bye) {
                /*
                 * The conductor gave up mid-trial.  Reporting a trial it is no
                 * longer listening for would just leave us blocked on a
                 * connection that is about to close.
                 */
                logf_if(cfg.verbose, "trial %u: conductor said goodbye\n", trial);
                break;
            }

            unsigned char te[8];
            aligned_put_u32(te, trial);
            aligned_put_u32(te + 4, sent);
            rc = aligned_proto_write(t, ALIGNED_MSG_TRIAL_END, te, sizeof(te),
                                     CTRL_TIMEOUT_MS);
            if (rc != ALIGNED_OK) {
                break;
            }
            logf_if(cfg.verbose, "trial %u: sent %u frames\n", trial, sent);
            continue;
        }

        /* Anything else: drain it and carry on rather than desynchronising. */
        rc = aligned_proto_skip_body(t, hdr.len, CTRL_TIMEOUT_MS);
        if (rc != ALIGNED_OK) {
            break;
        }
    }

    free(buf);
    free(txmeta);
    return rc;
}

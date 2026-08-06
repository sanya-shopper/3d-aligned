#include <stdlib.h>
#include <string.h>

#include "aligned/source.h"
#include "proto.h"   /* big-endian helpers, reused for the synthetic stamp */

struct aligned_source {
    const aligned_source_vtbl *vtbl;
    void                      *ctx;
    aligned_ns                 bias;
};

aligned_source *aligned_source_new(const aligned_source_vtbl *vtbl, void *ctx)
{
    if (!vtbl) {
        return NULL;
    }
    aligned_source *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->vtbl = vtbl;
    s->ctx  = ctx;
    return s;
}

void aligned_source_free(aligned_source *s)
{
    if (!s) {
        return;
    }
    if (s->vtbl->destroy) {
        s->vtbl->destroy(s->ctx);
    }
    free(s);
}

int aligned_source_start(aligned_source *s, aligned_ns start_at)
{
    return s ? s->vtbl->start(s->ctx, start_at) : ALIGNED_ERR_INVAL;
}

int aligned_source_stop(aligned_source *s)
{
    return s ? s->vtbl->stop(s->ctx) : ALIGNED_ERR_INVAL;
}

int aligned_source_next(aligned_source *s, aligned_frame_meta *meta, void *buf,
                        size_t cap, int timeout_ms)
{
    if (!s || !meta) {
        return ALIGNED_ERR_INVAL;
    }
    int rc = s->vtbl->next(s->ctx, meta, buf, cap, timeout_ms);
    if (rc == ALIGNED_OK) {
        /*
         * The calibration bias is applied here, once, so no backend has to
         * remember to do it and every backend gets it identically.
         */
        meta->capture_ts -= s->bias;
    }
    return rc;
}

int aligned_source_info(aligned_source *s, uint32_t *w, uint32_t *h,
                        uint32_t *format, double *fps)
{
    return s ? s->vtbl->info(s->ctx, w, h, format, fps) : ALIGNED_ERR_INVAL;
}

void aligned_source_set_bias(aligned_source *s, aligned_ns bias_ns)
{
    if (s) {
        s->bias = bias_ns;
    }
}

aligned_ns aligned_source_bias(const aligned_source *s)
{
    return s ? s->bias : 0;
}

/* ------------------------------------------------------ synthetic source */

#define SYNTH_MAGIC 0x53594E46U  /* "SYNF" */
#define SYNTH_STAMP 20           /* magic(4) + seq(8) + ts(8) */

void aligned_synth_cfg_default(aligned_synth_cfg *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->width     = 640;
    cfg->height    = 480;
    cfg->format    = ALIGNED_FMT_NV12;
    cfg->fps       = 30.0;
    cfg->jitter_ns = 200000;      /* 0.2 ms; a plausible timestamp noise floor */
    cfg->latency_ns = 8 * ALIGNED_MS;
    cfg->seed      = 1;
    cfg->realtime  = 1;
}

typedef struct {
    aligned_synth_cfg cfg;
    int        running;
    aligned_ns base;      /* nominal instant of frame 0 */
    aligned_ns period;
    uint64_t   k;         /* next frame index to consider */
    uint64_t   seq;       /* frames actually delivered */
    size_t     frame_bytes;
} synth;

/* splitmix64: cheap, decent, and stateless per index -- so a frame's jitter
 * and drop decision do not depend on how many frames came before it. */
static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static int synth_start(void *vctx, aligned_ns start_at)
{
    synth *s = vctx;
    aligned_ns now = aligned_now();
    aligned_ns base = start_at > 0 ? start_at : now;
    if (base < now) {
        base = now;   /* never claim frames from before we were told to start */
    }
    s->base    = base + s->cfg.phase_ns;
    s->k       = 0;
    s->seq     = 0;
    s->running = 1;
    return ALIGNED_OK;
}

static int synth_stop(void *vctx)
{
    ((synth *)vctx)->running = 0;
    return ALIGNED_OK;
}

/* Nominal instant of frame k, including the modelled sensor clock skew. */
static aligned_ns synth_frame_time(const synth *s, uint64_t k)
{
    double dt = (double)s->period * (double)k * (1.0 + s->cfg.clock_skew);
    return s->base + (aligned_ns)dt;
}

static int synth_next(void *vctx, aligned_frame_meta *meta, void *buf,
                      size_t cap, int timeout_ms)
{
    synth *s = vctx;
    if (!s->running) {
        return ALIGNED_ERR_STATE;
    }
    if (buf && cap < s->frame_bytes) {
        return ALIGNED_ERR_INVAL;
    }

    aligned_ns now = aligned_now();
    aligned_ns give_up = (timeout_ms < 0)
        ? (aligned_ns)INT64_MAX
        : now + (aligned_ns)timeout_ms * ALIGNED_MS;

    for (;;) {
        uint64_t k = s->k;
        aligned_ns t_true  = synth_frame_time(s, k);
        aligned_ns t_ready = t_true + s->cfg.latency_ns;

        uint64_t r = splitmix64(s->cfg.seed ^ (k * 0x2545F4914F6CDD1DULL));

        /* Dropped frames still consume their slot in the sensor's cadence. */
        if (s->cfg.drop_rate > 0.0) {
            double u = (double)(r >> 11) / 9007199254740992.0;  /* [0,1) */
            if (u < s->cfg.drop_rate) {
                s->k++;
                if (s->cfg.realtime && t_ready > give_up) {
                    return ALIGNED_ERR_TIMEOUT;
                }
                continue;
            }
        }

        if (s->cfg.realtime) {
            if (t_ready > give_up) {
                return ALIGNED_ERR_TIMEOUT;   /* do not consume the frame */
            }
            aligned_sleep_until(t_ready);
        }

        aligned_ns jitter = 0;
        if (s->cfg.jitter_ns > 0) {
            uint64_t r2 = splitmix64(r);
            jitter = (aligned_ns)(r2 % (uint64_t)(2 * s->cfg.jitter_ns + 1))
                   - s->cfg.jitter_ns;
        }

        meta->seq        = s->seq;
        meta->capture_ts = t_true + jitter;
        meta->arrival_ts = s->cfg.realtime ? aligned_now() : t_ready;
        meta->width      = s->cfg.width;
        meta->height     = s->cfg.height;
        meta->format     = s->cfg.format;
        meta->bytes      = (uint32_t)s->frame_bytes;

        if (buf) {
            /*
             * Bulk fill is a per-frame byte so a mismatched or stale buffer is
             * obvious, and the first 20 bytes carry the identity of the frame
             * so a test can prove the pixels it read belong to the metadata
             * they were paired under.
             */
            unsigned char *p = buf;
            memset(p, (int)(s->seq & 0xFFu), s->frame_bytes);
            aligned_put_u32(p, SYNTH_MAGIC);
            aligned_put_u64(p + 4, meta->seq);
            aligned_put_i64(p + 12, meta->capture_ts);
        }

        s->k++;
        s->seq++;
        return ALIGNED_OK;
    }
}

static int synth_info(void *vctx, uint32_t *w, uint32_t *h, uint32_t *format,
                      double *fps)
{
    synth *s = vctx;
    if (w)      *w = s->cfg.width;
    if (h)      *h = s->cfg.height;
    if (format) *format = s->cfg.format;
    if (fps)    *fps = s->cfg.fps;
    return ALIGNED_OK;
}

static void synth_destroy(void *vctx)
{
    free(vctx);
}

static const aligned_source_vtbl synth_vtbl = {
    synth_start, synth_stop, synth_next, synth_info, synth_destroy
};

int aligned_synth_source_new(const aligned_synth_cfg *cfg, aligned_source **out)
{
    if (!cfg || !out || cfg->fps <= 0.0) {
        return ALIGNED_ERR_INVAL;
    }
    size_t fb = aligned_format_frame_bytes(cfg->format, cfg->width, cfg->height);
    if (fb == 0 || fb < SYNTH_STAMP) {
        return ALIGNED_ERR_UNSUPPORTED;
    }

    synth *s = calloc(1, sizeof(*s));
    if (!s) {
        return ALIGNED_ERR_NOMEM;
    }
    s->cfg         = *cfg;
    s->period      = (aligned_ns)((double)ALIGNED_S / cfg->fps);
    s->frame_bytes = fb;

    aligned_source *src = aligned_source_new(&synth_vtbl, s);
    if (!src) {
        free(s);
        return ALIGNED_ERR_NOMEM;
    }
    *out = src;
    return ALIGNED_OK;
}

int aligned_synth_decode_frame(const void *data, size_t n, uint64_t *seq_out,
                               aligned_ns *ts_out)
{
    if (!data || n < SYNTH_STAMP) {
        return ALIGNED_ERR_INVAL;
    }
    const unsigned char *p = data;
    if (aligned_get_u32(p) != SYNTH_MAGIC) {
        return ALIGNED_ERR_PROTO;
    }
    if (seq_out) {
        *seq_out = aligned_get_u64(p + 4);
    }
    if (ts_out) {
        *ts_out = aligned_get_i64(p + 12);
    }
    return ALIGNED_OK;
}

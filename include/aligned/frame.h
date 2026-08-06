/*
 * Frame description.  The library never interprets pixel data -- a frame is
 * an opaque byte range plus metadata.  Formats are enumerated only so that
 * fixed-size layouts can be preallocated on disk and so the two hosts can
 * agree they are capturing the same thing.
 */
#ifndef ALIGNED_FRAME_H
#define ALIGNED_FRAME_H

#include "aligned/aligned.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    ALIGNED_FMT_NV12  = 1,  /* 4:2:0 biplanar, 8-bit; w*h + w*h/2 bytes */
    ALIGNED_FMT_GRAY8 = 2,  /* w*h bytes */
    ALIGNED_FMT_BGRA  = 3,  /* w*h*4 bytes */
    ALIGNED_FMT_JPEG  = 4   /* variable size; not slab-storable */
};

/* Bytes in one frame, or 0 if the format is variable-size. */
size_t      aligned_format_frame_bytes(uint32_t format, uint32_t w, uint32_t h);
const char *aligned_format_name(uint32_t format);
int         aligned_format_from_name(const char *name, uint32_t *out);

/*
 * capture_ts is the estimate that matters: when the photons landed, on the
 * capturing host's monotonic clock.  arrival_ts is when the process actually
 * got the buffer; the difference is pipeline latency, kept only for
 * diagnostics.  Pairing never uses arrival_ts -- that is the whole point.
 */
typedef struct {
    uint64_t   seq;
    aligned_ns capture_ts;
    aligned_ns arrival_ts;
    uint32_t   width;
    uint32_t   height;
    uint32_t   format;
    uint32_t   bytes;
} aligned_frame_meta;

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_FRAME_H */

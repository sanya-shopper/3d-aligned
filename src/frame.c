#include <string.h>

#include "aligned/frame.h"

size_t aligned_format_frame_bytes(uint32_t format, uint32_t w, uint32_t h)
{
    size_t n = (size_t)w * (size_t)h;
    switch (format) {
    case ALIGNED_FMT_NV12:
        /* Chroma is subsampled 2x2, so odd dimensions have no valid layout. */
        if ((w & 1u) || (h & 1u)) {
            return 0;
        }
        return n + n / 2;
    case ALIGNED_FMT_GRAY8: return n;
    case ALIGNED_FMT_BGRA:  return n * 4;
    case ALIGNED_FMT_JPEG:  return 0;   /* variable */
    default:                return 0;
    }
}

const char *aligned_format_name(uint32_t format)
{
    switch (format) {
    case ALIGNED_FMT_NV12:  return "nv12";
    case ALIGNED_FMT_GRAY8: return "gray8";
    case ALIGNED_FMT_BGRA:  return "bgra";
    case ALIGNED_FMT_JPEG:  return "jpeg";
    default:                return "unknown";
    }
}

int aligned_format_from_name(const char *name, uint32_t *out)
{
    static const struct {
        const char *name;
        uint32_t    fmt;
    } table[] = {
        { "nv12",  ALIGNED_FMT_NV12  },
        { "gray8", ALIGNED_FMT_GRAY8 },
        { "bgra",  ALIGNED_FMT_BGRA  },
        { "jpeg",  ALIGNED_FMT_JPEG  },
    };
    if (!name || !out) {
        return ALIGNED_ERR_INVAL;
    }
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strcmp(name, table[i].name) == 0) {
            *out = table[i].fmt;
            return ALIGNED_OK;
        }
    }
    return ALIGNED_ERR_NOTFOUND;
}

#include <string.h>

#include "proto.h"

void aligned_put_u16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

void aligned_put_u32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

void aligned_put_u64(unsigned char *p, uint64_t v)
{
    aligned_put_u32(p, (uint32_t)(v >> 32));
    aligned_put_u32(p + 4, (uint32_t)v);
}

void aligned_put_i64(unsigned char *p, int64_t v)
{
    aligned_put_u64(p, (uint64_t)v);
}

void aligned_put_f64(unsigned char *p, double v)
{
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    aligned_put_u64(p, bits);
}

uint16_t aligned_get_u16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | (uint16_t)p[1]);
}

uint32_t aligned_get_u32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8  | (uint32_t)p[3];
}

uint64_t aligned_get_u64(const unsigned char *p)
{
    return (uint64_t)aligned_get_u32(p) << 32 | (uint64_t)aligned_get_u32(p + 4);
}

int64_t aligned_get_i64(const unsigned char *p)
{
    return (int64_t)aligned_get_u64(p);
}

double aligned_get_f64(const unsigned char *p)
{
    uint64_t bits = aligned_get_u64(p);
    double v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

void aligned_meta_encode(unsigned char *p, const aligned_frame_meta *m)
{
    aligned_put_u64(p +  0, m->seq);
    aligned_put_i64(p +  8, m->capture_ts);
    aligned_put_i64(p + 16, m->arrival_ts);
    aligned_put_u32(p + 24, m->width);
    aligned_put_u32(p + 28, m->height);
    aligned_put_u32(p + 32, m->format);
    aligned_put_u32(p + 36, m->bytes);
}

void aligned_meta_decode(aligned_frame_meta *m, const unsigned char *p)
{
    m->seq        = aligned_get_u64(p +  0);
    m->capture_ts = aligned_get_i64(p +  8);
    m->arrival_ts = aligned_get_i64(p + 16);
    m->width      = aligned_get_u32(p + 24);
    m->height     = aligned_get_u32(p + 28);
    m->format     = aligned_get_u32(p + 32);
    m->bytes      = aligned_get_u32(p + 36);
}

static void hdr_encode(unsigned char *p, uint16_t type, uint32_t len)
{
    aligned_put_u32(p, ALIGNED_PROTO_MAGIC);
    aligned_put_u16(p + 4, ALIGNED_PROTO_VERSION);
    aligned_put_u16(p + 6, type);
    aligned_put_u32(p + 8, len);
}

int aligned_proto_write(aligned_transport *t, uint16_t type,
                        const void *payload, uint32_t len, int timeout_ms)
{
    return aligned_proto_write2(t, type, payload, len, NULL, 0, timeout_ms);
}

int aligned_proto_write2(aligned_transport *t, uint16_t type,
                         const void *head, uint32_t head_len,
                         const void *body, uint32_t body_len, int timeout_ms)
{
    if (!t) {
        return ALIGNED_ERR_INVAL;
    }
    if (head_len > ALIGNED_PROTO_MAX_PAYLOAD - body_len) {
        return ALIGNED_ERR_INVAL;
    }

    /*
     * Header and the small head part go out together: splitting them would
     * put a bare 12-byte packet on the wire ahead of every message, and with
     * Nagle disabled that is a real extra round of syscall and interrupt.
     */
    unsigned char stage[ALIGNED_PROTO_HDR + 256];
    uint32_t total = head_len + body_len;
    hdr_encode(stage, type, total);

    if (head_len <= sizeof(stage) - ALIGNED_PROTO_HDR) {
        if (head_len && head) {
            memcpy(stage + ALIGNED_PROTO_HDR, head, head_len);
        }
        int rc = aligned_transport_send(t, stage, ALIGNED_PROTO_HDR + head_len, timeout_ms);
        if (rc != ALIGNED_OK) {
            return rc;
        }
    } else {
        int rc = aligned_transport_send(t, stage, ALIGNED_PROTO_HDR, timeout_ms);
        if (rc != ALIGNED_OK) {
            return rc;
        }
        rc = aligned_transport_send(t, head, head_len, timeout_ms);
        if (rc != ALIGNED_OK) {
            return rc;
        }
    }

    if (body_len && body) {
        return aligned_transport_send(t, body, body_len, timeout_ms);
    }
    return ALIGNED_OK;
}

int aligned_proto_read_hdr(aligned_transport *t, aligned_msg_hdr *hdr, int timeout_ms)
{
    if (!t || !hdr) {
        return ALIGNED_ERR_INVAL;
    }
    unsigned char buf[ALIGNED_PROTO_HDR];
    int rc = aligned_transport_recv(t, buf, sizeof(buf), timeout_ms);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    if (aligned_get_u32(buf) != ALIGNED_PROTO_MAGIC) {
        return ALIGNED_ERR_PROTO;
    }
    if (aligned_get_u16(buf + 4) != ALIGNED_PROTO_VERSION) {
        return ALIGNED_ERR_PROTO;
    }
    hdr->type = aligned_get_u16(buf + 6);
    hdr->len  = aligned_get_u32(buf + 8);
    if (hdr->len > ALIGNED_PROTO_MAX_PAYLOAD) {
        return ALIGNED_ERR_PROTO;
    }
    return ALIGNED_OK;
}

int aligned_proto_read_body(aligned_transport *t, void *buf, uint32_t len, int timeout_ms)
{
    if (len == 0) {
        return ALIGNED_OK;
    }
    return aligned_transport_recv(t, buf, len, timeout_ms);
}

int aligned_proto_skip_body(aligned_transport *t, uint32_t len, int timeout_ms)
{
    unsigned char scratch[4096];
    while (len > 0) {
        uint32_t chunk = len < sizeof(scratch) ? len : (uint32_t)sizeof(scratch);
        int rc = aligned_transport_recv(t, scratch, chunk, timeout_ms);
        if (rc != ALIGNED_OK) {
            return rc;
        }
        len -= chunk;
    }
    return ALIGNED_OK;
}

const char *aligned_msg_name(uint16_t type)
{
    switch (type) {
    case ALIGNED_MSG_HELLO:     return "HELLO";
    case ALIGNED_MSG_HELLO_ACK: return "HELLO_ACK";
    case ALIGNED_MSG_PING:      return "PING";
    case ALIGNED_MSG_PONG:      return "PONG";
    case ALIGNED_MSG_ARM:       return "ARM";
    case ALIGNED_MSG_FRAME:     return "FRAME";
    case ALIGNED_MSG_TRIAL_END: return "TRIAL_END";
    case ALIGNED_MSG_STOP:      return "STOP";
    case ALIGNED_MSG_BYE:       return "BYE";
    default:                    return "?";
    }
}

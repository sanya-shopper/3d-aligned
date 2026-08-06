/*
 * Wire protocol between BA and BB.  Internal to the library.
 *
 * Every message is a 12-byte header followed by a payload:
 *
 *     magic   u32  'ALGN'
 *     version u16
 *     type    u16
 *     length  u32   payload bytes
 *
 * Everything is big-endian, including the IEEE-754 doubles, so a capture on
 * one architecture stays readable on another.  The magic is checked on every
 * message, not just at connect: if the stream ever desynchronises we want a
 * loud protocol error rather than a frame's worth of pixels interpreted as a
 * message header.
 */
#ifndef ALIGNED_PROTO_H
#define ALIGNED_PROTO_H

#include "aligned/frame.h"
#include "aligned/transport.h"

#define ALIGNED_PROTO_MAGIC   0x414C474EU  /* "ALGN" */
#define ALIGNED_PROTO_VERSION 1
#define ALIGNED_PROTO_HDR     12
#define ALIGNED_META_WIRE     40

enum {
    ALIGNED_MSG_HELLO     = 1,  /* MB -> MA: what I can capture */
    ALIGNED_MSG_HELLO_ACK = 2,  /* MA -> MB: accepted, or not */
    ALIGNED_MSG_PING      = 3,  /* MA -> MB */
    ALIGNED_MSG_PONG      = 4,  /* MB -> MA */
    ALIGNED_MSG_ARM       = 5,  /* MA -> MB: capture N frames starting at T */
    ALIGNED_MSG_FRAME     = 6,  /* MB -> MA: metadata + pixels */
    ALIGNED_MSG_TRIAL_END = 7,  /* MB -> MA: that was all of them */
    ALIGNED_MSG_STOP      = 8,  /* MA -> MB: stop early */
    ALIGNED_MSG_BYE       = 9   /* MA -> MB: we are done */
};

typedef struct {
    uint16_t type;
    uint32_t len;
} aligned_msg_hdr;

/* ---- scalar encoding ---------------------------------------------------- */

void     aligned_put_u16(unsigned char *p, uint16_t v);
void     aligned_put_u32(unsigned char *p, uint32_t v);
void     aligned_put_u64(unsigned char *p, uint64_t v);
void     aligned_put_i64(unsigned char *p, int64_t v);
void     aligned_put_f64(unsigned char *p, double v);
uint16_t aligned_get_u16(const unsigned char *p);
uint32_t aligned_get_u32(const unsigned char *p);
uint64_t aligned_get_u64(const unsigned char *p);
int64_t  aligned_get_i64(const unsigned char *p);
double   aligned_get_f64(const unsigned char *p);

void aligned_meta_encode(unsigned char *p, const aligned_frame_meta *m);
void aligned_meta_decode(aligned_frame_meta *m, const unsigned char *p);

/* Refuse absurd payload lengths rather than trying to allocate them. */
#define ALIGNED_PROTO_MAX_PAYLOAD ((uint32_t)64 * 1024 * 1024)

/* ---- framing ------------------------------------------------------------ */

int aligned_proto_write(aligned_transport *t, uint16_t type,
                        const void *payload, uint32_t len, int timeout_ms);
/* Two-part write, so a frame's pixels never need copying into a staging buffer. */
int aligned_proto_write2(aligned_transport *t, uint16_t type,
                         const void *head, uint32_t head_len,
                         const void *body, uint32_t body_len, int timeout_ms);
int aligned_proto_read_hdr(aligned_transport *t, aligned_msg_hdr *hdr, int timeout_ms);
int aligned_proto_read_body(aligned_transport *t, void *buf, uint32_t len, int timeout_ms);
/* Read and discard a payload we do not understand or no longer want. */
int aligned_proto_skip_body(aligned_transport *t, uint32_t len, int timeout_ms);

const char *aligned_msg_name(uint16_t type);

#endif /* ALIGNED_PROTO_H */

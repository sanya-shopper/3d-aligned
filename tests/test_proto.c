/*
 * Wire encoding and the transport it rides on.  Encoding is fixed big-endian
 * on purpose, so these tests assert exact bytes rather than just round trips:
 * a round trip would pass even if the layout silently changed.
 */
#include <string.h>

#include "harness.h"
#include "proto.h"

static void test_scalar_layout(void)
{
    unsigned char b[8];

    aligned_put_u16(b, 0x1234);
    CHECK_EQ_I(b[0], 0x12);
    CHECK_EQ_I(b[1], 0x34);
    CHECK_EQ_I(aligned_get_u16(b), 0x1234);

    aligned_put_u32(b, 0xDEADBEEFU);
    CHECK_EQ_I(b[0], 0xDE);
    CHECK_EQ_I(b[3], 0xEF);
    CHECK_EQ_I(aligned_get_u32(b), 0xDEADBEEFU);

    aligned_put_u64(b, 0x0123456789ABCDEFULL);
    CHECK_EQ_I(b[0], 0x01);
    CHECK_EQ_I(b[7], 0xEF);
    CHECK(aligned_get_u64(b) == 0x0123456789ABCDEFULL);
}

static void test_signed_and_double(void)
{
    unsigned char b[8];

    /* Negative timestamps are legal: a clock offset can be either way. */
    int64_t vals[] = { 0, -1, 1, INT64_MIN, INT64_MAX, -1234567890123LL };
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
        aligned_put_i64(b, vals[i]);
        CHECK(aligned_get_i64(b) == vals[i]);
    }

    double dv[] = { 0.0, 30.0, -0.5, 29.97, 1e-9, 1e9 };
    for (size_t i = 0; i < sizeof(dv) / sizeof(dv[0]); i++) {
        aligned_put_f64(b, dv[i]);
        CHECK(aligned_get_f64(b) == dv[i]);
    }
}

static void test_meta_round_trip(void)
{
    aligned_frame_meta m, got;
    memset(&m, 0, sizeof(m));
    m.seq = 0xFFFFFFFFFFULL;
    m.capture_ts = -998877665544LL;
    m.arrival_ts = 123456789LL;
    m.width = 640;
    m.height = 480;
    m.format = ALIGNED_FMT_NV12;
    m.bytes = 460800;

    unsigned char buf[ALIGNED_META_WIRE];
    aligned_meta_encode(buf, &m);
    memset(&got, 0, sizeof(got));
    aligned_meta_decode(&got, buf);

    CHECK(got.seq == m.seq);
    CHECK(got.capture_ts == m.capture_ts);
    CHECK(got.arrival_ts == m.arrival_ts);
    CHECK_EQ_I(got.width, m.width);
    CHECK_EQ_I(got.height, m.height);
    CHECK_EQ_I(got.format, m.format);
    CHECK_EQ_I(got.bytes, m.bytes);
}

static void test_framing_over_pipe(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    unsigned char payload[16];
    for (int i = 0; i < 16; i++) {
        payload[i] = (unsigned char)(i * 7);
    }
    CHECK_OK(aligned_proto_write(a, ALIGNED_MSG_ARM, payload, sizeof(payload), 1000));

    aligned_msg_hdr hdr;
    CHECK_OK(aligned_proto_read_hdr(b, &hdr, 1000));
    CHECK_EQ_I(hdr.type, ALIGNED_MSG_ARM);
    CHECK_EQ_I(hdr.len, 16);

    unsigned char got[16];
    CHECK_OK(aligned_proto_read_body(b, got, hdr.len, 1000));
    CHECK_EQ_I(memcmp(got, payload, sizeof(got)), 0);

    aligned_transport_free(a);
    aligned_transport_free(b);
}

/* The two-part write is what carries frames; the reader must not see a seam. */
static void test_two_part_write(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    aligned_frame_meta m;
    memset(&m, 0, sizeof(m));
    m.seq = 42;
    m.capture_ts = 5555;
    m.width = 4; m.height = 4; m.format = ALIGNED_FMT_GRAY8; m.bytes = 16;

    unsigned char head[ALIGNED_META_WIRE];
    unsigned char body[16];
    memset(body, 0x5A, sizeof(body));
    aligned_meta_encode(head, &m);

    CHECK_OK(aligned_proto_write2(a, ALIGNED_MSG_FRAME, head, sizeof(head),
                                  body, sizeof(body), 1000));

    aligned_msg_hdr hdr;
    CHECK_OK(aligned_proto_read_hdr(b, &hdr, 1000));
    CHECK_EQ_I(hdr.type, ALIGNED_MSG_FRAME);
    CHECK_EQ_I(hdr.len, ALIGNED_META_WIRE + 16);

    unsigned char ghead[ALIGNED_META_WIRE], gbody[16];
    CHECK_OK(aligned_proto_read_body(b, ghead, ALIGNED_META_WIRE, 1000));
    CHECK_OK(aligned_proto_read_body(b, gbody, 16, 1000));

    aligned_frame_meta got;
    aligned_meta_decode(&got, ghead);
    CHECK_EQ_I(got.seq, 42);
    CHECK_EQ_I(got.bytes, 16);
    CHECK_EQ_I(memcmp(gbody, body, sizeof(gbody)), 0);

    aligned_transport_free(a);
    aligned_transport_free(b);
}

/*
 * A desynchronised stream must fail loudly.  Without the per-message magic
 * check, a frame's pixel data read as a header would produce a plausible
 * length and quietly consume megabytes of the next message.
 */
static void test_bad_magic_rejected(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    unsigned char junk[ALIGNED_PROTO_HDR];
    memset(junk, 0xAB, sizeof(junk));
    CHECK_OK(aligned_transport_send(a, junk, sizeof(junk), 1000));

    aligned_msg_hdr hdr;
    CHECK_EQ_I(aligned_proto_read_hdr(b, &hdr, 1000), ALIGNED_ERR_PROTO);

    aligned_transport_free(a);
    aligned_transport_free(b);
}

static void test_bad_version_rejected(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    unsigned char h[ALIGNED_PROTO_HDR];
    aligned_put_u32(h, ALIGNED_PROTO_MAGIC);
    aligned_put_u16(h + 4, ALIGNED_PROTO_VERSION + 1);
    aligned_put_u16(h + 6, ALIGNED_MSG_PING);
    aligned_put_u32(h + 8, 0);
    CHECK_OK(aligned_transport_send(a, h, sizeof(h), 1000));

    aligned_msg_hdr hdr;
    CHECK_EQ_I(aligned_proto_read_hdr(b, &hdr, 1000), ALIGNED_ERR_PROTO);

    aligned_transport_free(a);
    aligned_transport_free(b);
}

static void test_absurd_length_rejected(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    unsigned char h[ALIGNED_PROTO_HDR];
    aligned_put_u32(h, ALIGNED_PROTO_MAGIC);
    aligned_put_u16(h + 4, ALIGNED_PROTO_VERSION);
    aligned_put_u16(h + 6, ALIGNED_MSG_FRAME);
    aligned_put_u32(h + 8, 0xFFFFFFFFU);
    CHECK_OK(aligned_transport_send(a, h, sizeof(h), 1000));

    aligned_msg_hdr hdr;
    /* Refused outright rather than attempting a 4 GB allocation. */
    CHECK_EQ_I(aligned_proto_read_hdr(b, &hdr, 1000), ALIGNED_ERR_PROTO);

    aligned_transport_free(a);
    aligned_transport_free(b);
}

static void test_skip_body(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    /*
     * Bigger than skip's 4096-byte scratch so the chunking loop runs more
     * than once, but small enough to fit a socketpair's 8 KB buffer -- this
     * test has no concurrent reader, so anything larger would deadlock on
     * the write rather than testing anything.
     */
    static unsigned char big[6000];
    memset(big, 0x33, sizeof(big));
    CHECK_OK(aligned_proto_write(a, ALIGNED_MSG_FRAME, big, sizeof(big), 2000));
    CHECK_OK(aligned_proto_write(a, ALIGNED_MSG_BYE, NULL, 0, 1000));

    aligned_msg_hdr hdr;
    CHECK_OK(aligned_proto_read_hdr(b, &hdr, 1000));
    CHECK_EQ_I(hdr.len, sizeof(big));
    CHECK_OK(aligned_proto_skip_body(b, hdr.len, 2000));

    /* The stream must be exactly where the next message starts. */
    CHECK_OK(aligned_proto_read_hdr(b, &hdr, 1000));
    CHECK_EQ_I(hdr.type, ALIGNED_MSG_BYE);
    CHECK_EQ_I(hdr.len, 0);

    aligned_transport_free(a);
    aligned_transport_free(b);
}

static void test_transport_timeout_and_close(void)
{
    aligned_transport *a = NULL, *b = NULL;
    CHECK_OK(aligned_pipe_pair(&a, &b));

    unsigned char c;
    CHECK_EQ_I(aligned_transport_recv(b, &c, 1, 30), ALIGNED_ERR_TIMEOUT);
    CHECK_EQ_I(aligned_transport_readable(b, 10), ALIGNED_ERR_TIMEOUT);
    /*
     * A zero timeout must mean "check now", not "never ready".  The follower
     * peeks for a STOP this way between frames, so if this degenerated into
     * an unconditional timeout the peek would silently never fire.
     */
    CHECK_EQ_I(aligned_transport_readable(b, 0), ALIGNED_ERR_TIMEOUT);

    CHECK_OK(aligned_transport_send(a, "x", 1, 1000));
    CHECK_OK(aligned_transport_readable(b, 0));
    CHECK_OK(aligned_transport_readable(b, 1000));
    CHECK_OK(aligned_transport_recv(b, &c, 1, 1000));
    CHECK_EQ_I(c, 'x');

    /* A hung-up peer must be reported as CLOSED, not as a timeout. */
    aligned_transport_close(a);
    CHECK_EQ_I(aligned_transport_recv(b, &c, 1, 1000), ALIGNED_ERR_CLOSED);

    aligned_transport_free(a);
    aligned_transport_free(b);
}

static void test_message_names(void)
{
    /* Every declared type needs a name; "?" in a log is a wasted diagnostic. */
    for (uint16_t t = ALIGNED_MSG_HELLO; t <= ALIGNED_MSG_BYE; t++) {
        CHECK(strcmp(aligned_msg_name(t), "?") != 0);
    }
    CHECK_EQ_I(strcmp(aligned_msg_name(9999), "?"), 0);
}

int main(void)
{
    test_scalar_layout();
    test_signed_and_double();
    test_meta_round_trip();
    test_framing_over_pipe();
    test_two_part_write();
    test_bad_magic_rejected();
    test_bad_version_rejected();
    test_absurd_length_rejected();
    test_skip_body();
    test_transport_timeout_and_close();
    test_message_names();
    TEST_MAIN_END();
}

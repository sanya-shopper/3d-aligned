/*
 * Byte-stream transport between the two hosts.
 *
 * The session code only ever sees this vtable, so the physical link is a
 * swappable detail.  Two backends ship: TCP (what actually runs over the
 * Thunderbolt/USB4 bridge that a USB-C cable between two Macs provides) and a
 * socketpair, used by tests to exercise the protocol without a network.
 *
 * A raw-USB backend would slot in here unchanged, but note that it needs a
 * host-to-host bridge cable: two Macs joined by an ordinary USB-C cable are
 * both USB hosts and cannot enumerate each other.
 */
#ifndef ALIGNED_TRANSPORT_H
#define ALIGNED_TRANSPORT_H

#include "aligned/aligned.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct aligned_transport aligned_transport;

typedef struct {
    /* Write exactly n bytes, or fail.  Must be safe to call from one thread
     * at a time; the library never writes concurrently. */
    int (*send_all)(void *ctx, const void *buf, size_t n, int timeout_ms);
    /* Read exactly n bytes, or fail with TIMEOUT/CLOSED. */
    int (*recv_all)(void *ctx, void *buf, size_t n, int timeout_ms);
    /* Non-destructive check: is at least one byte readable within timeout? */
    int (*poll_readable)(void *ctx, int timeout_ms);
    int (*close)(void *ctx);
    void (*destroy)(void *ctx);
    const char *(*name)(void *ctx);
} aligned_transport_vtbl;

aligned_transport *aligned_transport_new(const aligned_transport_vtbl *vtbl, void *ctx);
void               aligned_transport_free(aligned_transport *t);

int         aligned_transport_send(aligned_transport *t, const void *buf, size_t n, int timeout_ms);
int         aligned_transport_recv(aligned_transport *t, void *buf, size_t n, int timeout_ms);
int         aligned_transport_readable(aligned_transport *t, int timeout_ms);
int         aligned_transport_close(aligned_transport *t);
const char *aligned_transport_name(aligned_transport *t);

/* --------------------------------------------------------------- backends */

/*
 * Listen on host:port.  host may be NULL for "all interfaces".  Returns a
 * listening descriptor the caller passes to aligned_tcp_accept and then
 * closes with aligned_tcp_close_listener.
 */
int aligned_tcp_listen(const char *host, uint16_t port, int *listen_fd_out);
int aligned_tcp_accept(int listen_fd, int timeout_ms, aligned_transport **out);
void aligned_tcp_close_listener(int listen_fd);
/* Port actually bound; useful when listening on port 0. */
int aligned_tcp_listener_port(int listen_fd, uint16_t *port_out);
int aligned_tcp_connect(const char *host, uint16_t port, int timeout_ms,
                        aligned_transport **out);

/* Bound socket pair; used by tests. Both ends must be freed. */
int aligned_pipe_pair(aligned_transport **a, aligned_transport **b);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_TRANSPORT_H */

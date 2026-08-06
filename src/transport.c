#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "aligned/transport.h"

struct aligned_transport {
    const aligned_transport_vtbl *vtbl;
    void                         *ctx;
};

aligned_transport *aligned_transport_new(const aligned_transport_vtbl *vtbl, void *ctx)
{
    if (!vtbl) {
        return NULL;
    }
    aligned_transport *t = calloc(1, sizeof(*t));
    if (!t) {
        return NULL;
    }
    t->vtbl = vtbl;
    t->ctx  = ctx;
    return t;
}

void aligned_transport_free(aligned_transport *t)
{
    if (!t) {
        return;
    }
    if (t->vtbl->destroy) {
        t->vtbl->destroy(t->ctx);
    }
    free(t);
}

int aligned_transport_send(aligned_transport *t, const void *buf, size_t n, int timeout_ms)
{
    if (!t) {
        return ALIGNED_ERR_INVAL;
    }
    if (n == 0) {
        return ALIGNED_OK;
    }
    return t->vtbl->send_all(t->ctx, buf, n, timeout_ms);
}

int aligned_transport_recv(aligned_transport *t, void *buf, size_t n, int timeout_ms)
{
    if (!t) {
        return ALIGNED_ERR_INVAL;
    }
    if (n == 0) {
        return ALIGNED_OK;
    }
    return t->vtbl->recv_all(t->ctx, buf, n, timeout_ms);
}

int aligned_transport_readable(aligned_transport *t, int timeout_ms)
{
    if (!t) {
        return ALIGNED_ERR_INVAL;
    }
    return t->vtbl->poll_readable(t->ctx, timeout_ms);
}

int aligned_transport_close(aligned_transport *t)
{
    if (!t) {
        return ALIGNED_ERR_INVAL;
    }
    return t->vtbl->close ? t->vtbl->close(t->ctx) : ALIGNED_OK;
}

const char *aligned_transport_name(aligned_transport *t)
{
    if (!t || !t->vtbl->name) {
        return "?";
    }
    return t->vtbl->name(t->ctx);
}

/* ------------------------------------------------------ fd-backed backend */

typedef struct {
    int  fd;
    char label[96];
} fdctx;

static int fd_set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return ALIGNED_ERR_IO;
    }
    return ALIGNED_OK;
}

/*
 * Wait for `events`, honouring an overall deadline rather than restarting the
 * timeout on every EINTR -- otherwise a signal-happy process could keep a
 * "1 second" wait alive indefinitely.
 */
static int fd_wait(int fd, short events, int timeout_ms)
{
    aligned_ns deadline = (timeout_ms < 0)
        ? 0
        : aligned_now() + (aligned_ns)timeout_ms * ALIGNED_MS;

    for (;;) {
        int wait_ms = -1;
        if (timeout_ms >= 0) {
            aligned_ns remain = deadline - aligned_now();
            if (remain <= 0) {
                /*
                 * An expired (or zero) budget still gets one non-blocking
                 * poll.  Returning TIMEOUT without looking would make
                 * timeout_ms == 0 mean "never ready", which is not a poll at
                 * all -- and that is exactly how the follower peeks for a
                 * STOP between frames.
                 */
                wait_ms = 0;
            } else {
                wait_ms = (int)(remain / ALIGNED_MS);
                if (wait_ms == 0) {
                    wait_ms = 1;
                }
            }
        }
        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = events;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, wait_ms);
        if (rc > 0) {
            if (pfd.revents & (POLLERR | POLLNVAL)) {
                return ALIGNED_ERR_IO;
            }
            if ((pfd.revents & POLLHUP) && !(pfd.revents & events)) {
                return ALIGNED_ERR_CLOSED;
            }
            return ALIGNED_OK;
        }
        if (rc == 0) {
            if (timeout_ms >= 0 && aligned_now() >= deadline) {
                return ALIGNED_ERR_TIMEOUT;
            }
            continue;
        }
        if (errno != EINTR) {
            return ALIGNED_ERR_IO;
        }
    }
}

static int fd_send_all(void *vctx, const void *buf, size_t n, int timeout_ms)
{
    fdctx *c = vctx;
    if (c->fd < 0) {
        return ALIGNED_ERR_CLOSED;
    }
    const unsigned char *p = buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(c->fd, p + sent, n - sent);
        if (w > 0) {
            sent += (size_t)w;
            continue;
        }
        if (w == 0) {
            return ALIGNED_ERR_CLOSED;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int rc = fd_wait(c->fd, POLLOUT, timeout_ms);
            if (rc != ALIGNED_OK) {
                return rc;
            }
            continue;
        }
        if (errno == EPIPE || errno == ECONNRESET) {
            return ALIGNED_ERR_CLOSED;
        }
        return ALIGNED_ERR_IO;
    }
    return ALIGNED_OK;
}

static int fd_recv_all(void *vctx, void *buf, size_t n, int timeout_ms)
{
    fdctx *c = vctx;
    if (c->fd < 0) {
        return ALIGNED_ERR_CLOSED;
    }
    unsigned char *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(c->fd, p + got, n - got);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        if (r == 0) {
            return ALIGNED_ERR_CLOSED;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int rc = fd_wait(c->fd, POLLIN, timeout_ms);
            if (rc != ALIGNED_OK) {
                return rc;
            }
            continue;
        }
        if (errno == ECONNRESET) {
            return ALIGNED_ERR_CLOSED;
        }
        return ALIGNED_ERR_IO;
    }
    return ALIGNED_OK;
}

static int fd_poll_readable(void *vctx, int timeout_ms)
{
    fdctx *c = vctx;
    if (c->fd < 0) {
        return ALIGNED_ERR_CLOSED;
    }
    return fd_wait(c->fd, POLLIN, timeout_ms);
}

static int fd_close(void *vctx)
{
    fdctx *c = vctx;
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    return ALIGNED_OK;
}

static void fd_destroy(void *vctx)
{
    fd_close(vctx);
    free(vctx);
}

static const char *fd_name(void *vctx)
{
    return ((fdctx *)vctx)->label;
}

static const aligned_transport_vtbl fd_vtbl = {
    fd_send_all, fd_recv_all, fd_poll_readable, fd_close, fd_destroy, fd_name
};

static int fd_transport_new(int fd, const char *label, aligned_transport **out)
{
    fdctx *c = calloc(1, sizeof(*c));
    if (!c) {
        close(fd);
        return ALIGNED_ERR_NOMEM;
    }
    c->fd = fd;
    snprintf(c->label, sizeof(c->label), "%s", label ? label : "fd");
    if (fd_set_nonblock(fd) != ALIGNED_OK) {
        close(fd);
        free(c);
        return ALIGNED_ERR_IO;
    }
    aligned_transport *t = aligned_transport_new(&fd_vtbl, c);
    if (!t) {
        close(fd);
        free(c);
        return ALIGNED_ERR_NOMEM;
    }
    *out = t;
    return ALIGNED_OK;
}

/* --------------------------------------------------------------- TCP ---- */

/*
 * Nagle has to go.  Control messages here are tiny and latency-critical --
 * a clock probe delayed by coalescing is a clock probe that measures the
 * coalescing, not the link.
 */
static void tcp_tune(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    /* Frames are ~450 KB each; give the kernel room so a hiccup in the
     * reader does not immediately stall the sender. */
    int buf = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
}

int aligned_tcp_listen(const char *host, uint16_t port, int *listen_fd_out)
{
    if (!listen_fd_out) {
        return ALIGNED_ERR_INVAL;
    }
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_PASSIVE;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        return ALIGNED_ERR_IO;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 4) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        return ALIGNED_ERR_IO;
    }
    *listen_fd_out = fd;
    return ALIGNED_OK;
}

int aligned_tcp_listener_port(int listen_fd, uint16_t *port_out)
{
    if (listen_fd < 0 || !port_out) {
        return ALIGNED_ERR_INVAL;
    }
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getsockname(listen_fd, (struct sockaddr *)&ss, &len) != 0) {
        return ALIGNED_ERR_IO;
    }
    if (ss.ss_family == AF_INET) {
        *port_out = ntohs(((struct sockaddr_in *)&ss)->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        *port_out = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    } else {
        return ALIGNED_ERR_UNSUPPORTED;
    }
    return ALIGNED_OK;
}

int aligned_tcp_accept(int listen_fd, int timeout_ms, aligned_transport **out)
{
    if (listen_fd < 0 || !out) {
        return ALIGNED_ERR_INVAL;
    }
    int rc = fd_wait(listen_fd, POLLIN, timeout_ms);
    if (rc != ALIGNED_OK) {
        return rc;
    }

    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    int fd;
    do {
        fd = accept(listen_fd, (struct sockaddr *)&ss, &len);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return ALIGNED_ERR_IO;
    }
    tcp_tune(fd);

    char hbuf[NI_MAXHOST] = "?", label[96];
    getnameinfo((struct sockaddr *)&ss, len, hbuf, sizeof(hbuf), NULL, 0,
                NI_NUMERICHOST);
    snprintf(label, sizeof(label), "tcp:%s", hbuf);
    return fd_transport_new(fd, label, out);
}

void aligned_tcp_close_listener(int listen_fd)
{
    if (listen_fd >= 0) {
        close(listen_fd);
    }
}

int aligned_tcp_connect(const char *host, uint16_t port, int timeout_ms,
                        aligned_transport **out)
{
    if (!host || !out) {
        return ALIGNED_ERR_INVAL;
    }
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        return ALIGNED_ERR_IO;
    }

    int last = ALIGNED_ERR_IO;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (fd_set_nonblock(fd) != ALIGNED_OK) {
            close(fd);
            continue;
        }
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            rc = fd_wait(fd, POLLOUT, timeout_ms);
            if (rc == ALIGNED_OK) {
                int err = 0;
                socklen_t elen = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
                    rc = (err == ETIMEDOUT) ? ALIGNED_ERR_TIMEOUT : ALIGNED_ERR_IO;
                }
            }
            last = rc;
            if (rc != ALIGNED_OK) {
                close(fd);
                continue;
            }
        } else if (rc != 0) {
            close(fd);
            last = ALIGNED_ERR_IO;
            continue;
        }

        tcp_tune(fd);
        char label[96];
        snprintf(label, sizeof(label), "tcp:%s:%u", host, (unsigned)port);
        freeaddrinfo(res);
        return fd_transport_new(fd, label, out);
    }
    freeaddrinfo(res);
    return last;
}

/* ---------------------------------------------------------- socket pair - */

int aligned_pipe_pair(aligned_transport **a, aligned_transport **b)
{
    if (!a || !b) {
        return ALIGNED_ERR_INVAL;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return ALIGNED_ERR_IO;
    }
    int rc = fd_transport_new(sv[0], "pipe:a", a);
    if (rc != ALIGNED_OK) {
        close(sv[1]);
        return rc;
    }
    rc = fd_transport_new(sv[1], "pipe:b", b);
    if (rc != ALIGNED_OK) {
        aligned_transport_free(*a);
        *a = NULL;
        return rc;
    }
    return ALIGNED_OK;
}

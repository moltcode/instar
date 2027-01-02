#define _DARWIN_C_SOURCE
#define _GNU_SOURCE
#include "rt_net_internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int socket_address(const char *host, int port, struct sockaddr_storage *out, socklen_t *size) {
    struct sockaddr_in v4 = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET, host, &v4.sin_addr) == 1) {
        memcpy(out, &v4, sizeof(v4));
        *size = sizeof(v4);
        return 0;
    }
    struct sockaddr_in6 v6 = {.sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET6, host, &v6.sin6_addr) == 1) {
        memcpy(out, &v6, sizeof(v6));
        *size = sizeof(v6);
        return 0;
    }
    return EINVAL;
}

static V socket_address_value(struct sockaddr_storage *addr, socklen_t len) {
    char host[NI_MAXHOST], service[NI_MAXSERV];
    if (getnameinfo((struct sockaddr *)addr, len, host, sizeof(host), service,
                    sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV) != 0) return VUNIT;
    V fields[2] = {vs(host), vi(strtol(service, NULL, 10))};
    return lm_tuple(2, fields);
}

static int64_t socket_slot(int fd) {
    char err[128];
    int64_t handle = net_alloc_slot(fd, false, false, 0, err, sizeof(err));
    if (handle < 0) close(fd);
    return handle;
}

typedef struct {
    int64_t left, right;
} UnixPair;

static void socket_pair_cleanup(void *ud) {
    UnixPair *pair = ud;
    net_close_handle(pair->left);
    net_close_handle(pair->right);
    free(pair);
}

V instar_unix_stream_pair(int n, V *args) {
    (void)n; (void)args;
    UnixPair *pair = calloc(1, sizeof(*pair));
    if (!pair) return rt_err(vi(ENOMEM));
    rt_hold(socket_pair_cleanup, pair);
    int fd[2];
#ifdef __linux__
    int type = SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK;
#else
    int type = SOCK_STREAM;
#endif
    if (socketpair(AF_UNIX, type, 0, fd) < 0) {
        int error = errno;
        rt_release();
        return rt_err(vi(error));
    }
    for (int i = 0; i < 2; i++) {
#ifndef __linux__
        if (fcntl(fd[i], F_SETFD, FD_CLOEXEC) < 0) {
            int error = errno;
            close(fd[0]);
            close(fd[1]);
            rt_release();
            return rt_err(vi(error));
        }
#endif
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)setsockopt(fd[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    }
    pair->left = socket_slot(fd[0]);
    pair->right = socket_slot(fd[1]);
    V result = pair->left > 0 && pair->right > 0
        ? rt_ok(lm_tuple(2, (V[]){vi(pair->left), vi(pair->right)}))
        : rt_err(vi(ENFILE));
    if (is_tag(result, "Ok")) pair->left = pair->right = 0;
    rt_release();
    return result;
}

typedef struct {
    char host[256];
    char port[16];
    int error;
    int64_t handle;
} UdpBind;

static void udp_bind_cleanup(void *ud) {
    UdpBind *job = ud;
    net_close_handle(job->handle);
    free(job);
}

static void udp_bind_worker(void *ud) {
    UdpBind *job = ud;
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM, .ai_flags = AI_PASSIVE};
    struct addrinfo *addresses = NULL;
    int result = getaddrinfo(job->host, job->port, &hints, &addresses);
    if (result != 0) {
        job->error = result == EAI_SYSTEM ? errno : EADDRNOTAVAIL;
        return;
    }
    for (struct addrinfo *addr = addresses; addr; addr = addr->ai_next) {
        int fd = net_socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
        if (fd < 0) { job->error = errno; continue; }
        if (bind(fd, addr->ai_addr, addr->ai_addrlen) == 0) {
            job->handle = socket_slot(fd);
            job->error = ENFILE;
            break;
        }
        job->error = errno;
        close(fd);
    }
    freeaddrinfo(addresses);
}

V instar_udp_bind(int n, V *args) {
    (void)n;
    int64_t port = args[1].i;
    if (!rt_c_string(args[0]) || size(args[0]) >= 256 || port < 0 || port > UINT16_MAX)
        return rt_err(vi(EINVAL));
    UdpBind *job = calloc(1, sizeof(*job));
    if (!job) return rt_err(vi(ENOMEM));
    memcpy(job->host, str(args[0]), (size_t)size(args[0]));
    snprintf(job->port, sizeof(job->port), "%d", (int)port);
    if (!rt_dirty_submit_owned(udp_bind_worker, udp_bind_cleanup, job)) return rt_err(vi(EAGAIN));
    V result = job->handle > 0 ? rt_ok(vi(job->handle)) : rt_err(vi(job->error));
    job->handle = 0;
    rt_release();
    return result;
}

V instar_socket_local_addr(int n, V *args) {
    (void)n;
    RtNetSlot *slot = net_acquire(args[0].i);
    if (!slot) return rt_err(vi(EBADF));
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    int error = getsockname(slot->fd, (struct sockaddr *)&addr, &len) < 0 ? errno : 0;
    net_release(slot);
    if (error) return rt_err(vi(error));
    V result = socket_address_value(&addr, len);
    return result.kind == V_UNIT ? rt_err(vi(EINVAL)) : rt_ok(result);
}

V instar_socket_config(int n, V *args) {
    (void)n;
    RtNetSlot *slot = net_acquire(args[0].i);
    if (!slot) return rt_err(vi(EBADF));
    if (args[1].i == 0) slot->socket_nonblocking = args[2].i != 0;
    else if (args[1].i == 1) slot->socket_read_ms = args[2].i;
    else slot->socket_write_ms = args[2].i;
    net_release(slot);
    return rt_ok(VUNIT);
}

V instar_socket_shutdown(int n, V *args) {
    (void)n;
    const int modes[] = {SHUT_RD, SHUT_WR, SHUT_RDWR};
    if (args[1].i < 0 || args[1].i > 2) return rt_err(vi(EINVAL));
    RtNetSlot *slot = net_acquire(args[0].i);
    if (!slot) return rt_err(vi(EBADF));
    int error = shutdown(slot->fd, modes[args[1].i]) < 0 ? errno : 0;
    net_release(slot);
    return error ? rt_err(vi(error)) : rt_ok(VUNIT);
}

typedef struct {
    RtNetOp op;
    struct sockaddr_storage address;
    socklen_t address_size;
    ssize_t length;
    int error;
    uint8_t data[];
} SocketIO;

static void socket_io_cleanup(void *ud) {
    SocketIO *io = ud;
    net_op_release(&io->op);
    free(io);
}

static SocketIO *socket_io_new(int64_t handle, size_t length, int *error) {
    SocketIO *io = calloc(1, sizeof(*io) + length);
    if (!io) { *error = ENOMEM; return NULL; }
    io->op.slot = net_acquire(handle);
    if (!io->op.slot) {
        *error = EBADF;
        free(io);
        return NULL;
    }
    rt_hold(socket_io_cleanup, io);
    return io;
}

static ssize_t socket_io_attempt(SocketIO *io, RtNetDirection direction, size_t length, bool datagram) {
    int fd = io->op.slot->fd;
    if (direction == RT_NET_READ) {
        io->address_size = sizeof(io->address);
        return datagram ? recvfrom(fd, io->data, length, 0,
                                   (struct sockaddr *)&io->address, &io->address_size)
                        : recv(fd, io->data, length, 0);
    }
#ifdef MSG_NOSIGNAL
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0;
#endif
    return datagram ? sendto(fd, io->data, length, flags,
                             (struct sockaddr *)&io->address, io->address_size)
                    : send(fd, io->data, length, flags);
}

static void socket_io_run(SocketIO *io, RtNetDirection direction, size_t length, bool datagram) {
    RtNetSlot *slot = io->op.slot;
    bool nonblocking = slot->socket_nonblocking;
    int64_t timeout = direction == RT_NET_READ ? slot->socket_read_ms : slot->socket_write_ms;
    int64_t deadline = net_make_deadline(nonblocking ? 0 : timeout > 0 ? timeout : -1);
    int ready = rt_netpoll_lock(&io->op, direction, deadline);
    while (ready > 0) {
        io->length = socket_io_attempt(io, direction, length, datagram);
        if (io->length >= 0) return;
        int error = errno;
        if (error == EINTR) continue;
        if (nonblocking || (error != EAGAIN && error != EWOULDBLOCK)) {
            io->error = error;
            return;
        }
        ready = rt_netpoll_wait(slot, direction, deadline);
    }
    io->error = ready < 0 ? EBADF : nonblocking ? EAGAIN : ETIMEDOUT;
}

static V socket_read(int64_t handle, int64_t limit, bool datagram) {
    if (limit < 0 || limit > RT_NET_MAX_FRAME_BYTES) return rt_err(vi(EINVAL));
    int error = 0;
    SocketIO *io = socket_io_new(handle, (size_t)limit, &error);
    if (!io) return rt_err(vi(error));
    socket_io_run(io, RT_NET_READ, (size_t)limit, datagram);
    V result;
    if (io->error) result = rt_err(vi(io->error));
    else if (datagram) {
        V roots[2] = {socket_address_value(&io->address, io->address_size), VUNIT};
        LmFrame frame = {lm_top, roots, 2};
        lm_top = &frame;
        if (roots[0].kind == V_UNIT) result = lm_return(&frame, rt_err(vi(EINVAL)));
        else {
            roots[1] = v_bytes(io->data, (size_t)io->length);
            result = lm_return(&frame, rt_ok(lm_tuple(2, roots)));
        }
    } else result = rt_ok(v_bytes(io->data, (size_t)io->length));
    rt_release();
    return result;
}

V instar_socket_write(int n, V *args) {
    (void)n;
    bool datagram = args[2].i != 0;
    size_t length = (size_t)size(args[1]);
    if (length > RT_NET_MAX_FRAME_BYTES) return rt_err(vi(EINVAL));
    int error = 0;
    SocketIO *io = socket_io_new(args[0].i, length, &error);
    if (!io) return rt_err(vi(error));
    if (length) memcpy(io->data, str(args[1]), length);
    if (datagram) {
        int64_t port = args[4].i;
        io->error = !rt_c_string(args[3]) || port < 0 || port > UINT16_MAX ? EINVAL
            : socket_address(str(args[3]), (int)port, &io->address, &io->address_size);
    }
    if (!io->error) socket_io_run(io, RT_NET_WRITE, length, datagram);
    V result = io->error ? rt_err(vi(io->error)) : rt_ok(vi(io->length));
    rt_release();
    return result;
}

V instar_socket_recv_from(int n, V *args) {
    (void)n;
    return socket_read(args[0].i, args[1].i, true);
}

V instar_socket_read(int n, V *args) {
    (void)n;
    return socket_read(args[0].i, args[1].i, false);
}

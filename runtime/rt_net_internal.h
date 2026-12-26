#ifndef INSTAR_RT_NET_INTERNAL_H
#define INSTAR_RT_NET_INTERNAL_H

#include "rt_internal.h"
#include "rt_net_buffer.h"
#include <sys/types.h>

// What HTTP and WebSocket reads may still do. After a message that was refused or cut off, the next
// byte is inside it. Parsing on from there would let its sender write requests or frames of its own.
typedef enum { RT_NET_READ_OPEN, RT_NET_READ_CLOSED, RT_NET_READ_FAILED } RtNetReadState;
#define RT_NET_ERR_READ_FAILED "an earlier message on this connection was invalid or cut off"

typedef struct RtNetSlot {
    bool in_use;
    bool closing;
    bool is_listener;
    bool is_client_ws;
    uint32_t gen;
    int active_ops;
    int fd;
    uint16_t local_port;
    int wake_pipe[2]; // only created for listening sockets

    // Optional reader for a private client connection. Shared slots read TCP directly.
    ssize_t (*read_transport)(struct RtNetSlot *, uint8_t *, size_t, int64_t);
    void *read_context;

    // Buffered read leftovers (protected by read_mu)
    uint8_t *rbuf;
    size_t rlen;
    size_t rcap;
    RtNetReadState read_state; // CLOSED after a WebSocket close frame

    bool mus_inited;
    pthread_mutex_t read_mu;
    pthread_mutex_t write_mu;
} RtNetSlot;

int64_t net_alloc_slot(int fd, bool is_listener, bool is_client_ws, uint16_t local_port,
                       char *err, size_t err_cap);
void net_close_handle(int64_t handle); // 0 is no handle
V net_give_handle(int64_t handle);     // Ok(handle). The socket closes if that doesn't fit.
RtNetSlot *net_acquire(int64_t handle);
void net_release(RtNetSlot *s);
int net_poll_fd(RtNetSlot *s, int fd, short events, int64_t deadline_ms);
int64_t net_make_deadline(int64_t timeout_ms);
int net_socket(int domain, int type, int protocol); // close-on-exec
int net_connect_raw(const char *host, int port, int64_t deadline_ms, char *err, size_t err_cap);

// Callers hold the corresponding read or write mutex on shared slots. No call blocks past its deadline.
ssize_t net_rbuf_fill(RtNetSlot *s, int64_t deadline_ms);
void net_rbuf_consume(RtNetSlot *s, size_t n);
// Takes `need` bytes or none, so a read that timed out can be tried again.
int net_read_exact(RtNetSlot *s, uint8_t *dst, size_t need, int64_t deadline_ms,
                   bool allow_eof_at_zero);
bool net_write_all(RtNetSlot *s, const uint8_t *data, size_t len, int64_t deadline_ms);

typedef struct NetWriteJob {
    RtNetSlot *slot;
    uint8_t *data;
    size_t len;
    bool ok;
    char err[256];
} NetWriteJob;

void net_write_cleanup(void *ud);
void net_write_worker(void *ud);
V net_write_buf(int64_t handle, NetBuf *out); // takes the bytes and leaves `out` empty

#endif

#ifndef INSTAR_RT_NET_INTERNAL_H
#define INSTAR_RT_NET_INTERNAL_H

#include "rt_netpoll.h"
#include "rt_net_buffer.h"
#include <sys/types.h>

// What HTTP and WebSocket reads may still do. After a message that was refused or cut off, the next
// byte is inside it. Parsing on from there would let its sender write requests or frames of its own.
typedef enum { RT_NET_READ_OPEN, RT_NET_READ_CLOSED, RT_NET_READ_FAILED, RT_NET_READ_HTTP_BODY } RtNetReadState;
#define RT_NET_ERR_READ_FAILED "an earlier message on this connection was invalid or cut off"

typedef struct {
    bool nonblocking;
    int64_t read_ms;
    int64_t write_ms;
} RtSocketOptions;

typedef struct RtSharedSocketOptions RtSharedSocketOptions;

struct RtNetSlot {
    bool in_use;
    _Atomic bool closing;
    bool is_listener;
    bool is_client_ws;
    uint64_t gen; // zero for a private client transport outside the table
    int active_ops;
    int fd;
    uint16_t local_port;
    uint16_t index;
    RtSocketOptions socket_options;
    RtSharedSocketOptions *socket_shared;
    uint32_t next_free;
    uint64_t poll_cookie;
    unsigned poll_mask;
    RtNetLane lanes[2];
    uint64_t owner;
    RtExitHook *owner_hook;

    // Optional TLS transport (or context for a TLS listener), installed on private or actor-owned sockets.
    ssize_t (*read_transport)(struct RtNetSlot *, uint8_t *, size_t, int64_t);
    bool (*write_transport)(struct RtNetSlot *, const uint8_t *, size_t, int64_t);
    void (*finish_transport)(struct RtNetSlot *);
    void (*free_transport)(void *);
    void *transport;

    // HTTP connection lifecycle, protected by rt_net_mu.
    struct RtNetSlot *http_parent, *http_children, *http_prev, *http_next;
    bool http_active, http_keep, http_head, http10, http_started, http_complete;
    bool http_body_complete;

    // Buffered read leftovers (protected by the read lane)
    uint8_t *rbuf;
    size_t rlen;
    size_t rcap;
    RtNetReadState read_state; // CLOSED after a WebSocket close frame
    int64_t upload_id, upload_deadline;
    size_t upload_left, upload_budget;
    bool upload_chunked, upload_chunk_end;
};

int64_t net_alloc_slot(int fd, bool is_listener, bool is_client_ws, uint16_t local_port,
                       char *err, size_t err_cap);
void net_close_handle(int64_t handle); // 0 is no handle
bool net_claim_handle(int64_t handle);
V net_give_handle(int64_t handle);     // Ok(handle). The socket closes if that doesn't fit.
RtNetSlot *net_acquire(int64_t handle);
void net_release(RtNetSlot *s);
RtSocketOptions net_socket_options(RtNetSlot *s);
void net_set_socket_option(RtNetSlot *s, int option, int64_t value);
bool net_http_attach(int64_t listener, int64_t client);
void net_http_stop(int64_t listener);
bool net_http_pending(int64_t listener, bool abort_clients);
int net_wake_pipe(int fds[2]);
int net_poll_raw(int fd, RtNetDirection direction, int64_t deadline_ms);
void net_op_release(RtNetOp *op);
int64_t net_make_deadline(int64_t timeout_ms);
int net_socket(int domain, int type, int protocol); // close-on-exec
int net_connect_raw(const char *host, int port, int64_t deadline_ms, char *err, size_t err_cap);

// Callers hold the corresponding read or write lane on shared slots. No call blocks past its deadline.
ssize_t net_rbuf_fill(RtNetSlot *s, int64_t deadline_ms);
void net_rbuf_consume(RtNetSlot *s, size_t n);
// Takes `need` bytes or none, so a read that timed out can be tried again.
int net_read_exact(RtNetSlot *s, uint8_t *dst, size_t need, int64_t deadline_ms,
                   bool allow_eof_at_zero);
bool net_write_all(RtNetSlot *s, const uint8_t *data, size_t len, int64_t deadline_ms);

typedef struct NetWriteJob {
    RtNetOp op;
    bool writing;
    uint8_t *data;
    size_t len;
    bool ok;
    char err[256];
} NetWriteJob;

void net_write_cleanup(void *ud);
void net_write_run(NetWriteJob *job);
V net_write_buf(int64_t handle, NetBuf *out); // takes the bytes and leaves `out` empty

#endif

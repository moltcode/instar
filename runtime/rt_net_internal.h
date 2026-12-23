#ifndef INSTAR_RT_NET_INTERNAL_H
#define INSTAR_RT_NET_INTERNAL_H

#include "rt_internal.h"
#include "rt_net_buffer.h"
#include <sys/types.h>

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

    // Buffered read leftovers (protected by read_mu)
    uint8_t *rbuf;
    size_t rlen;
    size_t rcap;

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
int net_connect_raw(const char *host, int port, int64_t timeout_ms, char *err, size_t err_cap);

// Callers hold the corresponding read or write mutex on shared slots.
ssize_t net_rbuf_fill(RtNetSlot *s, int64_t deadline_ms);
void net_rbuf_consume(RtNetSlot *s, size_t n);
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

#ifndef INSTAR_RT_NETPOLL_H
#define INSTAR_RT_NETPOLL_H

#include "rt_internal.h"

typedef struct RtNetSlot RtNetSlot;
typedef struct RtNetWait RtNetWait;

typedef enum { RT_NET_READ, RT_NET_WRITE } RtNetDirection;

typedef struct RtNetLane {
    RtNetWait *io; // TLS read and write operations can wait for the same readiness.
    RtNetWait *head;
    RtNetWait *tail;
    bool busy;
} RtNetLane;

typedef struct RtNetOp {
    RtNetSlot *slot;
    RtNetDirection direction;
    bool locked;
} RtNetOp;

// Readiness and lane acquisition return 1 on success, 0 at the deadline,
// and -1 on close, shutdown or error. Deadlines use monotonic wall time.
int rt_netpoll_wait(RtNetSlot *s, RtNetDirection direction, int64_t deadline);
int rt_netpoll_lock(RtNetOp *op, RtNetDirection direction, int64_t deadline);
void rt_netpoll_unlock(RtNetOp *op);
int64_t rt_netpoll_now_ms(void);

// The socket table and registrations share one lock so close cannot race a
// registration. None of these locked functions yields to the scheduler.
extern pthread_mutex_t rt_net_mu;
RtNetSlot *net_slot_at_locked(uint16_t index);
void rt_netpoll_close_locked(RtNetSlot *s);
void rt_netpoll_stop_locked(void);
bool rt_netpoll_wake_idle_locked(void);
int64_t http_idle_expire_locked(int64_t now);
void rt_netpoll_cleanup(void);

#endif

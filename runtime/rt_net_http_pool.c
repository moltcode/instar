// Idle outbound transports. Active exchanges own their slot exclusively.
#include "rt_net_http_internal.h"
#include <poll.h>
#include <stdlib.h>
#include <stdio.h>
#include <strings.h>
#include <unistd.h>

enum { HTTP_IDLE_SLOTS = 16, HTTP_IDLE_MS = 15000 };

typedef struct HttpIdle {
    RtNetSlot socket;
    char host[256];
    int port;
    bool tls;
    int64_t deadline;
} HttpIdle;

static HttpIdle idle[HTTP_IDLE_SLOTS]; // deadline == 0 denotes a free cell

void http_client_close(RtNetSlot *s) {
    if (s->fd < 0) return;
    close(s->fd);
    free(s->rbuf);
    if (s->free_transport) s->free_transport(s->transport);
    *s = (RtNetSlot){.fd = -1};
}

int64_t http_idle_expire_locked(int64_t now) {
    int64_t next = -1;
    for (size_t i = 0; i < HTTP_IDLE_SLOTS; i++) {
        HttpIdle *entry = &idle[i];
        if (!entry->deadline) continue;
        if (entry->deadline <= now) {
            http_client_close(&entry->socket);
            entry->deadline = 0;
        } else if (next < 0 || entry->deadline < next) next = entry->deadline;
    }
    return next;
}

bool http_idle_take(const char *host, int port, bool tls, RtNetSlot *s) {
    bool found = false;
    pthread_mutex_lock(&rt_net_mu);
    http_idle_expire_locked(rt_netpoll_now_ms());
    for (size_t i = 0; i < HTTP_IDLE_SLOTS; i++) {
        HttpIdle *entry = &idle[i];
        if (!entry->deadline || entry->port != port || entry->tls != tls || strcasecmp(entry->host, host) != 0) continue;
        entry->deadline = 0;
        struct pollfd fd = {.fd = entry->socket.fd, .events = POLLIN};
        if (poll(&fd, 1, 0) == 0) {
            *s = entry->socket;
            entry->socket = (RtNetSlot){.fd = -1};
            found = true;
            break;
        }
        http_client_close(&entry->socket);
    }
    pthread_mutex_unlock(&rt_net_mu);
    return found;
}

void http_idle_put(const char *host, int port, bool tls, RtNetSlot *s) {
    pthread_mutex_lock(&rt_net_mu);
    int64_t now = rt_netpoll_now_ms();
    http_idle_expire_locked(now);
    if (rt_netpoll_wake_idle_locked()) {
        HttpIdle *entry = &idle[0];
        for (size_t i = 1; i < HTTP_IDLE_SLOTS; i++)
            if (idle[i].deadline < entry->deadline) entry = &idle[i];
        if (entry->deadline) http_client_close(&entry->socket);
        free(s->rbuf); // no response bytes or spare HTTP buffer survive in the cache
        s->rbuf = NULL;
        s->rcap = 0;
        *entry = (HttpIdle){.socket = *s, .port = port, .tls = tls, .deadline = now + HTTP_IDLE_MS};
        snprintf(entry->host, sizeof(entry->host), "%s", host);
        *s = (RtNetSlot){.fd = -1};
    }
    pthread_mutex_unlock(&rt_net_mu);
    http_client_close(s);
}

#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_http_internal.h"
#include "rt_net_ws_internal.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void net_random_bytes(uint8_t *out, size_t n) {
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, n);
#else
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < n) {
            ssize_t r = read(fd, out + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    while (got < n) out[got++] = 0;
#endif
}

// ---------------------------------------------------------------------------
// SHA-1 + Base64 for RFC 6455 Sec-WebSocket-Accept
// ---------------------------------------------------------------------------
static uint32_t sha1_rol(uint32_t v, int bits) { return (v << bits) | (v >> (32 - bits)); }

static void net_sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301U, h1 = 0xEFCDAB89U, h2 = 0x98BADCFEU,
             h3 = 0x10325476U, h4 = 0xC3D2E1F0U;
    uint64_t bit_len = (uint64_t)len * 8ULL;
    size_t total = ((len + 9 + 63) / 64) * 64;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    if (!buf) { memset(out, 0, 20); return; }
    if (len > 0) memcpy(buf, data, len);
    buf[len] = 0x80;
    for (int i = 0; i < 8; i++) buf[total - 1 - i] = (uint8_t)((bit_len >> (i * 8)) & 0xFF);

    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            size_t j = off + (size_t)i * 4;
            w[i] = ((uint32_t)buf[j] << 24) | ((uint32_t)buf[j + 1] << 16) |
                   ((uint32_t)buf[j + 2] << 8) | (uint32_t)buf[j + 3];
        }
        for (int i = 16; i < 80; i++) {
            w[i] = sha1_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999U; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1U; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCU; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6U; }
            uint32_t tmp = sha1_rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = sha1_rol(b, 30); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    free(buf);
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        out[i * 4 + 0] = (uint8_t)(hs[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(hs[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(hs[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(hs[i] & 0xFF);
    }
}

static size_t net_b64_encode(const uint8_t *in, size_t len, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | (uint32_t)in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = tbl[(v >> 6) & 63];
        out[o++] = tbl[v & 63];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

static void ws_compute_accept(const char *client_key, char out[32]) {
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    size_t klen = strlen(client_key);
    if (klen > 128) klen = 128;
    char combined[128 + sizeof(guid)];
    memcpy(combined, client_key, klen);
    memcpy(combined + klen, guid, sizeof(guid) - 1);
    uint8_t sha[20];
    net_sha1((const uint8_t *)combined, klen + sizeof(guid) - 1, sha);
    net_b64_encode(sha, 20, out);
}

typedef struct WsConnectJob {
    char host[256];
    int port;
    char *target;
    char *extra_headers;
    bool own_host;
    int64_t timeout_ms;
    int64_t handle;
    bool ok;
    char err[256];
} WsConnectJob;

static void ws_connect_cleanup(void *ud) {
    WsConnectJob *j = (WsConnectJob *)ud;
    if (!j) return;
    free(j->target);
    free(j->extra_headers);
    net_close_handle(j->handle);
    free(j);
}

static void ws_connect_worker(void *ud) {
    WsConnectJob *j = (WsConnectJob *)ud;
    int64_t deadline = net_make_deadline(j->timeout_ms);
    int fd = net_connect_raw(j->host, j->port, j->timeout_ms, j->err, sizeof(j->err));
    if (fd < 0) return;

    uint8_t nonce[16];
    net_random_bytes(nonce, 16);
    char ws_key[32];
    net_b64_encode(nonce, 16, ws_key);
    char expected_accept[32];
    ws_compute_accept(ws_key, expected_accept);

    RtNetSlot tmp_slot;
    memset(&tmp_slot, 0, sizeof(tmp_slot));
    tmp_slot.fd = fd;
    tmp_slot.wake_pipe[0] = tmp_slot.wake_pipe[1] = -1;

    NetBuf req;
    nb_init(&req, RT_NET_MAX_HEADER_BYTES);
    bool ok = nb_puts(&req, "GET ") && nb_puts(&req, j->target) && nb_puts(&req, " HTTP/1.1\r\n") &&
              (j->own_host || http_put_host(&req, j->host, j->port)) &&
              nb_puts(&req, "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ") &&
              nb_puts(&req, ws_key) && nb_puts(&req, "\r\nSec-WebSocket-Version: 13\r\n") &&
              nb_puts(&req, j->extra_headers) && nb_puts(&req, "\r\n");
    if (!ok || !net_write_all(&tmp_slot, req.data, req.len, deadline)) {
        nb_free(&req);
        close(fd);
        snprintf(j->err, sizeof(j->err), "WebSocket handshake write failed");
        return;
    }
    nb_free(&req);

    HttpHead head;
    if (!http_read_response_head(&tmp_slot, deadline, &head, j->err, sizeof(j->err))) {
        free(tmp_slot.rbuf); close(fd);
        return;
    }
    // Quotes inside a header value are escaped, so this text can only be the header itself.
    char accept[80];
    snprintf(accept, sizeof(accept), "\"sec-websocket-accept\":\"%s\"", expected_accept);
    bool accept_ok = head.status == 101 && strstr((const char *)head.headers.data, accept) != NULL;
    nb_free(&head.headers);
    if (!accept_ok) {
        free(tmp_slot.rbuf); close(fd);
        snprintf(j->err, sizeof(j->err), "WebSocket upgrade rejected (status %d)", head.status);
        return;
    }

    int64_t h = net_alloc_slot(fd, false, true, 0, j->err, sizeof(j->err));
    if (h < 0) {
        free(tmp_slot.rbuf); close(fd);
        return;
    }
    // Preserve any leftover bytes already read past \r\n\r\n (e.g. server's initial push!).
    if (tmp_slot.rlen > 0) {
        RtNetSlot *s = net_acquire(h);
        if (s) {
            pthread_mutex_lock(&s->read_mu);
            s->rbuf = tmp_slot.rbuf;
            s->rlen = tmp_slot.rlen;
            s->rcap = tmp_slot.rcap;
            pthread_mutex_unlock(&s->read_mu);
            net_release(s);
            tmp_slot.rbuf = NULL;
        }
    }
    free(tmp_slot.rbuf);
    j->handle = h;
    j->ok = true;
}

V instar_ws_accept(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_STRING) {
        return rt_err(vs("ws::accept expects (handle, sec_websocket_key)"));
    }
    char accept_key[32];
    ws_compute_accept(str(args[1]), accept_key);
    NetBuf resp;
    nb_init(&resp, RT_NET_MAX_HEADER_BYTES);
    bool ok = nb_puts(&resp,
                      "HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: ") &&
              nb_puts(&resp, accept_key) && nb_puts(&resp, "\r\n\r\n");
    if (!ok) { nb_free(&resp); return rt_err(vs("out of memory")); }
    return net_write_buf(args[0].i, &resp);
}

V instar_ws_connect(int n, V *args) {
    if (n < 3 || args[0].kind != V_STRING || args[1].kind != V_MAP || args[2].kind != V_INT) {
        return rt_err(vs("ws::connect expects (url, headers, timeout_ms)"));
    }
    WsConnectJob *job = (WsConnectJob *)calloc(1, sizeof(WsConnectJob));
    if (!job) return rt_err(vs("out of memory"));
    rt_hold(ws_connect_cleanup, job);
    job->timeout_ms = args[2].i;

    if (!parse_url_parts(args[0], "ws://", 80, job->host, &job->port, &job->target,
                         job->err, sizeof(job->err))) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }
    job->extra_headers = headers_map_to_wire(args[1], &job->own_host, job->err, sizeof(job->err));
    if (!job->extra_headers) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }

    if (!rt_dirty_submit_owned(ws_connect_worker, ws_connect_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(vi(job->handle)) : rt_err(vs(job->err));
    job->handle = 0; // the program has it now
    rt_release();
    return res;
}

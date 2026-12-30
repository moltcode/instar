#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_http_internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef struct HttpClientJob {
    char method[16];
    char host[256];
    int port;
    char *target;
    char *extra_headers;
    bool own_host;
    bool tls;
    bool binary, keep_alive;
    int max_redirects;
    char location[8193];
    NetBuf response_body;
    uint8_t *body;
    size_t body_len;
    int64_t deadline;
    char *resp_json;
    size_t resp_json_len;
    bool ok;
    char err[256];
} HttpClientJob;

static void http_client_cleanup(void *ud) {
    HttpClientJob *j = (HttpClientJob *)ud;
    if (!j) return;
    free(j->target);
    free(j->extra_headers);
    free(j->body);
    free(j->resp_json);
    nb_free(&j->response_body);
    free(j);
}

// Retry the same OpenSSL operation after the socket is ready. Even reads can want writes.
static int tls_retry(RtNetSlot *slot, int error, int64_t deadline) {
    if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) return -1;
    int ready = rt_netpoll_wait(slot, error == SSL_ERROR_WANT_READ ? RT_NET_READ : RT_NET_WRITE, deadline);
    return ready == 0 ? -2 : ready;
}

static bool tls_timed_out(int64_t deadline) {
    return deadline >= 0 && rt_netpoll_now_ms() >= deadline;
}

typedef struct TlsTransport {
    SSL *ssl;
    pthread_mutex_t mutex;
} TlsTransport;

typedef enum { TLS_CONNECT, TLS_ACCEPT, TLS_READ, TLS_WRITE, TLS_SHUTDOWN } TlsOperation;

// Keep the OpenSSL call and its error on the same thread and serialize access
// to the SSL object. A socket wait never holds the mutex.
static int tls_call(TlsTransport *tls, TlsOperation op, void *data, int len, int *error) {
#ifdef __linux__
    sigset_t sigpipe, previous, pending;
    sigemptyset(&sigpipe);
    sigaddset(&sigpipe, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &sigpipe, &previous) != 0) {
        *error = SSL_ERROR_SYSCALL;
        return -1;
    }
    bool drain = sigpending(&pending) == 0 && !sigismember(&pending, SIGPIPE);
#endif
    pthread_mutex_lock(&tls->mutex);
    ERR_clear_error();
    int n;
    switch (op) {
        case TLS_CONNECT: n = SSL_connect(tls->ssl); break;
        case TLS_ACCEPT: n = SSL_accept(tls->ssl); break;
        case TLS_READ: n = SSL_read(tls->ssl, data, len); break;
        case TLS_WRITE: n = SSL_write(tls->ssl, data, len); break;
        default: n = SSL_shutdown(tls->ssl); break;
    }
    *error = n > 0 ? SSL_ERROR_NONE : SSL_get_error(tls->ssl, n);
    pthread_mutex_unlock(&tls->mutex);
#ifdef __linux__
    if (drain && sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE)) {
        struct timespec now = {0, 0};
        while (sigtimedwait(&sigpipe, NULL, &now) < 0 && errno == EINTR) {}
    }
    (void)pthread_sigmask(SIG_SETMASK, &previous, NULL);
#endif
    return n;
}

static void tls_free(void *ud) {
    TlsTransport *tls = ud;
    SSL_free(tls->ssl);
    pthread_mutex_destroy(&tls->mutex);
    free(tls);
}

static ssize_t tls_read(RtNetSlot *s, uint8_t *dst, size_t len, int64_t deadline) {
    TlsTransport *tls = s->transport;
    while (!s->closing && !tls_timed_out(deadline)) {
        int error;
        int n = tls_call(tls, TLS_READ, dst, (int)len, &error);
        if (n > 0) return n;
        // A TCP EOF without close_notify cannot delimit an authenticated TLS body.
        if (error == SSL_ERROR_ZERO_RETURN) return 0;
        int retry = tls_retry(s, error, deadline);
        if (retry != 1) return retry;
    }
    return s->closing ? -1 : -2;
}

static bool tls_write(RtNetSlot *s, const uint8_t *src, size_t len, int64_t deadline) {
    TlsTransport *tls = s->transport;
    size_t sent = 0;
    while (sent < len) {
        if (s->closing || tls_timed_out(deadline)) return false;
        size_t left = len - sent;
        int error;
        int n = tls_call(tls, TLS_WRITE, (void *)(src + sent), left > INT_MAX ? INT_MAX : (int)left, &error);
        if (n > 0) sent += (size_t)n;
        else if (tls_retry(s, error, deadline) != 1) return false;
    }
    return true;
}

static TlsTransport *tls_transport_new(SSL_CTX *ctx, int fd) {
    TlsTransport *tls = calloc(1, sizeof(*tls));
    if (!tls) return NULL;
    tls->ssl = SSL_new(ctx);
    if (!tls->ssl || !SSL_set_fd(tls->ssl, fd) || pthread_mutex_init(&tls->mutex, NULL)) {
        SSL_free(tls->ssl);
        free(tls);
        return NULL;
    }
    return tls;
}

static void tls_install(RtNetSlot *slot, TlsTransport *tls) {
    slot->transport = tls;
    slot->read_transport = tls_read;
    slot->write_transport = tls_write;
    slot->free_transport = tls_free;
}

static bool tls_open(RtNetSlot *slot, const char *host, int64_t deadline, char *err, size_t err_cap) {
    ERR_clear_error();
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx || !SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) ||
        !SSL_CTX_set_default_verify_paths(ctx)) {
        snprintf(err, err_cap, "TLS client setup or CA trust store failed");
        SSL_CTX_free(ctx);
        return false;
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION);
    TlsTransport *tls = tls_transport_new(ctx, slot->fd);
    SSL_CTX_free(ctx);
    if (!tls) {
        snprintf(err, err_cap, "TLS socket setup failed");
        return false;
    }
    SSL *ssl = tls->ssl;
    uint8_t address[16];
    bool ip = inet_pton(AF_INET, host, address) == 1 || inet_pton(AF_INET6, host, address) == 1;
    X509_VERIFY_PARAM *verify = SSL_get0_param(ssl);
    X509_VERIFY_PARAM_set_hostflags(verify, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS |
                                           X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
    // SNI names are DNS names. IP literals must match a certificate IP SAN.
    bool host_ok = ip ? X509_VERIFY_PARAM_set1_ip_asc(verify, host) == 1
                      : X509_VERIFY_PARAM_set1_host(verify, host, 0) == 1 &&
                        SSL_set_tlsext_host_name(ssl, host) == 1;
    if (!host_ok) {
        snprintf(err, err_cap, "TLS server name setup failed");
        goto fail;
    }

    while (!tls_timed_out(deadline)) {
        int error;
        if (tls_call(tls, TLS_CONNECT, NULL, 0, &error) == 1) {
            tls_install(slot, tls);
            return true;
        }
        int retry = tls_retry(slot, error, deadline);
        if (retry == 1) continue;
        if (retry == -2) break;
        long verify_error = SSL_get_verify_result(ssl);
        if (verify_error != X509_V_OK) {
            snprintf(err, err_cap, "TLS certificate verification failed: %s",
                     X509_verify_cert_error_string(verify_error));
        } else {
            const char *reason = ERR_reason_error_string(ERR_peek_error());
            snprintf(err, err_cap, "TLS handshake failed: %s",
                     reason ? reason : "connection closed or socket error");
        }
        goto fail;
    }
    snprintf(err, err_cap, "TLS handshake timeout");

fail:
    tls_free(tls);
    return false;
}

typedef struct TlsListenJob {
    int64_t listener;
    char *cert;
    char *key;
    const char *error;
} TlsListenJob;

static void tls_ctx_free(void *ctx) { SSL_CTX_free(ctx); }

static int tls_no_password(char *buf, int size, int rwflag, void *ud) {
    (void)buf;
    (void)size;
    (void)rwflag;
    (void)ud;
    return 0;
}

static void tls_listen_cleanup(void *ud) {
    TlsListenJob *job = ud;
    net_close_handle(job->listener);
    free(job->cert);
    free(job->key);
    free(job);
}

static void tls_listen_run(void *ud) {
    TlsListenJob *job = ud;
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx || !SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)) {
        job->error = "TLS server setup failed";
    } else {
        SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION);
        SSL_CTX_set_default_passwd_cb(ctx, tls_no_password);
        if (SSL_CTX_use_certificate_chain_file(ctx, job->cert) != 1)
            job->error = "could not load TLS certificate chain";
        else if (SSL_CTX_use_PrivateKey_file(ctx, job->key, SSL_FILETYPE_PEM) != 1 ||
                 SSL_CTX_check_private_key(ctx) != 1)
            job->error = "could not load a TLS private key matching the certificate";
    }
    if (!job->error) {
        RtNetSlot *s = net_acquire(job->listener);
        pthread_mutex_lock(&rt_net_mu);
        if (s && s->is_listener && !s->closing && !s->transport) {
            s->transport = ctx;
            s->free_transport = tls_ctx_free;
            ctx = NULL;
        } else {
            job->error = "invalid or closed TLS listener";
        }
        pthread_mutex_unlock(&rt_net_mu);
        net_release(s);
    }
    SSL_CTX_free(ctx);
}

V instar_http_tls_configure(int n, V *args) {
    if (n != 3 || args[0].kind != V_INT) return rt_err(vs("expected TLS listener and PEM paths"));
    if (!rt_c_string(args[1]) || !rt_c_string(args[2])) {
        net_close_handle(args[0].i);
        return rt_err(vs("invalid TLS certificate or key path"));
    }
    TlsListenJob *job = calloc(1, sizeof(*job));
    if (!job) {
        net_close_handle(args[0].i);
        return rt_err(vs("out of memory"));
    }
    job->listener = args[0].i;
    job->cert = strdup(str(args[1]));
    job->key = strdup(str(args[2]));
    if (!job->cert || !job->key) {
        tls_listen_cleanup(job);
        return rt_err(vs("out of memory"));
    }
    if (!rt_dirty_submit_owned(tls_listen_run, tls_listen_cleanup, job))
        return rt_err(vs("dirty pool overloaded"));
    V result = job->error ? rt_err(vs(job->error)) : rt_ok(VUNIT);
    if (!job->error) job->listener = 0;
    rt_release();
    return result;
}

static void tls_release_slot(void *slot) { net_release(slot); }

static void tls_finish(RtNetSlot *s) {
    int error;
    if (!s->closing) (void)tls_call(s->transport, TLS_SHUTDOWN, NULL, 0, &error);
}

V instar_http_tls_handshake(int n, V *args) {
    if (n != 3 || args[0].kind != V_INT || args[1].kind != V_INT || args[2].kind != V_INT)
        return vb(false);
    RtNetSlot *listener = net_acquire(args[0].i);
    RtNetSlot *conn = net_acquire(args[1].i);
    TlsTransport *tls = NULL;
    if (listener && listener->is_listener && listener->transport && conn && !conn->is_listener && !conn->transport)
        tls = tls_transport_new(listener->transport, conn->fd);
    net_release(listener);
    if (!tls) {
        net_release(conn);
        return vb(false);
    }

    // The HTTP owner has attached this slot and installed its exit hook. No
    // handler can read or write it until the handshake has completed.
    tls_install(conn, tls);
    conn->finish_transport = tls_finish;
    rt_hold(tls_release_slot, conn);
    int64_t deadline = net_make_deadline(args[2].i);
    bool ok = false;
    while (!conn->closing && !tls_timed_out(deadline)) {
        int error;
        if (tls_call(tls, TLS_ACCEPT, NULL, 0, &error) == 1) {
            ok = true;
            break;
        }
        if (tls_retry(conn, error, deadline) != 1) break;
    }
    rt_release();
    return vb(ok);
}

enum { HTTP_MAX_BINARY_BODY = 64 << 20 };

static bool http_client_send(HttpClientJob *j, RtNetSlot *s, int64_t deadline) {
    NetBuf req;
    nb_init(&req, RT_NET_MAX_HEADER_BYTES);
    char length[64];
    snprintf(length, sizeof(length), "Content-Length: %zu\r\n%s",
             j->body_len, j->keep_alive ? "" : "Connection: close\r\n");
    bool ok = nb_puts(&req, j->method) && nb_putc(&req, ' ') && nb_puts(&req, j->target) &&
              nb_puts(&req, " HTTP/1.1\r\n") &&
              (j->own_host || http_put_host(&req, j->host, j->port)) &&
              nb_puts(&req, length) && nb_puts(&req, j->extra_headers) && nb_puts(&req, "\r\n");
    if (!ok) {
        snprintf(j->err, sizeof(j->err), "HTTP request headers exceed 64 KiB");
    } else {
        ok = net_write_all(s, req.data, req.len, deadline) &&
             net_write_all(s, j->body, j->body_len, deadline);
        if (!ok) snprintf(j->err, sizeof(j->err), "%s",
                          tls_timed_out(deadline) ? "timeout" : "HTTP client send failed");
    }
    nb_free(&req);
    return ok;
}

static bool http_client_body(HttpClientJob *j, RtNetSlot *s, const HttpHead *head,
                             NetBuf *body, int64_t deadline) {
    int status = head->status;
    if (status == 101 || status == 204 || status == 304 || strcmp(j->method, "HEAD") == 0 ||
        (status >= 200 && status < 300 && strcmp(j->method, "CONNECT") == 0))
        return true; // These never have a body, whatever length their headers name.

    if (head->chunked) {
        int read = http_read_chunked(s, body, deadline);
        if (read == 1) return true;
        snprintf(j->err, sizeof(j->err), "%s", read == -2 ? "timeout" : "failed reading chunked HTTP response");
        return false;
    }
    if (head->content_length > (int64_t)body->limit) {
        snprintf(j->err, sizeof(j->err), "HTTP response body exceeds %zu MiB", body->limit >> 20);
        return false;
    }
    if (head->content_length == 0) return true;
    if (head->content_length > 0) {
        int read = http_read_body_part(s, body, (size_t)head->content_length, deadline);
        if (read != 1)
            snprintf(j->err, sizeof(j->err), "%s", read == -2 ? "timeout" : "failed reading HTTP response body");
        return read == 1;
    }
    // A close-delimited body needs a clean EOF.
    for (;;) {
        if (s->rlen > 0 && !nb_append(body, s->rbuf, s->rlen)) {
            snprintf(j->err, sizeof(j->err), "HTTP response body exceeds %zu MiB", body->limit >> 20);
            return false;
        }
        net_rbuf_consume(s, s->rlen);
        ssize_t read = net_rbuf_fill(s, deadline);
        if (read == 0) return true;
        if (read < 0) {
            snprintf(j->err, sizeof(j->err), "%s", read == -2 ? "timeout" : "HTTP response body read failed");
            return false;
        }
    }
}

static bool http_client_encode(HttpClientJob *j, const HttpHead *head, NetBuf *body) {
    NetBuf out;
    nb_init(&out, RT_NET_MAX_FRAME_BYTES);
    char status[32];
    snprintf(status, sizeof(status), "{\"status\":%d,\"headers\":", head->status);
    if (!nb_puts(&out, status) ||
        !nb_append(&out, head->headers.data, head->headers.len) ||
        (!j->binary && (!nb_puts(&out, ",\"body\":") ||
         !nb_append_json_str(&out, body->data ? (const char *)body->data : "", body->len))) ||
        !nb_putc(&out, '}')) {
        snprintf(j->err, sizeof(j->err), "HTTP response JSON exceeds 4 MiB");
        nb_free(&out);
        return false;
    }
    j->resp_json = (char *)out.data;
    j->resp_json_len = out.len;
    if (j->binary) {
        j->response_body = *body;
        body->data = NULL;
    }
    return true;
}

// Returns 0 if no final response was read, -1 on a later failure, or its status.
static int http_client_exchange(HttpClientJob *j, RtNetSlot *s, int64_t deadline, bool *reuse) {
    if (!http_client_send(j, s, deadline)) return 0;
    HttpHead head;
    if (!http_read_response_head(s, deadline, &head, j->max_redirects ? j->location : NULL,
                                 sizeof(j->location), j->err, sizeof(j->err))) return 0;
    NetBuf body;
    nb_init(&body, j->binary ? HTTP_MAX_BINARY_BODY : RT_NET_MAX_FRAME_BYTES);
    int status = head.status;
    if (http_client_body(j, s, &head, &body, deadline)) {
        bool empty = status == 204 || status == 304 || strcmp(j->method, "HEAD") == 0;
        *reuse = j->keep_alive && head.persistent && status != 101 && s->rlen == 0 &&
                 (empty || head.chunked || head.content_length >= 0);
        if (s->transport && SSL_has_pending(((TlsTransport *)s->transport)->ssl)) *reuse = false;
        if (!http_is_redirect(status) || !j->location[0])
            j->ok = http_client_encode(j, &head, &body);
    } else status = -1;
    nb_free(&head.headers);
    nb_free(&body);
    return status;
}

static void http_client_filter_headers(HttpClientJob *j, bool cross_origin, bool drop_body) {
    char *read = j->extra_headers, *write = read;
    size_t remain = strlen(read);
    while (remain) {
        size_t line = http_line_len(read, remain);
        size_t step = line + 2;
        bool skip = http_field_is(read, line, "connection") ||
            (cross_origin && (http_field_is(read, line, "authorization") ||
                              http_field_is(read, line, "proxy-authorization") ||
                              http_field_is(read, line, "cookie") || http_field_is(read, line, "cookie2") ||
                              http_field_is(read, line, "host"))) ||
            (drop_body && (http_field_is(read, line, "content-type") ||
                           http_field_is(read, line, "content-encoding") ||
                           http_field_is(read, line, "expect")));
        if (!skip) {
            memmove(write, read, step);
            write += step;
        }
        read += step;
        remain -= step;
    }
    *write = '\0';
    if (cross_origin) j->own_host = false;
}

static bool http_client_parse_url(const char *url, size_t len, bool *tls, char *host,
                                  int *port, char **target, char *err, size_t err_cap) {
    *tls = strncmp(url, "https://", 8) == 0;
    if (!*tls && strncmp(url, "http://", 7) != 0) {
        snprintf(err, err_cap, "URL must start with http:// or https://");
        return false;
    }
    if (len > RT_NET_MAX_HEADER_BYTES) {
        snprintf(err, err_cap, "HTTP URL exceeds 64 KiB");
        return false;
    }
    return http_parse_url(url, len, *tls ? "https://" : "http://", *tls ? 443 : 80,
                          host, port, target, err, err_cap);
}

// Remove literal dot segments in a resolved redirect path, retaining its query.
static void http_client_remove_dots(char *target) {
    char *in = target, *out = target;
    while (*in && *in != '?') {
        char *end = in + 1 + strcspn(in + 1, "/?");
        size_t n = (size_t)(end - in);
        bool dot = n == 2 && in[1] == '.';
        bool parent = n == 3 && in[1] == '.' && in[2] == '.';
        if (parent && out > target) {
            do { out--; } while (out > target && *out != '/');
        }
        if (!dot && !parent) {
            memmove(out, in, n);
            out += n;
        } else if (*end != '/') {
            *out++ = '/';
        }
        in = end;
    }
    memmove(out, in, strlen(in) + 1);
}

static bool http_client_follow(HttpClientJob *j, int status) {
    NetBuf url;
    nb_init(&url, RT_NET_MAX_HEADER_BYTES);
    const char *location = j->location;
    // A colon in the first segment denotes an absolute URI with its own scheme.
    const char *sep = location + strcspn(location, ":/?#");
    bool built;
    if (*sep == ':') {
        built = nb_puts(&url, location);
    } else if (strncmp(location, "//", 2) == 0) {
        built = nb_puts(&url, j->tls ? "https:" : "http:") && nb_puts(&url, location);
    } else {
        const char *path = j->target;
        size_t path_len = strcspn(path, "?");
        size_t prefix = 0;
        if (*location == '#') prefix = strlen(path);
        else if (*location == '?') prefix = path_len;
        else if (*location != '/') {
            prefix = path_len;
            while (prefix && path[prefix - 1] != '/') prefix--;
        }
        char port[16];
        snprintf(port, sizeof(port), ":%d", j->port);
        bool v6 = strchr(j->host, ':') != NULL;
        built = nb_puts(&url, j->tls ? "https://" : "http://") &&
                nb_puts(&url, v6 ? "[" : "") && nb_puts(&url, j->host) && nb_puts(&url, v6 ? "]" : "") &&
                nb_puts(&url, port) && nb_append(&url, path, prefix) && nb_puts(&url, location);
    }
    bool tls;
    char host[256], *target = NULL;
    int port;
    bool ok = built && http_client_parse_url((char *)url.data, url.len, &tls, host, &port, &target,
                                              j->err, sizeof(j->err));
    nb_free(&url);
    if (!built) snprintf(j->err, sizeof(j->err), "HTTP redirect URL exceeds 64 KiB");
    if (!ok) return false;
    if (j->tls && !tls) {
        free(target);
        snprintf(j->err, sizeof(j->err), "HTTPS redirect to plaintext is disabled");
        return false;
    }
    bool cross_origin = j->tls != tls || j->port != port || strcasecmp(j->host, host) != 0;
    bool drop_body = (status == 303 && strcmp(j->method, "HEAD") != 0) ||
                     ((status == 301 || status == 302) && strcmp(j->method, "POST") == 0);
    if (drop_body) {
        strcpy(j->method, "GET");
        j->body_len = 0;
    }
    http_client_filter_headers(j, cross_origin, drop_body);
    http_client_remove_dots(target);
    free(j->target);
    j->target = target;
    strcpy(j->host, host);
    j->port = port;
    j->tls = tls;
    return true;
}

static int http_client_attempt(HttpClientJob *j, int64_t deadline, bool allow_reuse) {
    RtNetSlot slot = {.fd = -1};
    bool recycled = allow_reuse && http_idle_take(j->host, j->port, j->tls, &slot);
    if (!recycled) {
        slot.fd = net_connect_raw(j->host, j->port, deadline, j->err, sizeof(j->err));
        if (slot.fd < 0) return -1;
        if (j->tls && !tls_open(&slot, j->host, deadline, j->err, sizeof(j->err))) {
            http_client_close(&slot);
            return -1;
        }
    }
    bool reuse = false;
    int status = http_client_exchange(j, &slot, deadline, &reuse);
    if (reuse) http_idle_put(j->host, j->port, j->tls, &slot);
    else {
        if (slot.transport && status > 0) tls_finish(&slot);
        http_client_close(&slot);
    }
    // An idle close can race checkout. Only replay a safe, bodyless request.
    if (status == 0 && recycled && !tls_timed_out(deadline) && j->body_len == 0 &&
        (strcmp(j->method, "GET") == 0 || strcmp(j->method, "HEAD") == 0))
        return http_client_attempt(j, deadline, false);
    return status;
}

static void http_client_worker(void *ud) {
    HttpClientJob *j = ud;
    for (int hops = 0;; hops++) {
        if (tls_timed_out(j->deadline)) {
            snprintf(j->err, sizeof(j->err), "timeout");
            return;
        }
        int status = http_client_attempt(j, j->deadline, j->keep_alive);
        if (!http_is_redirect(status) || !j->location[0]) return;
        if (hops == j->max_redirects) {
            snprintf(j->err, sizeof(j->err), "HTTP redirect limit reached");
            return;
        }
        if (!http_client_follow(j, status)) return;
    }
}

static void close_ws_result(void *ud) { net_close_handle((int64_t)(intptr_t)ud); }

V instar_http_client_request(int n, V *args) {
    // The existing HTTP client extern is the native linker's OpenSSL entry
    // point. WSS and binary HTTP share it so server-only programs stay TLS-free.
    if (n >= 6 && args[5].kind == V_INT && args[5].i == 2) {
        V ws_args[] = {args[1], args[2], args[4]};
        V ws = net_ws_connect(3, ws_args, tls_open);
        if (!is_tag(ws, "Ok")) return ws;
        V handle = at(ws, 0);
        rt_hold(close_ws_result, (void *)(intptr_t)handle.i);
        V result = rt_ok(lm_tuple(3, (V[]){VUNIT, v_bytes(NULL, 0), handle}));
        rt_keep();
        return result;
    }
    bool binary = n >= 6 && args[5].kind == V_INT && args[5].i == 1;
    if (n < 5 || args[0].kind != V_STRING || args[1].kind != V_STRING ||
        args[2].kind != V_MAP || args[3].kind != (n >= 6 ? V_BYTES : V_STRING) || args[4].kind != V_INT) {
        return rt_err(vs("http::request expects (method, url, headers, body, timeout_ms)"));
    }
    size_t mlen = (size_t)size(args[0]);
    if (mlen >= 16 || !http_token(str(args[0]), mlen)) return rt_err(vs("invalid HTTP method"));
    size_t blen = (size_t)size(args[3]);
    if (blen > (size_t)(binary ? HTTP_MAX_BINARY_BODY : RT_NET_MAX_FRAME_BYTES))
        return rt_err(vs(binary ? "HTTP request body exceeds 64 MiB" : "HTTP request body exceeds 4 MiB"));

    HttpClientJob *job = (HttpClientJob *)calloc(1, sizeof(HttpClientJob));
    if (!job) return rt_err(vs("out of memory"));
    rt_hold(http_client_cleanup, job);
    memcpy(job->method, str(args[0]), mlen);
    job->method[mlen] = '\0';
    job->deadline = net_make_deadline(args[4].i);
    job->binary = binary;
    if (n >= 8 && (args[6].kind != V_INT || args[6].i < 0 || args[6].i > 20 || args[7].kind != V_BOOL)) {
        rt_release();
        return rt_err(vs("HTTP max_redirects must be in 0..20"));
    }
    job->max_redirects = n >= 8 ? (int)args[6].i : 0;
    job->keep_alive = n >= 8 && args[7].i && strcmp(job->method, "CONNECT") != 0;
    if (!http_client_parse_url(str(args[1]), (size_t)size(args[1]), &job->tls,
                               job->host, &job->port, &job->target, job->err, sizeof(job->err))) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }
    job->extra_headers = headers_map_to_wire(args[2], &job->own_host, job->err, sizeof(job->err));
    if (!job->extra_headers) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }
    size_t hlen = strlen(job->extra_headers);
    if (http_field_has_token(job->extra_headers, hlen, "connection", "close") ||
        http_has_field(job->extra_headers, hlen, "upgrade") || job->own_host) job->keep_alive = false;
    http_client_filter_headers(job, false, false);
    if (blen > 0) {
        job->body = (uint8_t *)malloc(blen);
        if (!job->body) { rt_release(); return rt_err(vs("out of memory")); }
        memcpy(job->body, str(args[3]), blen);
        job->body_len = blen;
    }

    if (!rt_dirty_submit_owned(http_client_worker, http_client_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    if (!job->ok) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }
    V roots[3] = {VUNIT, VUNIT, VUNIT};
    LmFrame frame = {lm_top, roots, 3};
    lm_top = &frame;
    roots[0] = literal(job->resp_json, job->resp_json_len);
    if (n >= 6) roots[1] = v_bytes(job->response_body.data, job->response_body.len);
    rt_release();
    roots[2] = lm_json_decode(roots[0]);
    if (n < 6 || !is_tag(roots[2], "Ok")) return lm_return(&frame, roots[2]);
    return lm_return(&frame, rt_ok(lm_tuple(3, (V[]){at(roots[2], 0), roots[1], vi(0)})));
}

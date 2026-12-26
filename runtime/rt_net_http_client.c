#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_http_internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct HttpClientJob {
    char method[16];
    char host[256];
    int port;
    char *target;
    char *extra_headers;
    bool own_host;
    bool tls;
    uint8_t *body;
    size_t body_len;
    int64_t timeout_ms;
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
    free(j);
}

// Retry the same OpenSSL operation after the socket is ready. Even reads can want writes.
static int tls_retry(int fd, int error, int64_t deadline) {
    if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) return -1;
    int ready = net_poll_fd(NULL, fd, error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline);
    return ready == 0 ? -2 : ready;
}

static bool tls_timed_out(int64_t deadline) {
    return deadline >= 0 && rt_now_ms() >= deadline;
}

static SSL *tls_open(HttpClientJob *j, int fd, int64_t deadline) {
    ERR_clear_error();
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL *ssl = NULL;
    if (!ctx || !SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) ||
        !SSL_CTX_set_default_verify_paths(ctx)) {
        snprintf(j->err, sizeof(j->err), "TLS client setup or CA trust store failed");
        goto fail;
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    ssl = SSL_new(ctx);
    if (!ssl || !SSL_set_fd(ssl, fd)) {
        snprintf(j->err, sizeof(j->err), "TLS socket setup failed");
        goto fail;
    }

    uint8_t address[16];
    bool ip = inet_pton(AF_INET, j->host, address) == 1 || inet_pton(AF_INET6, j->host, address) == 1;
    X509_VERIFY_PARAM *verify = SSL_get0_param(ssl);
    X509_VERIFY_PARAM_set_hostflags(verify, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS |
                                           X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
    // SNI names are DNS names. IP literals must match a certificate IP SAN.
    bool host_ok = ip ? X509_VERIFY_PARAM_set1_ip_asc(verify, j->host) == 1
                      : X509_VERIFY_PARAM_set1_host(verify, j->host, 0) == 1 &&
                        SSL_set_tlsext_host_name(ssl, j->host) == 1;
    if (!host_ok) {
        snprintf(j->err, sizeof(j->err), "TLS server name setup failed");
        goto fail;
    }

    while (!tls_timed_out(deadline)) {
        ERR_clear_error();
        int result = SSL_connect(ssl);
        if (result == 1) {
            SSL_CTX_free(ctx); // SSL holds a reference.
            return ssl;
        }
        int error = SSL_get_error(ssl, result);
        int retry = tls_retry(fd, error, deadline);
        if (retry == 1) continue;
        if (retry == -2) break;
        long verify_error = SSL_get_verify_result(ssl);
        if (verify_error != X509_V_OK) {
            snprintf(j->err, sizeof(j->err), "TLS certificate verification failed: %s",
                     X509_verify_cert_error_string(verify_error));
        } else {
            const char *reason = ERR_reason_error_string(ERR_peek_error());
            snprintf(j->err, sizeof(j->err), "TLS handshake failed: %s",
                     reason ? reason : "connection closed or socket error");
        }
        goto fail;
    }
    snprintf(j->err, sizeof(j->err), "TLS handshake timeout");

fail:
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    return NULL;
}

static ssize_t tls_read(RtNetSlot *s, uint8_t *dst, size_t len, int64_t deadline) {
    SSL *ssl = s->read_context;
    while (!tls_timed_out(deadline)) {
        ERR_clear_error();
        int n = SSL_read(ssl, dst, (int)len);
        if (n > 0) return n;
        int error = SSL_get_error(ssl, n);
        // A TCP EOF without close_notify cannot delimit an authenticated TLS body.
        if (error == SSL_ERROR_ZERO_RETURN) return 0;
        int retry = tls_retry(s->fd, error, deadline);
        if (retry != 1) return retry;
    }
    return -2;
}

static int tls_write(SSL *ssl, int fd, const NetBuf *req, int64_t deadline) {
    size_t sent = 0;
    while (sent < req->len) {
        if (tls_timed_out(deadline)) return -2;
        ERR_clear_error();
        int n = SSL_write(ssl, req->data + sent, (int)(req->len - sent));
        if (n > 0) {
            sent += (size_t)n;
        } else {
            int retry = tls_retry(fd, SSL_get_error(ssl, n), deadline);
            if (retry != 1) return retry;
        }
    }
    return 1;
}

static bool http_client_send(HttpClientJob *j, RtNetSlot *s, SSL *ssl, int64_t deadline) {
    NetBuf req;
    nb_init(&req, RT_NET_MAX_FRAME_BYTES + RT_NET_MAX_HEADER_BYTES);
    char length[64];
    snprintf(length, sizeof(length), "Connection: close\r\nContent-Length: %zu\r\n", j->body_len);
    bool ok = nb_puts(&req, j->method) && nb_putc(&req, ' ') && nb_puts(&req, j->target) &&
              nb_puts(&req, " HTTP/1.1\r\n") &&
              (j->own_host || http_put_host(&req, j->host, j->port)) &&
              nb_puts(&req, length) && nb_puts(&req, j->extra_headers) && nb_puts(&req, "\r\n");
    int sent = -1;
    if (!ok || req.len > RT_NET_MAX_HEADER_BYTES) {
        snprintf(j->err, sizeof(j->err), "HTTP request headers exceed 64 KiB");
    } else {
        if (j->body_len == 0 || nb_append(&req, j->body, j->body_len)) {
            sent = ssl ? tls_write(ssl, s->fd, &req, deadline)
                       : net_write_all(s, req.data, req.len, deadline) ? 1 : -1;
        }
        if (sent != 1)
            snprintf(j->err, sizeof(j->err), "%s", sent == -2 ? "timeout" : "HTTP client send failed");
    }
    nb_free(&req);
    return sent == 1;
}

static bool http_client_body(HttpClientJob *j, RtNetSlot *s, const HttpHead *head,
                             NetBuf *body, int64_t deadline) {
    int status = head->status;
    if (status == 101 || status == 204 || status == 304 || strcmp(j->method, "HEAD") == 0)
        return true; // These never have a body, whatever length their headers name.

    if (head->chunked) {
        int read = http_read_chunked(s, body, deadline);
        if (read == 1) return true;
        snprintf(j->err, sizeof(j->err), "%s", read == -2 ? "timeout" : "failed reading chunked HTTP response");
        return false;
    }
    if (head->content_length > RT_NET_MAX_FRAME_BYTES) {
        snprintf(j->err, sizeof(j->err), "HTTP response body exceeds 4 MiB");
        return false;
    }
    if (head->content_length == 0) return true;
    if (head->content_length > 0) {
        size_t len = (size_t)head->content_length;
        int read = nb_reserve(body, len) ? net_read_exact(s, body->data, len, deadline, false) : -1;
        if (read != 1) {
            snprintf(j->err, sizeof(j->err), "%s", read == -2 ? "timeout" : "failed reading HTTP response body");
            return false;
        }
        body->len = len;
        body->data[len] = '\0';
        return true;
    }
    // A close-delimited body needs a clean EOF.
    for (;;) {
        if (s->rlen > 0 && !nb_append(body, s->rbuf, s->rlen)) {
            snprintf(j->err, sizeof(j->err), "HTTP response body exceeds 4 MiB");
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

static void http_client_exchange(HttpClientJob *j, RtNetSlot *s, SSL *ssl, int64_t deadline) {
    if (!http_client_send(j, s, ssl, deadline)) return;
    HttpHead head;
    if (!http_read_response_head(s, deadline, &head, j->err, sizeof(j->err))) return;

    NetBuf body, out;
    nb_init(&body, RT_NET_MAX_FRAME_BYTES);
    nb_init(&out, RT_NET_MAX_FRAME_BYTES);
    if (http_client_body(j, s, &head, &body, deadline)) {
        if (ssl) (void)SSL_shutdown(ssl); // Best-effort close_notify on the nonblocking socket.
        char status[32];
        snprintf(status, sizeof(status), "{\"status\":%d,\"headers\":", head.status);
        if (nb_puts(&out, status) &&
            nb_append(&out, head.headers.data, head.headers.len) &&
            nb_puts(&out, ",\"body\":") &&
            nb_append_json_str(&out, body.data ? (const char *)body.data : "", body.len) &&
            nb_putc(&out, '}')) {
            j->resp_json = (char *)out.data;
            j->resp_json_len = out.len;
            j->ok = true;
        } else {
            snprintf(j->err, sizeof(j->err), "HTTP response JSON exceeds 4 MiB");
            nb_free(&out);
        }
    }
    nb_free(&head.headers);
    nb_free(&body);
}

static void http_client_run(HttpClientJob *j) {
    int64_t deadline = net_make_deadline(j->timeout_ms);
    int fd = net_connect_raw(j->host, j->port, deadline, j->err, sizeof(j->err));
    if (fd < 0) return;

    SSL *ssl = j->tls ? tls_open(j, fd, deadline) : NULL;
    if (!j->tls || ssl) {
        RtNetSlot slot = {.fd = fd, .wake_pipe = {-1, -1}};
        if (ssl) {
            slot.read_transport = tls_read;
            slot.read_context = ssl;
        }
        http_client_exchange(j, &slot, ssl, deadline);
        free(slot.rbuf);
    }
    SSL_free(ssl);
    close(fd);
}

static void http_client_worker(void *ud) {
    HttpClientJob *j = ud;
#ifdef __linux__
    // OpenSSL's socket BIO writes without MSG_NOSIGNAL. Keep a peer disconnect from
    // killing the process, without changing the process-wide signal disposition.
    if (j->tls) {
        sigset_t sigpipe, previous, pending;
        sigemptyset(&sigpipe);
        sigaddset(&sigpipe, SIGPIPE);
        if (pthread_sigmask(SIG_BLOCK, &sigpipe, &previous) != 0) {
            snprintf(j->err, sizeof(j->err), "TLS could not block SIGPIPE");
            return;
        }
        bool drain = sigpending(&pending) == 0 && !sigismember(&pending, SIGPIPE);
        http_client_run(j);
        if (drain) {
            struct timespec now = {0, 0};
            while (sigtimedwait(&sigpipe, NULL, &now) < 0 && errno == EINTR) {}
        }
        (void)pthread_sigmask(SIG_SETMASK, &previous, NULL);
        return;
    }
#endif
    http_client_run(j);
}

V instar_http_client_request(int n, V *args) {
    if (n < 5 || args[0].kind != V_STRING || args[1].kind != V_STRING ||
        args[2].kind != V_MAP || args[3].kind != V_STRING || args[4].kind != V_INT) {
        return rt_err(vs("http::request expects (method, url, headers, body, timeout_ms)"));
    }
    size_t mlen = (size_t)size(args[0]);
    if (mlen >= 16 || !http_token(str(args[0]), mlen)) return rt_err(vs("invalid HTTP method"));
    size_t blen = (size_t)size(args[3]);
    if (blen > RT_NET_MAX_FRAME_BYTES) return rt_err(vs("HTTP request body exceeds 4 MiB"));

    HttpClientJob *job = (HttpClientJob *)calloc(1, sizeof(HttpClientJob));
    if (!job) return rt_err(vs("out of memory"));
    rt_hold(http_client_cleanup, job);
    memcpy(job->method, str(args[0]), mlen);
    job->method[mlen] = '\0';
    job->timeout_ms = args[4].i;

    const char *url = str(args[1]);
    job->tls = strncmp(url, "https://", 8) == 0;
    if (!job->tls && strncmp(url, "http://", 7) != 0) {
        rt_release();
        return rt_err(vs("URL must start with http:// or https://"));
    }
    if (!parse_url_parts(args[1], job->tls ? "https://" : "http://", job->tls ? 443 : 80,
                         job->host, &job->port, &job->target,
                         job->err, sizeof(job->err))) {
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
    V raw = literal(job->resp_json, job->resp_json_len);
    rt_release();
    return lm_json_decode(raw);
}

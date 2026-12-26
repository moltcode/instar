#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_http_internal.h"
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

static bool http_read_one_head(RtNetSlot *s, int64_t deadline, HttpHead *head, char *err, size_t err_cap) {
    ssize_t end;
    while ((end = find_crlfcrlf(s->rbuf, s->rlen)) < 0) {
        ssize_t r = s->rlen >= RT_NET_MAX_HEADER_BYTES ? -3 : net_rbuf_fill(s, deadline);
        if (r > 0) continue;
        snprintf(err, err_cap, "%s", r == -3 ? "HTTP response headers exceed 64 KiB"
                                     : r == -2 ? "timeout" : "HTTP response read failed");
        return false;
    }
    const char *block = (const char *)s->rbuf;
    size_t len = (size_t)end, first = http_line_len(block, len);
    head->status = http_status_line(block, first);
    if (head->status < 0) {
        snprintf(err, err_cap, "invalid HTTP response status");
        return false;
    }
    size_t skip = first < len ? first + 2 : len;
    bool is_ws;
    nb_init(&head->headers, RT_NET_MAX_HEADER_BYTES * 2);
    if (!http_parse_headers_json(block + skip, len - skip, &head->headers, &head->content_length,
                                 &head->chunked, &is_ws) ||
        (head->chunked && block[7] == '0')) { // HTTP/1.0 has no chunks, see http_read_message
        nb_free(&head->headers);
        snprintf(err, err_cap, "failed parsing HTTP response headers");
        return false;
    }
    net_rbuf_consume(s, len + 4);
    return true;
}

// Read the head of the final response. Interim ones such as 103 Early Hints come before it and
// have no body. 101 is final, because the connection then stops being HTTP.
bool http_read_response_head(RtNetSlot *s, int64_t deadline, HttpHead *head, char *err, size_t err_cap) {
    for (int interim = 0; interim < 16; interim++) {
        if (!http_read_one_head(s, deadline, head, err, err_cap)) return false;
        if (head->status >= 200 || head->status == 101) return true;
        nb_free(&head->headers);
    }
    snprintf(err, err_cap, "too many interim HTTP responses");
    return false;
}

static void http_client_worker(void *ud) {
    HttpClientJob *j = (HttpClientJob *)ud;
    int64_t deadline = net_make_deadline(j->timeout_ms);
    int fd = net_connect_raw(j->host, j->port, j->timeout_ms, j->err, sizeof(j->err));
    if (fd < 0) return;

    RtNetSlot tmp_slot;
    memset(&tmp_slot, 0, sizeof(tmp_slot));
    tmp_slot.fd = fd;
    tmp_slot.wake_pipe[0] = tmp_slot.wake_pipe[1] = -1;

    NetBuf req;
    nb_init(&req, RT_NET_MAX_FRAME_BYTES + RT_NET_MAX_HEADER_BYTES);
    char length[64];
    snprintf(length, sizeof(length), "Connection: close\r\nContent-Length: %zu\r\n", j->body_len);
    bool ok = nb_puts(&req, j->method) && nb_putc(&req, ' ') && nb_puts(&req, j->target) &&
              nb_puts(&req, " HTTP/1.1\r\n") &&
              (j->own_host || http_put_host(&req, j->host, j->port)) &&
              nb_puts(&req, length) && nb_puts(&req, j->extra_headers) && nb_puts(&req, "\r\n");
    if (ok && req.len > RT_NET_MAX_HEADER_BYTES) {
        nb_free(&req);
        close(fd);
        snprintf(j->err, sizeof(j->err), "HTTP request headers exceed 64 KiB");
        return;
    }
    ok = ok && (j->body_len == 0 || nb_append(&req, j->body, j->body_len));
    if (!ok || !net_write_all(&tmp_slot, req.data, req.len, deadline)) {
        nb_free(&req);
        close(fd);
        snprintf(j->err, sizeof(j->err), "HTTP client send failed");
        return;
    }
    nb_free(&req);

    HttpHead head;
    if (!http_read_response_head(&tmp_slot, deadline, &head, j->err, sizeof(j->err))) {
        free(tmp_slot.rbuf); close(fd);
        return;
    }
    int status = head.status;
    int64_t content_length = head.content_length;
    NetBuf hdrs_json = head.headers;

    NetBuf body;
    nb_init(&body, RT_NET_MAX_FRAME_BYTES);
    if (status == 101 || status == 204 || status == 304 || strcmp(j->method, "HEAD") == 0) {
        // These never have a body, whatever length their headers name.
    } else if (head.chunked) {
        if (!http_read_chunked(&tmp_slot, &body, deadline)) {
            nb_free(&hdrs_json); nb_free(&body); free(tmp_slot.rbuf); close(fd);
            snprintf(j->err, sizeof(j->err), "failed reading chunked HTTP response");
            return;
        }
    } else if (content_length >= 0) {
        if (content_length > RT_NET_MAX_FRAME_BYTES) {
            nb_free(&hdrs_json); nb_free(&body); free(tmp_slot.rbuf); close(fd);
            snprintf(j->err, sizeof(j->err), "HTTP response body exceeds 4 MiB");
            return;
        }
        if (content_length > 0) {
            if (!nb_reserve(&body, (size_t)content_length) ||
                net_read_exact(&tmp_slot, body.data, (size_t)content_length, deadline, false) != 1) {
                nb_free(&hdrs_json); nb_free(&body); free(tmp_slot.rbuf); close(fd);
                snprintf(j->err, sizeof(j->err), "failed reading HTTP response body");
                return;
            }
            body.len = (size_t)content_length;
            body.data[body.len] = '\0';
        }
    } else {
        // Read until EOF.
        for (;;) {
            if (tmp_slot.rlen > 0) {
                if (!nb_append(&body, tmp_slot.rbuf, tmp_slot.rlen)) {
                    nb_free(&hdrs_json); nb_free(&body); free(tmp_slot.rbuf); close(fd);
                    snprintf(j->err, sizeof(j->err), "HTTP response body exceeds 4 MiB");
                    return;
                }
                net_rbuf_consume(&tmp_slot, tmp_slot.rlen);
            }
            ssize_t r = net_rbuf_fill(&tmp_slot, deadline);
            if (r == 0) break;
            if (r < 0) {
                nb_free(&hdrs_json); nb_free(&body); free(tmp_slot.rbuf); close(fd);
                snprintf(j->err, sizeof(j->err), r == -2 ? "timeout" : "HTTP response body read failed");
                return;
            }
        }
    }
    free(tmp_slot.rbuf);
    close(fd);

    NetBuf out;
    nb_init(&out, RT_NET_MAX_FRAME_BYTES);
    char sbuf[32];
    snprintf(sbuf, sizeof(sbuf), "{\"status\":%d,\"headers\":", status);
    bool built = nb_puts(&out, sbuf) &&
                 nb_append(&out, hdrs_json.data, hdrs_json.len) &&
                 nb_puts(&out, ",\"body\":") &&
                 nb_append_json_str(&out, body.data ? (const char *)body.data : "", body.len) &&
                 nb_putc(&out, '}');
    nb_free(&hdrs_json);
    nb_free(&body);
    if (!built) {
        nb_free(&out);
        snprintf(j->err, sizeof(j->err), "HTTP response JSON exceeds 4 MiB");
        return;
    }
    j->resp_json = (char *)out.data;
    j->resp_json_len = out.len;
    j->ok = true;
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

    if (!parse_url_parts(args[1], "http://", 80, job->host, &job->port, &job->target,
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

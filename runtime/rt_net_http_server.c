#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_http_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *http_status_text(int code) {
    switch (code) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default:  return "OK";
    }
}

typedef struct HttpReadReqJob {
    RtNetSlot *slot;
    int64_t timeout_ms;
    char *json;
    size_t json_len;
    bool eof;
    bool ok;
    char err[256];
} HttpReadReqJob;

static void http_read_req_cleanup(void *ud) {
    HttpReadReqJob *j = (HttpReadReqJob *)ud;
    if (!j) return;
    if (j->slot) net_release(j->slot);
    free(j->json);
    free(j);
}

// Read one request (caller holds s->read_mu). Until the head is whole nothing is taken from rbuf,
// so a timeout there can be tried again. After that, false leaves the rest of the request unread.
static bool http_read_message(HttpReadReqJob *j, int64_t deadline) {
    RtNetSlot *s = j->slot;
    ssize_t hdr_end = -1;
    while ((hdr_end = find_crlfcrlf(s->rbuf, s->rlen)) < 0) {
        ssize_t r = s->rlen >= RT_NET_MAX_HEADER_BYTES ? -3 : net_rbuf_fill(s, deadline);
        if (r > 0) continue;
        if (r == 0 && s->rlen == 0) return j->eof = true;
        snprintf(j->err, sizeof(j->err), "%s", r == 0 ? "truncated HTTP request" : r == -2 ? "timeout"
                                               : r == -3 ? "HTTP headers exceed 64 KiB" : "socket read failed");
        return false;
    }

    // Copy header block before consuming from rbuf.
    char *hcopy = (char *)malloc((size_t)hdr_end + 1);
    if (!hcopy) {
        snprintf(j->err, sizeof(j->err), "out of memory");
        return false;
    }
    memcpy(hcopy, s->rbuf, (size_t)hdr_end);
    hcopy[hdr_end] = '\0';
    net_rbuf_consume(s, (size_t)hdr_end + 4);
    s->read_state = RT_NET_READ_FAILED; // until the end of the body is known and reached

    NetBuf hdrs_json, body, out;
    nb_init(&hdrs_json, RT_NET_MAX_HEADER_BYTES * 2);
    nb_init(&body, RT_NET_MAX_FRAME_BYTES);
    nb_init(&out, RT_NET_MAX_FRAME_BYTES);
    bool built = false;

    // Parse request line: METHOD SP TARGET SP HTTP/1.x
    size_t req_line_len = http_line_len(hcopy, (size_t)hdr_end);
    const char *hdr_start = hcopy + (req_line_len < (size_t)hdr_end ? req_line_len + 2 : req_line_len);
    size_t hdr_rem = (size_t)((hcopy + hdr_end) - hdr_start);

    char *sp1 = (char *)memchr(hcopy, ' ', req_line_len);
    char *sp2 = sp1 ? (char *)memchr(sp1 + 1, ' ', req_line_len - (size_t)(sp1 + 1 - hcopy)) : NULL;
    bool valid = sp1 && sp2 && http_token(hcopy, (size_t)(sp1 - hcopy)) && sp2 > sp1 + 1;
    for (char *c = sp1; valid && ++c < sp2;) valid = (unsigned char)*c > ' ' && *c != 0x7F;
    // Exactly HTTP/1.x after the target: a second space would make its end ambiguous.
    valid = valid && req_line_len - (size_t)(sp2 + 1 - hcopy) == 8 &&
            memcmp(sp2 + 1, "HTTP/1.", 7) == 0 && sp2[8] >= '0' && sp2[8] <= '9';
    if (!valid) {
        snprintf(j->err, sizeof(j->err), "malformed HTTP request line");
        goto done;
    }
    const char *method = hcopy;
    size_t method_len = (size_t)(sp1 - hcopy);
    const char *target = sp1 + 1;
    size_t target_len = (size_t)(sp2 - target);
    bool http10 = sp2[8] == '0';

    const char *qmark = (const char *)memchr(target, '?', target_len);
    const char *path = target;
    size_t path_len = qmark ? (size_t)(qmark - target) : target_len;
    const char *query = qmark ? (qmark + 1) : "";
    size_t query_len = qmark ? (target_len - path_len - 1) : 0;

    int64_t content_length = -1;
    bool chunked = false, is_ws = false;
    // HTTP/1.0 has no chunks, so a 1.0 proxy that let them through saw another end of the body.
    if (!http_parse_headers_json(hdr_start, hdr_rem, &hdrs_json, &content_length, &chunked, &is_ws) ||
        (chunked && http10)) {
        snprintf(j->err, sizeof(j->err), "failed to parse HTTP headers");
        goto done;
    }
    is_ws = is_ws && !http10 && method_len == 3 && memcmp(method, "GET", 3) == 0;

    if (chunked) {
        if (http_read_chunked(s, &body, deadline) != 1) {
            snprintf(j->err, sizeof(j->err), "failed reading chunked HTTP body");
            goto done;
        }
    } else if (content_length > 0) {
        if (content_length > RT_NET_MAX_FRAME_BYTES) {
            snprintf(j->err, sizeof(j->err), "HTTP body exceeds 4 MiB");
            goto done;
        }
        if (!nb_reserve(&body, (size_t)content_length) ||
            net_read_exact(s, body.data, (size_t)content_length, deadline, false) != 1) {
            snprintf(j->err, sizeof(j->err), "failed reading HTTP body");
            goto done;
        }
        body.len = (size_t)content_length;
        body.data[body.len] = '\0';
    }
    s->read_state = RT_NET_READ_OPEN;

    built = nb_puts(&out, "{\"method\":") &&
            nb_append_json_str(&out, method, method_len) &&
            nb_puts(&out, ",\"path\":") &&
            nb_append_json_str(&out, path, path_len) &&
            nb_puts(&out, ",\"query\":") &&
            nb_append_json_str(&out, query, query_len) &&
            nb_puts(&out, ",\"headers\":") &&
            nb_append(&out, hdrs_json.data, hdrs_json.len) &&
            nb_puts(&out, ",\"body\":") &&
            nb_append_json_str(&out, body.data ? (const char *)body.data : "", body.len) &&
            nb_puts(&out, ",\"is_ws_upgrade\":") &&
            nb_puts(&out, is_ws ? "true}" : "false}");
    if (built) {
        j->json = (char *)out.data;
        j->json_len = out.len;
    } else {
        nb_free(&out);
        snprintf(j->err, sizeof(j->err), "HTTP request JSON exceeds 4 MiB");
    }
done:
    free(hcopy);
    nb_free(&hdrs_json);
    nb_free(&body);
    return built;
}

static void http_read_req_worker(void *ud) {
    HttpReadReqJob *j = (HttpReadReqJob *)ud;
    RtNetSlot *s = j->slot;
    int64_t deadline = net_make_deadline(j->timeout_ms);
    pthread_mutex_lock(&s->read_mu);
    if (s->read_state == RT_NET_READ_OPEN) j->ok = http_read_message(j, deadline);
    else snprintf(j->err, sizeof(j->err), RT_NET_ERR_READ_FAILED);
    pthread_mutex_unlock(&s->read_mu);
}

V instar_http_read_request(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT) {
        return rt_err(vs("http::read_request expects (handle, timeout_ms)"));
    }
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));

    HttpReadReqJob *job = (HttpReadReqJob *)calloc(1, sizeof(HttpReadReqJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->slot = s;
    job->timeout_ms = args[1].i;

    if (!rt_dirty_submit_owned(http_read_req_worker, http_read_req_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    if (!job->ok) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }
    if (job->eof) {
        rt_release();
        return rt_ok(rt_none());
    }
    V raw = literal(job->json, job->json_len);
    rt_release();
    V dec = lm_json_decode(raw);
    if (is_tag(dec, "Ok") && size(dec) == 1) {
        return rt_ok(rt_some(at(dec, 0)));
    }
    return rt_err(vs("failed decoding parsed HTTP request"));
}

static const char BAD_EXTRA[] = "extra headers must be whole \"Name: value\" lines without a body length";

// The last line may come without its CRLF.
static bool http_put_extra(NetBuf *out, const char *extra, size_t len) {
    return len == 0 || (nb_append(out, extra, len) && (extra[len - 1] == '\n' || nb_puts(out, "\r\n")));
}

V instar_http_send_response(int n, V *args) {
    if (n < 5 || args[0].kind != V_INT || args[1].kind != V_INT ||
        args[2].kind != V_STRING || args[3].kind != V_STRING || args[4].kind != V_STRING) {
        return rt_err(vs("http::send_response expects (handle, status, content_type, extra_headers, body)"));
    }
    if (args[1].i < 200 || args[1].i > 599) return rt_err(vs("HTTP status must be 200 to 599"));
    int status = (int)args[1].i;
    const char *ctype = str(args[2]);
    size_t ctype_len = (size_t)size(args[2]);
    const char *extra = str(args[3]);
    size_t extra_len = (size_t)size(args[3]);
    const char *body = str(args[4]);
    size_t body_len = (size_t)size(args[4]);
    if (body_len > RT_NET_MAX_FRAME_BYTES || extra_len > RT_NET_MAX_HEADER_BYTES) {
        return rt_err(vs("HTTP response exceeds size limit"));
    }
    if (memchr(ctype, '\r', ctype_len) || memchr(ctype, '\n', ctype_len) || memchr(ctype, '\0', ctype_len)) {
        return rt_err(vs("content_type contains CR/LF or NUL"));
    }
    // These end with their head, so the client would read a body as the start of the next response.
    bool no_body = status == 204 || status == 304;
    if (no_body && body_len > 0) return rt_err(vs("HTTP status 204 and 304 have no body"));
    if (extra_len > 0 && !http_extra_headers_ok(extra, extra_len)) return rt_err(vs(BAD_EXTRA));

    NetBuf out;
    nb_init(&out, RT_NET_MAX_FRAME_BYTES + RT_NET_MAX_HEADER_BYTES);
    char head[512];
    bool has_conn = http_has_field(extra, extra_len, "connection");
    int hn = snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\n", status, http_status_text(status));
    if (!no_body) hn += snprintf(head + hn, sizeof(head) - (size_t)hn, "Content-Length: %zu\r\n", body_len);
    bool ok = nb_append(&out, head, (size_t)hn);
    if (ok && ctype_len > 0) {
        ok = nb_puts(&out, "Content-Type: ") && nb_append(&out, ctype, ctype_len) && nb_puts(&out, "\r\n");
    }
    if (ok && !has_conn) ok = nb_puts(&out, "Connection: close\r\n");
    if (ok) ok = http_put_extra(&out, extra, extra_len);
    if (ok) ok = nb_puts(&out, "\r\n") && (body_len == 0 || nb_append(&out, body, body_len));
    if (!ok) { nb_free(&out); return rt_err(vs("out of memory")); }
    return net_write_buf(args[0].i, &out);
}

V instar_http_sse_start(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_STRING) {
        return rt_err(vs("http::sse_start expects (handle, extra_headers)"));
    }
    const char *extra = str(args[1]);
    size_t extra_len = (size_t)size(args[1]);
    if (extra_len > RT_NET_MAX_HEADER_BYTES) return rt_err(vs("extra headers too large"));
    if (extra_len > 0 && !http_extra_headers_ok(extra, extra_len)) return rt_err(vs(BAD_EXTRA));

    NetBuf out;
    nb_init(&out, RT_NET_MAX_HEADER_BYTES + 256);
    bool ok = nb_puts(&out,
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: text/event-stream\r\n"
                      "Cache-Control: no-cache\r\n"
                      "Connection: keep-alive\r\n") &&
              http_put_extra(&out, extra, extra_len) &&
              nb_puts(&out, "\r\n");
    if (!ok) { nb_free(&out); return rt_err(vs("out of memory")); }
    return net_write_buf(args[0].i, &out);
}

V instar_http_sse_send(int n, V *args) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_STRING || args[2].kind != V_STRING) {
        return rt_err(vs("http::sse_send expects (handle, event, data)"));
    }
    const char *ev = str(args[1]);
    size_t ev_len = (size_t)size(args[1]);
    const char *data = str(args[2]);
    size_t dlen = (size_t)size(args[2]);
    if (dlen > RT_NET_MAX_FRAME_BYTES) return rt_err(vs("SSE data too large"));
    if (memchr(ev, '\r', ev_len) || memchr(ev, '\n', ev_len))
        return rt_err(vs("SSE event name contains CR/LF"));

    NetBuf out;
    nb_init(&out, RT_NET_MAX_FRAME_BYTES + 1024);
    bool ok = true;
    if (ev_len > 0) {
        ok = nb_puts(&out, "event: ") && nb_append(&out, ev, ev_len) && nb_putc(&out, '\n');
    }
    size_t start = 0;
    for (size_t i = 0; ok && i <= dlen; i++) {
        // CR, LF and CRLF all end a line for an SSE reader.
        if (i == dlen || data[i] == '\n' || data[i] == '\r') {
            ok = nb_puts(&out, "data: ") && nb_append(&out, data + start, i - start) && nb_putc(&out, '\n');
            if (i + 1 < dlen && data[i] == '\r' && data[i + 1] == '\n') i++;
            start = i + 1;
        }
    }
    ok = ok && nb_putc(&out, '\n');
    if (!ok) { nb_free(&out); return rt_err(vs("SSE frame exceeds limit")); }
    return net_write_buf(args[0].i, &out);
}

#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_http_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>

static const char *http_status_text(int code) {
    switch (code) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 206: return "Partial Content";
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
    RtNetOp op;
    char *head;
    NetBuf headers;
    NetBuf body;
    char *json;
    size_t json_len;
    bool eof;
    bool ok;
    char err[256];
} HttpReadReqJob;

static void http_read_req_cleanup(void *ud) {
    HttpReadReqJob *j = (HttpReadReqJob *)ud;
    if (!j) return;
    net_op_release(&j->op);
    free(j->head);
    nb_free(&j->headers);
    nb_free(&j->body);
    free(j->json);
    free(j);
}

// Read one request (caller holds the read lane). Until the head is whole nothing is taken from rbuf,
// so a timeout there can be tried again. After that, false leaves the rest of the request unread.
static bool http_read_message(HttpReadReqJob *j, int64_t deadline, size_t upload_limit) {
    RtNetSlot *s = j->op.slot;
    ssize_t hdr_end = -1;
    while ((hdr_end = find_crlfcrlf(s->rbuf, s->rlen)) < 0) {
        ssize_t r = s->rlen >= RT_NET_MAX_HEADER_BYTES ? -3 : net_rbuf_fill(s, deadline);
        if (r > 0) continue;
        if (r == 0 && s->rlen == 0) return j->eof = true;
        snprintf(j->err, sizeof(j->err), "%s", r == 0 ? "truncated HTTP request" : r == -2 ? "timeout"
                                               : r == -3 ? "HTTP headers exceed 64 KiB" : "socket read failed");
        return false;
    }

    if (hdr_end > RT_NET_MAX_HEADER_BYTES) {
        snprintf(j->err, sizeof(j->err), "HTTP headers exceed 64 KiB");
        return false;
    }

    // Copy header block before consuming from rbuf.
    char *hcopy = (char *)malloc((size_t)hdr_end + 1);
    if (!hcopy) {
        snprintf(j->err, sizeof(j->err), "out of memory");
        return false;
    }
    j->head = hcopy;
    memcpy(hcopy, s->rbuf, (size_t)hdr_end);
    hcopy[hdr_end] = '\0';
    net_rbuf_consume(s, (size_t)hdr_end + 4);
    s->read_state = RT_NET_READ_FAILED; // until the end of the body is known and reached

    NetBuf out;
    nb_init(&j->headers, RT_NET_MAX_HEADER_BYTES * 2);
    nb_init(&j->body, RT_NET_MAX_FRAME_BYTES);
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
    if (!valid || (sp2[8] != '0' && sp2[8] != '1')) {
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
    if (!http_parse_headers_json(hdr_start, hdr_rem, &j->headers, &content_length, &chunked, &is_ws) ||
        (chunked && http10)) {
        snprintf(j->err, sizeof(j->err), "failed to parse HTTP headers");
        goto done;
    }
    is_ws = is_ws && !http10 && method_len == 3 && memcmp(method, "GET", 3) == 0;

    if (s->upload_id == INT64_MAX) {
        snprintf(j->err, sizeof(j->err), "HTTP request sequence exhausted");
        goto done;
    }
    s->upload_id++;
    bool pending = false;
    if (upload_limit) {
        if (content_length > (int64_t)upload_limit) {
            static const char too_large[] = "HTTP/1.1 413 Payload Too Large\r\n"
                                            "Connection: close\r\nContent-Length: 0\r\n\r\n";
            net_write_all(s, (const uint8_t *)too_large, sizeof(too_large) - 1, deadline);
            snprintf(j->err, sizeof(j->err), "HTTP upload exceeds configured limit");
            goto done;
        }
        pending = chunked || content_length > 0;
        s->upload_deadline = deadline;
        s->upload_budget = upload_limit;
        s->upload_left = content_length > 0 ? (size_t)content_length : 0;
        s->upload_chunked = chunked;
        s->upload_chunk_end = false;
        if (pending && !http10 && http_field_has_token(hdr_start, hdr_rem, "expect", "100-continue")) {
            static const char proceed[] = "HTTP/1.1 100 Continue\r\n\r\n";
            if (!net_write_all(s, (const uint8_t *)proceed, sizeof(proceed) - 1, deadline)) {
                snprintf(j->err, sizeof(j->err), "failed to send HTTP 100 Continue");
                goto done;
            }
        }
    } else if (chunked) {
        if (http_read_chunked(s, &j->body, deadline) != 1) {
            snprintf(j->err, sizeof(j->err), "failed reading chunked HTTP body");
            goto done;
        }
    } else if (content_length > 0) {
        if (content_length > RT_NET_MAX_FRAME_BYTES) {
            snprintf(j->err, sizeof(j->err), "HTTP body exceeds 4 MiB");
            goto done;
        }
        if (http_read_body_part(s, &j->body, (size_t)content_length, deadline) != 1) {
            snprintf(j->err, sizeof(j->err), "failed reading HTTP body");
            goto done;
        }
    }
    s->read_state = pending ? RT_NET_READ_HTTP_BODY : RT_NET_READ_OPEN;

    char upload_json[64];
    snprintf(upload_json, sizeof(upload_json), ",\"upload_id\":%" PRId64 "}", s->upload_id);

    built = nb_puts(&out, "{\"method\":") &&
            nb_append_json_str(&out, method, method_len) &&
            nb_puts(&out, ",\"path\":") &&
            nb_append_json_str(&out, path, path_len) &&
            nb_puts(&out, ",\"query\":") &&
            nb_append_json_str(&out, query, query_len) &&
            nb_puts(&out, ",\"headers\":") &&
            nb_append(&out, j->headers.data, j->headers.len) &&
            nb_puts(&out, ",\"body\":") &&
            nb_append_json_str(&out, j->body.data ? (const char *)j->body.data : "", j->body.len) &&
            nb_puts(&out, ",\"is_ws_upgrade\":") &&
            nb_puts(&out, is_ws ? "true" : "false") &&
            nb_puts(&out, upload_limit ? upload_json : "}");
    if (built) {
        j->json = (char *)out.data;
        j->json_len = out.len;
        pthread_mutex_lock(&rt_net_mu);
        if (s->http_parent && !s->http_parent->closing) {
            s->http_active = true;
            s->http_body_complete = !pending;
            s->http10 = http10;
            s->http_head = method_len == 4 && memcmp(method, "HEAD", 4) == 0;
            // HTTP/1.0 is served once. HTTP/1.1 is persistent unless either side closes.
            s->http_keep = !http10 && !http_field_has_token(hdr_start, hdr_rem, "connection", "close");
            s->http_started = s->http_complete = false;
        }
        pthread_mutex_unlock(&rt_net_mu);
    } else {
        s->read_state = RT_NET_READ_FAILED;
        nb_free(&out);
        snprintf(j->err, sizeof(j->err), "HTTP request JSON exceeds 4 MiB");
    }
done:
    return built;
}

V instar_http_read_request(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT) {
        return rt_err(vs("http::read_request expects (handle, timeout_ms)"));
    }
    int64_t limit = n >= 3 && args[2].kind == V_INT ? args[2].i : 0;
    if (limit < 0 || limit > HTTP_UPLOAD_MAX) return rt_err(vs("HTTP upload limit must be 1..64 MiB"));
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));

    HttpReadReqJob *job = (HttpReadReqJob *)calloc(1, sizeof(HttpReadReqJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->op.slot = s;
    rt_hold(http_read_req_cleanup, job);

    int64_t deadline = net_make_deadline(args[1].i);
    int ready = rt_netpoll_lock(&job->op, RT_NET_READ, deadline);
    if (ready == 1) {
        if (s->read_state == RT_NET_READ_OPEN) job->ok = http_read_message(job, deadline, (size_t)limit);
        else snprintf(job->err, sizeof(job->err), RT_NET_ERR_READ_FAILED);
        rt_netpoll_unlock(&job->op);
    } else {
        snprintf(job->err, sizeof(job->err), "%s", ready == 0 ? "timeout" : "socket read failed");
    }
    if (!job->ok) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }
    if (job->eof || s->closing) {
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

V instar_http_read_request_head(int n, V *args) {
    return instar_http_read_request(n, args);
}

V instar_http_read_upload(int n, V *args) {
    if (n != 2 || args[0].kind != V_INT || args[1].kind != V_INT || args[1].i <= 0)
        return rt_err(vs("invalid HTTP upload"));
    int64_t upload_id = args[1].i;
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));
    HttpReadReqJob *job = calloc(1, sizeof(*job));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->op.slot = s;
    rt_hold(http_read_req_cleanup, job);
    nb_init(&job->body, HTTP_UPLOAD_CHUNK);
    int result = -1;
    // Acquire the read lane before accessing the upload's framing state.
    if (rt_netpoll_lock(&job->op, RT_NET_READ, -1) == 1) {
        if (s->upload_id == upload_id) {
            if (s->read_state == RT_NET_READ_OPEN) {
                result = 0;
            } else if (s->read_state == RT_NET_READ_HTTP_BODY) {
                result = rt_netpoll_now_ms() >= s->upload_deadline ? -2 : http_upload_part(s, &job->body);
                if (result < 0) s->read_state = RT_NET_READ_FAILED;
                if (result == 0 || (result == 1 && !s->upload_chunked && s->upload_left == 0)) {
                    s->read_state = RT_NET_READ_OPEN;
                    pthread_mutex_lock(&rt_net_mu);
                    s->http_body_complete = true;
                    pthread_mutex_unlock(&rt_net_mu);
                }
            }
        }
        rt_netpoll_unlock(&job->op);
    }
    V response = result < 0 ? rt_err(vs(result == -2 ? "HTTP upload timed out" : "invalid or oversized HTTP upload")) :
                 result == 0 ? rt_ok(rt_none()) : rt_ok(rt_some(v_bytes(job->body.data, job->body.len)));
    rt_release();
    return response;
}

static const char BAD_EXTRA[] = "extra headers must be whole \"Name: value\" lines without a body length";

// The last line may come without its CRLF.
static bool http_put_extra(NetBuf *out, const char *extra, size_t len, bool skip_connection) {
    if (!skip_connection)
        return len == 0 || (nb_append(out, extra, len) && (extra[len - 1] == '\n' || nb_puts(out, "\r\n")));
    for (size_t pos = 0; pos < len;) {
        const char *field = extra + pos;
        size_t field_len = http_line_len(field, len - pos);
        if (!http_field_is(field, field_len, "connection") &&
            !(nb_append(out, field, field_len) && nb_puts(out, "\r\n"))) return false;
        pos += field_len + 2;
    }
    return true;
}

static void http_close_on_exit(void *ud, V pid, V reason) {
    (void)pid;
    (void)reason;
    net_close_handle((int64_t)(intptr_t)ud);
}

V instar_http_attach(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT || !rt_sched) return vb(false);
    InstarProc *owner = rt_sched->current;
    RtExitHook *hook = rt_add_exit_hook(owner, http_close_on_exit, (void *)(intptr_t)args[1].i);
    if (!hook) return vb(false);
    if (net_http_attach(args[0].i, args[1].i)) return vb(true);
    rt_remove_exit_hook(owner, hook);
    return vb(false);
}

V instar_http_finish(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return vb(false);
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return vb(false);
    pthread_mutex_lock(&rt_net_mu);
    bool reuse = s->http_parent && !s->http_parent->closing && s->http_keep && s->http_complete && s->http_body_complete;
    bool finished = !reuse && s->http_complete;
    if (reuse) s->http_active = false;
    pthread_mutex_unlock(&rt_net_mu);
    if (finished && s->finish_transport) s->finish_transport(s);
    net_release(s);
    return vb(reuse);
}

V instar_http_shutdown(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT || args[1].i < 0)
        return rt_err(vs("HTTP shutdown requires a non-negative timeout"));
    int64_t deadline = net_make_deadline(args[1].i);
    net_http_stop(args[0].i);
    for (;;) {
        int64_t left = deadline - rt_netpoll_now_ms();
        if (!net_http_pending(args[0].i, left <= 0)) return rt_ok(VUNIT);
        if (left <= 0) return rt_err(vs("HTTP shutdown timed out"));
        if (rt_sched && rt_sched->current) (void)rt_sleep(left < 5 ? left : 5);
        else {
            struct timespec pause = {0, 1000000};
            nanosleep(&pause, NULL);
        }
    }
}

bool http_start_stream(int64_t handle, bool allow_http10, bool *http10) {
    RtNetSlot *s = net_acquire(handle);
    if (!s) return false;
    pthread_mutex_lock(&rt_net_mu);
    bool ok = !s->closing && (!s->http_parent ||
              (s->http_active && !s->http_started && !s->http_head && (allow_http10 || !s->http10)));
    if (http10) *http10 = s->http10;
    if (ok && s->http_parent) {
        s->http_started = true;
        s->http_keep = false;
    }
    pthread_mutex_unlock(&rt_net_mu);
    net_release(s);
    return ok;
}

typedef struct HttpSendJob {
    RtNetOp op;
    NetBuf head;
    uint8_t *data;
    char *type, *extra;
    size_t type_len, extra_len;
    char *path, *root, *conditional;
    uint64_t len;
    uint64_t offset;
    size_t read_len;
    int fd;
    int status;
    bool writing;
    bool static_file;
    char etag[128];
} HttpSendJob;

static void http_send_cleanup(void *ud) {
    HttpSendJob *j = ud;
    if (j->writing) (void)shutdown(j->op.slot->fd, SHUT_WR);
    net_op_release(&j->op);
    if (j->fd >= 0) close(j->fd);
    nb_free(&j->head);
    free(j->data);
    free(j->path);
    free(j->root);
    free(j->conditional);
    free(j->type);
    free(j->extra);
    free(j);
}

// Open each segment relative to its already opened parent. The root is resolved
// once by the router; walking it again with O_NOFOLLOW prevents path swaps.
static int http_open_beneath(int dir, char *path, int last_flags) {
    while (*path) {
        char *slash = strchr(path, '/');
        if (slash) *slash = '\0';
        int next = -1;
        if (*path && strcmp(path, ".") && strcmp(path, "..")) {
            int flags = slash ? O_RDONLY | O_DIRECTORY : last_flags;
            next = openat(dir, path, flags | O_NOFOLLOW | O_CLOEXEC);
        }
        if (slash) *slash = '/';
        close(dir);
        if (!slash || next < 0) return next;
        dir = next;
        path = slash + 1;
    }
    return dir;
}

static bool http_etag_matches(const char *list, const char *etag) {
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == '	' || *p == ',') p++;
        if (p[0] == 'W' && p[1] == '/') p += 2;
        const char *start = p;
        if (*p == '"') {
            p++;
            while (*p && *p != '"') p++;
            if (*p) p++;
        }
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '	')) end--;
        if ((end - start == 1 && *start == '*') ||
            ((size_t)(end - start) == strlen(etag) && memcmp(start, etag, end - start) == 0))
            return true;
    }
    return false;
}

static void http_open_file(void *ud) {
    HttpSendJob *j = ud;
    int flags = O_RDONLY | O_NONBLOCK;
    if (j->static_file) {
        int base = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (base >= 0) base = http_open_beneath(base, j->root + 1, O_RDONLY | O_DIRECTORY);
        if (base >= 0) j->fd = http_open_beneath(base, j->path, flags);
    } else {
        j->fd = open(j->path, flags | O_CLOEXEC);
    }
    struct stat st;
    if (j->fd < 0 || fstat(j->fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        if (j->fd >= 0) close(j->fd);
        j->fd = -1;
        if (j->static_file) j->status = 404;
        return;
    }
    j->len = (uint64_t)st.st_size;
    if (!j->static_file) return;
#ifdef __APPLE__
    struct timespec modified = st.st_mtimespec, changed = st.st_ctimespec;
#else
    struct timespec modified = st.st_mtim, changed = st.st_ctim;
#endif
    snprintf(j->etag, sizeof(j->etag), "W/\"%jx-%jx-%jx-%jx-%lx-%jx-%lx\"",
             (uintmax_t)st.st_dev, (uintmax_t)st.st_ino, (uintmax_t)st.st_size,
             (uintmax_t)modified.tv_sec, (unsigned long)modified.tv_nsec,
             (uintmax_t)changed.tv_sec, (unsigned long)changed.tv_nsec);
    if (http_etag_matches(j->conditional, j->etag + 2)) {
        j->status = 304;
        j->len = 0;
    }
}

enum { HTTP_FILE_CHUNK = 64 << 10 };

static void http_read_file_chunk(void *ud) {
    HttpSendJob *j = ud;
    uint64_t left = j->len - j->offset;
    size_t take = left < HTTP_FILE_CHUNK ? (size_t)left : HTTP_FILE_CHUNK;
    ssize_t count;
    do {
        count = pread(j->fd, j->data, take, (off_t)j->offset);
    } while (count < 0 && errno == EINTR);
    j->read_len = count > 0 ? (size_t)count : 0;
}

static bool http_build_head(HttpSendJob *j, bool managed, bool keep, bool http10) {
    NetBuf *out = &j->head;
    char line[192];
    int n = snprintf(line, sizeof(line), "HTTP/1.%d %d %s\r\n", http10 ? 0 : 1,
                     j->status, http_status_text(j->status));
    if (j->status != 204 && j->status != 304)
        n += snprintf(line + n, sizeof(line) - (size_t)n, "Content-Length: %" PRIu64 "\r\n", j->len);
    if (!nb_append(out, line, (size_t)n)) return false;
    if (j->type_len && j->status != 304 && !(j->static_file && j->status == 404) &&
        !(nb_puts(out, "Content-Type: ") && nb_append(out, j->type, j->type_len) && nb_puts(out, "\r\n")))
        return false;
    if (j->etag[0] && !(nb_puts(out, "ETag: ") && nb_puts(out, j->etag) &&
                       nb_puts(out, "\r\nCache-Control: public, max-age=3600\r\n"))) return false;
    bool own_conn = http_has_field(j->extra, j->extra_len, "connection");
    if ((!own_conn || managed) &&
        !nb_puts(out, keep ? "Connection: keep-alive\r\n" : "Connection: close\r\n")) return false;
    return http_put_extra(out, j->extra, j->extra_len, managed) && nb_puts(out, "\r\n");
}

static V http_send_run(HttpSendJob *j) {
    RtNetSlot *s = j->op.slot;
    int64_t deadline = net_make_deadline(30000);
    if (rt_netpoll_lock(&j->op, RT_NET_WRITE, deadline) != 1) return rt_err(vs("socket write failed"));

    pthread_mutex_lock(&rt_net_mu);
    bool managed = s->http_parent != NULL;
    bool allowed = !s->closing && (!managed || (s->http_active && !s->http_started));
    bool keep = managed && !s->http_parent->closing && s->http_keep && s->http_body_complete &&
                !http_field_has_token(j->extra, j->extra_len, "connection", "close");
    bool head_only = managed && s->http_head;
    bool http10 = managed && s->http10;
    if (allowed && managed) {
        s->http_started = true;
        s->http_keep = keep;
    }
    pthread_mutex_unlock(&rt_net_mu);
    if (!allowed) return rt_err(vs("HTTP response already started or connection closed"));
    if (!http_build_head(j, managed, keep, http10)) return rt_err(vs("HTTP response headers exceed limit"));

    j->writing = true;
    bool ok = net_write_all(s, j->head.data, j->head.len, deadline);
    if (ok && !head_only && j->len > 0) {
        if (j->fd < 0) {
            ok = net_write_all(s, j->data, (size_t)j->len, deadline);
        } else {
            while (ok && j->offset < j->len) {
                if (!rt_dirty_submit_owned(http_read_file_chunk, http_send_cleanup, j))
                    return rt_err(vs("dirty pool overloaded"));
                ok = j->read_len > 0 && net_write_all(s, j->data, j->read_len, deadline);
                j->offset += j->read_len;
            }
        }
    }
    if (!ok) return rt_err(vs("HTTP response write failed"));
    j->writing = false;
    pthread_mutex_lock(&rt_net_mu);
    s->http_complete = true;
    pthread_mutex_unlock(&rt_net_mu);
    return rt_ok(VUNIT);
}

static V http_send(int64_t handle, int64_t status, V type, V extra, V body, V path, V root, V conditional) {
    if (status < 200 || status > 599) return rt_err(vs("HTTP status must be 200 to 599"));
    size_t type_len = (size_t)size(type), extra_len = (size_t)size(extra);
    size_t body_len = body.kind == V_UNIT ? 0 : (size_t)size(body);
    const char *ctype = str(type), *headers = str(extra);
    if (type_len > RT_NET_MAX_HEADER_BYTES || extra_len > RT_NET_MAX_HEADER_BYTES ||
        (body.kind == V_STRING && body_len > RT_NET_MAX_FRAME_BYTES))
        return rt_err(vs("HTTP response exceeds size limit"));
    if (memchr(ctype, '\r', type_len) || memchr(ctype, '\n', type_len) || memchr(ctype, '\0', type_len))
        return rt_err(vs("content_type contains CR/LF or NUL"));
    if ((status == 204 || status == 304) && body_len > 0)
        return rt_err(vs("HTTP status 204 and 304 have no body"));
    if (extra_len > 0 && !http_extra_headers_ok(headers, extra_len)) return rt_err(vs(BAD_EXTRA));
    bool file = path.kind == V_STRING, static_file = root.kind == V_STRING;
    if (file && (!rt_c_string(path) || (static_file && (!rt_c_string(root) || str(root)[0] != '/' ||
                                                        !rt_c_string(conditional)))))
        return rt_err(vs("invalid file path"));

    RtNetSlot *s = net_acquire(handle);
    if (!s) return rt_err(vs("invalid or closed socket handle"));
    HttpSendJob *j = calloc(1, sizeof(*j));
    if (!j) { net_release(s); return rt_err(vs("out of memory")); }
    *j = (HttpSendJob){.op.slot = s, .len = body_len,
                       .type_len = type_len, .extra_len = extra_len, .fd = -1,
                       .status = (int)status, .static_file = static_file};
    nb_init(&j->head, RT_NET_MAX_HEADER_BYTES);
    rt_hold(http_send_cleanup, j);
    j->type = strndup(ctype, type_len);
    j->extra = strndup(headers, extra_len);
    if (!j->type || !j->extra) { rt_release(); return rt_err(vs("out of memory")); }
    if (file || body_len > 0) {
        j->data = malloc(file ? HTTP_FILE_CHUNK : body_len);
        if (!j->data) { rt_release(); return rt_err(vs("out of memory")); }
    }
    if (file) {
        j->path = strdup(str(path));
        if (static_file) {
            j->root = strdup(str(root));
            j->conditional = strdup(str(conditional));
        }
        if (!j->path || (static_file && (!j->root || !j->conditional))) {
            rt_release();
            return rt_err(vs("out of memory"));
        }
        if (!rt_dirty_submit_owned(http_open_file, http_send_cleanup, j))
            return rt_err(vs("dirty pool overloaded"));
        if (j->fd < 0 && !static_file) { rt_release(); return rt_err(vs("could not open regular HTTP file")); }
    } else if (body_len > 0) {
        memcpy(j->data, str(body), body_len);
    }
    V result = http_send_run(j);
    rt_release();
    return result;
}

V instar_http_send_response(int n, V *args) {
    if (n < 5 || args[0].kind != V_INT || args[1].kind != V_INT ||
        args[2].kind != V_STRING || args[3].kind != V_STRING ||
        (args[4].kind != V_STRING && args[4].kind != V_BYTES)) {
        return rt_err(vs("http::send expects (handle, status, content_type, extra_headers, body)"));
    }
    return http_send(args[0].i, args[1].i, args[2], args[3], args[4], VUNIT, VUNIT, VUNIT);
}

V instar_http_send_bytes(int n, V *args) {
    return instar_http_send_response(n, args);
}

V instar_http_send_file(int n, V *args) {
    if (n < 4 || args[0].kind != V_INT || args[1].kind != V_STRING ||
        args[2].kind != V_STRING || args[3].kind != V_STRING)
        return rt_err(vs("http::send_file expects (handle, path, content_type, extra_headers)"));
    return http_send(args[0].i, 200, args[2], args[3], VUNIT, args[1], VUNIT, VUNIT);
}

V instar_web_send_static(int n, V *args) {
    if (n < 6 || args[0].kind != V_INT || args[1].kind != V_STRING || args[2].kind != V_STRING ||
        args[3].kind != V_STRING || args[4].kind != V_STRING || args[5].kind != V_STRING)
        return rt_err(vs("invalid static file response"));
    return http_send(args[0].i, 200, args[3], args[5], VUNIT, args[2], args[1], args[4]);
}

typedef struct HttpRootJob {
    char *path;
    char *resolved;
} HttpRootJob;

static void http_root_cleanup(void *ud) {
    HttpRootJob *j = ud;
    free(j->path);
    free(j->resolved);
    free(j);
}

static void http_root_worker(void *ud) {
    HttpRootJob *j = ud;
    j->resolved = realpath(j->path, NULL);
}

V instar_web_static_root(int n, V *args) {
    if (n < 1 || args[0].kind != V_STRING || !rt_c_string(args[0]))
        return rt_err(vs("invalid static root"));
    HttpRootJob *j = calloc(1, sizeof(*j));
    if (!j) return rt_err(vs("out of memory"));
    j->path = strdup(str(args[0]));
    if (!j->path) { free(j); return rt_err(vs("out of memory")); }
    if (!rt_dirty_submit_owned(http_root_worker, http_root_cleanup, j))
        return rt_err(vs("dirty pool overloaded"));
    V result = j->resolved ? rt_ok(vs(j->resolved)) : rt_err(vs("could not resolve static root"));
    rt_release();
    return result;
}

V instar_http_sse_start(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_STRING) {
        return rt_err(vs("http::sse_start expects (handle, extra_headers)"));
    }
    const char *extra = str(args[1]);
    size_t extra_len = (size_t)size(args[1]);
    if (extra_len > RT_NET_MAX_HEADER_BYTES) return rt_err(vs("extra headers too large"));
    if (extra_len > 0 && !http_extra_headers_ok(extra, extra_len)) return rt_err(vs(BAD_EXTRA));

    bool http10;
    if (!http_start_stream(args[0].i, true, &http10))
        return rt_err(vs("cannot start SSE on this connection"));
    NetBuf out;
    nb_init(&out, RT_NET_MAX_HEADER_BYTES + 256);
    bool ok = nb_puts(&out, http10 ? "HTTP/1.0 200 OK\r\n" : "HTTP/1.1 200 OK\r\n") &&
              nb_puts(&out, "Content-Type: text/event-stream\r\n"
                            "Cache-Control: no-cache\r\n"
                            "Connection: close\r\n") &&
              http_put_extra(&out, extra, extra_len, true) &&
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

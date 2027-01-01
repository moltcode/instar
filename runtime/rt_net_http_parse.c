#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_http_internal.h"
#include "rt_net_ws_internal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

ssize_t find_crlfcrlf(const uint8_t *buf, size_t len) {
    if (len < 4) return -1;
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return (ssize_t)i;
        }
    }
    return -1;
}

static bool ascii_ieq(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    }
    return true;
}

// Whether a comma-separated header value names `token`.
static bool http_list_has(const char *val, size_t len, const char *token) {
    for (size_t start = 0, i = 0; i <= len; i++) {
        if (i < len && val[i] != ',') continue;
        size_t from = start, to = i;
        while (from < to && (val[from] == ' ' || val[from] == '\t')) from++;
        while (to > from && (val[to - 1] == ' ' || val[to - 1] == '\t')) to--;
        if (ascii_ieq(val + from, to - from, token)) return true;
        start = i + 1;
    }
    return false;
}

// RFC 9110 token: the only bytes allowed in a method or a header name.
bool http_token(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && (c == '\0' || !strchr("!#$%&'*+-.^_`|~", c))) return false;
    }
    return len > 0;
}

// Wait for one CRLF-terminated line at the start of rbuf (caller holds the read lane).
// Returns its length and leaves it unread, -2 on timeout or -1 on other failures.
static ssize_t http_peek_line(RtNetSlot *s, size_t max, int64_t deadline_ms) {
    size_t i = 0;
    for (;;) {
        for (; i + 1 < s->rlen; i++) {
            if (s->rbuf[i] == '\r' && s->rbuf[i + 1] == '\n') return i <= max ? (ssize_t)i : -1;
        }
        if (s->rlen > max + 2) return -1;
        ssize_t read = net_rbuf_fill(s, deadline_ms);
        if (read <= 0) return read == 0 ? -1 : read;
    }
}

// chunk-size [ ";" extension ]. Anything else could be framed differently by another
// HTTP peer on the same connection, so it is an error.
static bool http_chunk_size(const uint8_t *line, size_t len, size_t limit, size_t *out) {
    size_t n = 0, i = 0;
    for (; i < len && isxdigit(line[i]); i++) {
        int c = tolower(line[i]);
        n = n * 16 + (size_t)(c <= '9' ? c - '0' : c - 'a' + 10);
        if (n > limit) return false;
    }
    if (i == 0) return false;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i < len && line[i] != ';') return false;
    for (; i < len; i++) {
        if (line[i] == '\r' || line[i] == '\n' || line[i] == '\0') return false;
    }
    *out = n;
    return true;
}

// "name: value" with nothing in it that another peer would take for the end of the line.
// Returns the length of the name, or 0 when the line is malformed.
static size_t http_field_name(const char *line, size_t len) {
    const char *colon = (const char *)memchr(line, ':', len);
    size_t klen = colon ? (size_t)(colon - line) : 0;
    if (!http_token(line, klen) || memchr(line, '\r', len) || memchr(line, '\n', len) || memchr(line, '\0', len))
        return 0;
    return klen;
}

int http_read_body_part(RtNetSlot *s, NetBuf *out, size_t len, int64_t deadline) {
    if (!nb_reserve(out, len)) return -1;
    while (len > 0) {
        size_t take = len > 65536 ? 65536 : len;
        int read = net_read_exact(s, out->data + out->len, take, deadline, false);
        if (read != 1) return read;
        out->len += take;
        len -= take;
    }
    out->data[out->len] = '\0';
    return 1;
}

// Discard trailer fields up to the empty line that ends the message.
static int http_read_trailers(RtNetSlot *s, int64_t deadline) {
    size_t trailers = 0;
    ssize_t line;
    while ((line = http_peek_line(s, RT_NET_MAX_HEADER_BYTES, deadline)) > 0) {
        trailers += (size_t)line + 2;
        if (trailers > RT_NET_MAX_HEADER_BYTES ||
            http_field_name((const char *)s->rbuf, (size_t)line) == 0) return -1;
        net_rbuf_consume(s, (size_t)line + 2);
    }
    if (line < 0) return (int)line;
    net_rbuf_consume(s, 2);
    return 1;
}

static int http_next_chunk(RtNetSlot *s, int64_t deadline, size_t limit, size_t *size) {
    ssize_t line = http_peek_line(s, 1024, deadline);
    if (line < 0) return (int)line;
    if (!http_chunk_size(s->rbuf, (size_t)line, limit, size)) return -1;
    net_rbuf_consume(s, (size_t)line + 2);
    return *size == 0 ? http_read_trailers(s, deadline) : 1;
}

static int http_end_chunk(RtNetSlot *s, int64_t deadline) {
    uint8_t crlf[2];
    int read = net_read_exact(s, crlf, sizeof(crlf), deadline, false);
    if (read != 1) return read;
    return crlf[0] == '\r' && crlf[1] == '\n' ? 1 : -1;
}

int http_upload_part(RtNetSlot *s, NetBuf *out) {
    int64_t deadline = s->upload_deadline;
    if (s->upload_left == 0 && s->upload_chunked) {
        if (s->upload_chunk_end) {
            int end = http_end_chunk(s, deadline);
            if (end != 1) return end;
        }
        int next = http_next_chunk(s, deadline, s->upload_budget, &s->upload_left);
        if (next != 1) return next;
        s->upload_budget -= s->upload_left;
        s->upload_chunk_end = s->upload_left != 0;
    }
    size_t take = s->upload_left > HTTP_UPLOAD_CHUNK ? HTTP_UPLOAD_CHUNK : s->upload_left;
    if (!take) return 0;
    int read = http_read_body_part(s, out, take, deadline);
    if (read == 1) s->upload_left -= take;
    return read;
}

// Read chunked transfer body into `body_out` (caller holds the read lane).
int http_read_chunked(RtNetSlot *s, NetBuf *body_out, int64_t deadline_ms) {
    for (;;) {
        size_t chunk_sz;
        int next = http_next_chunk(s, deadline_ms, body_out->limit - body_out->len, &chunk_sz);
        if (next != 1 || chunk_sz == 0) return next;
        int read = http_read_body_part(s, body_out, chunk_sz, deadline_ms);
        if (read != 1) return read;

        read = http_end_chunk(s, deadline_ms);
        if (read != 1) return read;
    }
}

// Content-Length is digits only. Repeats must agree: two lengths mean two different ends of
// the message, which is how a request is smuggled past a proxy.
static bool http_content_length(const char *val, size_t len, int64_t *out) {
    int64_t n = 0;
    if (len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        if (val[i] < '0' || val[i] > '9' || n > (INT64_MAX - 9) / 10) return false;
        n = n * 10 + (val[i] - '0');
    }
    if (*out >= 0 && *out != n) return false;
    *out = n;
    return true;
}

// "HTTP/1.x SP 3DIGIT", then the end of the line or " reason". `len` stops before the CRLF.
// Returns the status, or -1 when the line is anything else.
int http_status_line(const char *line, size_t len) {
    if (len < 12 || memcmp(line, "HTTP/1.", 7) != 0 || !isdigit((unsigned char)line[7]) || line[8] != ' ')
        return -1;
    int status = 0;
    for (int i = 9; i < 12; i++) {
        if (!isdigit((unsigned char)line[i])) return -1;
        status = status * 10 + (line[i] - '0');
    }
    if (len > 12 && line[12] != ' ') return -1;
    for (size_t i = 12; i < len; i++) {
        unsigned char c = (unsigned char)line[i];
        if ((c < ' ' && c != '\t') || c == 0x7F) return -1;
    }
    return status >= 100 && status <= 599 ? status : -1;
}

// The length of the first line of a header block. The last line has no CRLF of its own.
size_t http_line_len(const char *block, size_t len) {
    for (size_t i = 0; i + 1 < len; i++) {
        if (block[i] == '\r' && block[i + 1] == '\n') return i;
    }
    return len;
}

// Parse HTTP header block into JSON object of lowercased header keys -> values. A repeated
// name keeps its first value. Also extracts content_length, chunked, and is_ws_upgrade flags.
// is_ws takes all that RFC 6455 asks of the headers, because a proxy that asks for more than we
// do would go on reading HTTP on a connection that has become a WebSocket.
// False means the block is malformed or its body has no single, certain length.
bool http_parse_headers_json(const char *hdr_block, size_t hdr_len, NetBuf *hdrs_json,
                                    int64_t *content_length, bool *chunked, bool *is_ws) {
    enum { MAX_FIELDS = 1024 };
    *content_length = -1;
    *chunked = false;
    *is_ws = false;
    bool has_upgrade_ws = false, has_conn_upgrade = false, has_ws_key = false, has_ws_13 = false;

    if (!nb_putc(hdrs_json, '{')) return false;
    // lm_json_decode rejects duplicate object keys, so remember every name already written.
    char **seen = (char **)calloc(MAX_FIELDS, sizeof(char *));
    int seen_n = 0;
    bool ok = seen != NULL;

    size_t pos = 0;
    while (ok && pos < hdr_len) {
        // Only CRLF ends a line. A peer that also splits on a lone CR or LF would see a
        // header here that this parser doesn't, so either one inside a line is an error.
        const char *line = hdr_block + pos;
        size_t line_len = http_line_len(line, hdr_len - pos);
        pos = pos + line_len < hdr_len ? pos + line_len + 2 : hdr_len;

        size_t klen = http_field_name(line, line_len);
        if (klen == 0) {
            ok = false;
            break;
        }
        if (klen > 128) continue;

        const char *val = line + klen + 1;
        size_t vlen = line_len - (size_t)(val - line);
        while (vlen > 0 && (*val == ' ' || *val == '\t')) { val++; vlen--; }
        while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;

        char lkey[129];
        for (size_t i = 0; i < klen; i++) lkey[i] = (char)tolower((unsigned char)line[i]);
        lkey[klen] = '\0';

        if (strcmp(lkey, "content-length") == 0) {
            ok = http_content_length(val, vlen, content_length);
        } else if (strcmp(lkey, "transfer-encoding") == 0) {
            // chunked is the only coding this parser can undo.
            ok = !*chunked && ascii_ieq(val, vlen, "chunked");
            *chunked = true;
        } else if (strcmp(lkey, "upgrade") == 0) {
            if (ascii_ieq(val, vlen, "websocket")) has_upgrade_ws = true;
        } else if (strcmp(lkey, "sec-websocket-key") == 0) {
            if (ws_key_ok(val, vlen)) has_ws_key = true;
        } else if (strcmp(lkey, "sec-websocket-version") == 0) {
            if (ascii_ieq(val, vlen, "13")) has_ws_13 = true;
        } else if (strcmp(lkey, "connection") == 0) {
            if (http_list_has(val, vlen, "upgrade")) has_conn_upgrade = true;
        }
        if (!ok) break;

        bool dup = false;
        for (int i = 0; i < seen_n && !dup; i++) dup = strcmp(seen[i], lkey) == 0;
        // Routing and authentication fields require a single value.
        if (dup && (strcmp(lkey, "host") == 0 || strcmp(lkey, "origin") == 0 ||
                    strcmp(lkey, "authorization") == 0 || strcmp(lkey, "x-csrf-token") == 0)) ok = false;
        if (dup) continue;
        ok = seen_n < MAX_FIELDS && (seen[seen_n] = strdup(lkey)) != NULL &&
             (seen_n == 0 || nb_putc(hdrs_json, ',')) &&
             nb_append_json_str(hdrs_json, lkey, klen) && nb_putc(hdrs_json, ':') &&
             nb_append_json_str(hdrs_json, val, vlen);
        if (seen_n < MAX_FIELDS) seen_n++;
    }
    for (int i = 0; i < seen_n; i++) free(seen[i]);
    free(seen);
    *is_ws = has_upgrade_ws && has_conn_upgrade && has_ws_key && has_ws_13;
    // With both, a peer that trusts the other one sees a different end of the message.
    if (*chunked && *content_length >= 0) ok = false;
    return ok && nb_putc(hdrs_json, '}');
}

bool http_field_is(const char *line, size_t len, const char *name) {
    return ascii_ieq(line, http_field_name(line, len), name);
}

bool http_field_has_token(const char *block, size_t len, const char *name, const char *token) {
    for (size_t pos = 0; pos < len;) {
        const char *line = block + pos;
        size_t len_line = http_line_len(line, len - pos);
        size_t key_len = http_field_name(line, len_line);
        if (ascii_ieq(line, key_len, name) &&
            http_list_has(line + key_len + 1, len_line - key_len - 1, token)) return true;
        pos += len_line + 2;
    }
    return false;
}

// Whether a header block that http_extra_headers_ok accepted has a line for `name`.
bool http_has_field(const char *block, size_t len, const char *name) {
    while (len > 0) {
        size_t line = http_line_len(block, len);
        if (ascii_ieq(block, http_field_name(block, line), name)) return true;
        size_t skip = line < len ? line + 2 : len;
        block += skip;
        len -= skip;
    }
    return false;
}

// Header lines that a program adds to a message. They must be whole lines, and the body
// length is not theirs to set, because the runtime writes it.
bool http_extra_headers_ok(const char *block, size_t len) {
    if (len >= 2 && block[len - 2] == '\r' && block[len - 1] == '\n') len -= 2;
    // An empty line, here or last, would end the headers.
    if (len == 0 || (len >= 2 && block[len - 2] == '\r' && block[len - 1] == '\n')) return false;
    NetBuf json;
    nb_init(&json, RT_NET_MAX_HEADER_BYTES * 8);
    int64_t content_length;
    bool chunked, is_ws;
    bool ok = http_parse_headers_json(block, len, &json, &content_length, &chunked, &is_ws) &&
              content_length < 0 && !chunked;
    nb_free(&json);
    return ok;
}

// "Host: name:port", with an IPv6 address in brackets.
bool http_put_host(NetBuf *b, const char *host, int port) {
    char tail[16];
    snprintf(tail, sizeof(tail), ":%d\r\n", port);
    bool v6 = strchr(host, ':') != NULL;
    return nb_puts(b, v6 ? "Host: [" : "Host: ") && nb_puts(b, host) && nb_puts(b, v6 ? "]" : "") &&
           nb_puts(b, tail);
}

bool http_parse_url(const char *url, size_t len, const char *expect_scheme, int default_port,
                    char host_out[256], int *port_out, char **target_out, char *err, size_t err_cap) {
    size_t slen = strlen(expect_scheme);
    if (strncmp(url, expect_scheme, slen) != 0) {
        snprintf(err, err_cap, "URL must start with %s", expect_scheme);
        return false;
    }
    // The target goes on the request line as is. A space or line break there would end it
    // early and let the rest of the URL add headers or a second request.
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= ' ' || c == 0x7F || c == '\\') {
            snprintf(err, err_cap, "URL contains a space, backslash or control character");
            return false;
        }
    }
    const char *p = url + slen;
    const char *host_end = p + strcspn(p, "/?#");
    const char *end = host_end + strcspn(host_end, "#"); // a fragment never goes on the wire

    const char *host_start = p;
    const char *colon = NULL;
    if (*host_start == '[') {
        const char *rb = strchr(host_start, ']');
        if (!rb || rb >= host_end || (rb + 1 < host_end && rb[1] != ':')) {
            snprintf(err, err_cap, "invalid IPv6 host");
            return false;
        }
        size_t hlen = (size_t)(rb - host_start - 1);
        if (hlen == 0 || hlen >= 256) { snprintf(err, err_cap, "invalid host"); return false; }
        memcpy(host_out, host_start + 1, hlen);
        host_out[hlen] = '\0';
        if (rb + 1 < host_end) colon = rb + 1;
    } else {
        colon = (const char *)memchr(host_start, ':', (size_t)(host_end - host_start));
        size_t hlen = (size_t)((colon ? colon : host_end) - host_start);
        if (hlen == 0 || hlen >= 256) { snprintf(err, err_cap, "invalid host"); return false; }
        memcpy(host_out, host_start, hlen);
        host_out[hlen] = '\0';
    }
    if (memchr(p, '@', (size_t)(host_end - p))) {
        snprintf(err, err_cap, "HTTP URLs do not accept user information");
        return false;
    }
    if (colon) {
        int port = 0;
        for (const char *c = colon + 1; c < host_end && port <= 65535; c++) {
            port = (*c >= '0' && *c <= '9') ? port * 10 + (*c - '0') : 65536;
        }
        if (port <= 0 || port > 65535) { snprintf(err, err_cap, "invalid port in URL"); return false; }
        *port_out = port;
    } else {
        *port_out = default_port;
    }

    // "http://host?q" has no path, so its target is "/?q".
    size_t tlen = (size_t)(end - host_end);
    bool rooted = *host_end == '/';
    char *target = (char *)malloc(tlen + 2);
    if (!target) { snprintf(err, err_cap, "out of memory"); return false; }
    target[0] = '/';
    memcpy(target + (rooted ? 0 : 1), host_end, tlen);
    target[tlen + (rooted ? 0 : 1)] = '\0';
    *target_out = target;
    return true;
}

bool parse_url_parts(V url_v, const char *scheme, int port, char host[256],
                     int *port_out, char **target, char *err, size_t err_cap) {
    return http_parse_url(str(url_v), (size_t)size(url_v), scheme, port, host, port_out, target, err, err_cap);
}

// `own_host` turns true when the caller names the Host, which then replaces ours.
char *headers_map_to_wire(V map, bool *own_host, char *err, size_t err_cap) {
    *own_host = false;
    if (map.kind != V_MAP) {
        snprintf(err, err_cap, "headers must be Map<String, String>");
        return NULL;
    }
    NetBuf b;
    nb_init(&b, RT_NET_MAX_HEADER_BYTES);
    map = lm_map_pairs(map);
    int total = size(map);
    for (int i = 0; i < total; i += 2) {
        V k = at(map, i);
        V v = at(map, i + 1);
        if (k.kind != V_STRING || v.kind != V_STRING) {
            nb_free(&b);
            snprintf(err, err_cap, "header keys and values must be Strings");
            return NULL;
        }
        const char *ks = str(k), *vs_ = str(v);
        size_t kl = (size_t)size(k), vl = (size_t)size(v);
        if (!http_token(ks, kl)) {
            nb_free(&b);
            snprintf(err, err_cap, "invalid header name");
            return NULL;
        }
        if (memchr(vs_, '\r', vl) || memchr(vs_, '\n', vl) || memchr(vs_, '\0', vl)) {
            nb_free(&b);
            snprintf(err, err_cap, "header contains CR/LF or NUL");
            return NULL;
        }
        if (ascii_ieq(ks, kl, "host")) {
            if (*own_host) {
                nb_free(&b);
                snprintf(err, err_cap, "two Host headers");
                return NULL;
            }
            *own_host = true;
        }
        if (!nb_append(&b, ks, kl) || !nb_puts(&b, ": ") ||
            !nb_append(&b, vs_, vl) || !nb_puts(&b, "\r\n")) {
            nb_free(&b);
            snprintf(err, err_cap, "headers exceed 64 KiB");
            return NULL;
        }
    }
    if (!b.data) return strdup("");
    if (!http_extra_headers_ok((const char *)b.data, b.len)) {
        nb_free(&b);
        snprintf(err, err_cap, "Content-Length and Transfer-Encoding are set from the body");
        return NULL;
    }
    return (char *)b.data;
}

bool http_is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

static bool http_location(const char *p, size_t len, char *value, size_t cap) {
    value[0] = '\0';
    bool seen = false;
    while (len) {
        size_t line = http_line_len(p, len);
        if (http_field_is(p, line, "location")) {
            if (seen) return false;
            seen = true;
            const char *start = p + http_field_name(p, line) + 1, *end = p + line;
            while (start < end && (*start == ' ' || *start == '\t')) start++;
            while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
            if ((size_t)(end - start) >= cap) return false;
            memcpy(value, start, (size_t)(end - start));
            value[end - start] = '\0';
        }
        size_t step = line < len ? line + 2 : len;
        p += step;
        len -= step;
    }
    return true;
}

static bool http_read_one_head(RtNetSlot *s, int64_t deadline, HttpHead *head,
                               char *location, size_t location_cap, char *err, size_t err_cap) {
    ssize_t end;
    while ((end = find_crlfcrlf(s->rbuf, s->rlen)) < 0) {
        ssize_t r = s->rlen >= RT_NET_MAX_HEADER_BYTES ? -3 : net_rbuf_fill(s, deadline);
        if (r > 0) continue;
        snprintf(err, err_cap, "%s", r == -3 ? "HTTP response headers exceed 64 KiB"
                                     : r == -2 ? "timeout" : "HTTP response read failed");
        return false;
    }
    if (end > RT_NET_MAX_HEADER_BYTES) {
        snprintf(err, err_cap, "HTTP response headers exceed 64 KiB");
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
    head->persistent = block[7] == '1' && !http_field_has_token(block + skip, len - skip, "connection", "close");
    if (location && http_is_redirect(head->status) &&
        !http_location(block + skip, len - skip, location, location_cap)) {
        nb_free(&head->headers);
        snprintf(err, err_cap, "invalid or oversized HTTP redirect location");
        return false;
    }
    head->websocket_upgrade = head->status == 101 && block[7] == '1' &&
        http_field_has_token(block + skip, len - skip, "upgrade", "websocket") &&
        http_field_has_token(block + skip, len - skip, "connection", "upgrade") &&
        !http_has_field(block + skip, len - skip, "sec-websocket-extensions");
    net_rbuf_consume(s, len + 4);
    return true;
}

// Read the head of the final response. Interim ones such as 103 Early Hints come before it and
// have no body. 101 is final, because the connection then stops being HTTP.
bool http_read_response_head(RtNetSlot *s, int64_t deadline, HttpHead *head,
                               char *location, size_t location_cap, char *err, size_t err_cap) {
    if (location) location[0] = '\0';
    for (int interim = 0; interim < 16; interim++) {
        if (!http_read_one_head(s, deadline, head, location, location_cap, err, err_cap)) return false;
        if (head->status >= 200 || head->status == 101) return true;
        nb_free(&head->headers);
    }
    snprintf(err, err_cap, "too many interim HTTP responses");
    return false;
}

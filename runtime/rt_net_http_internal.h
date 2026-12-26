#ifndef INSTAR_RT_NET_HTTP_INTERNAL_H
#define INSTAR_RT_NET_HTTP_INTERNAL_H

#include "rt_net_internal.h"

enum { RT_NET_MAX_HEADER_BYTES = 64 << 10 };

ssize_t find_crlfcrlf(const uint8_t *buf, size_t len);
bool http_token(const char *s, size_t len);
// Returns 1 on success, -2 on timeout and -1 on other failures.
int http_read_chunked(RtNetSlot *s, NetBuf *body_out, int64_t deadline_ms);
bool http_parse_headers_json(const char *hdr_block, size_t hdr_len, NetBuf *hdrs_json,
                             int64_t *content_length, bool *chunked, bool *is_ws);
bool parse_url_parts(V url_v, const char *expect_scheme, int default_port,
                     char host_out[256], int *port_out, char **target_out,
                     char *err, size_t err_cap);
char *headers_map_to_wire(V map, bool *own_host, char *err, size_t err_cap);
int http_status_line(const char *line, size_t len);
size_t http_line_len(const char *block, size_t len);
bool http_has_field(const char *block, size_t len, const char *name);
bool http_extra_headers_ok(const char *block, size_t len);
bool http_put_host(NetBuf *b, const char *host, int port);

typedef struct HttpHead {
    int status;
    int64_t content_length; // -1 when the response names none
    bool chunked;
    NetBuf headers; // JSON object
} HttpHead;
// On success the caller frees head->headers.
bool http_read_response_head(RtNetSlot *s, int64_t deadline, HttpHead *head, char *err, size_t err_cap);

#endif

#ifndef INSTAR_RT_NET_HTTP_INTERNAL_H
#define INSTAR_RT_NET_HTTP_INTERNAL_H

#include "rt_net_internal.h"

enum { RT_NET_MAX_HEADER_BYTES = 64 << 10, HTTP_UPLOAD_CHUNK = 64 << 10, HTTP_UPLOAD_MAX = 64 << 20 };

ssize_t find_crlfcrlf(const uint8_t *buf, size_t len);
bool http_is_redirect(int status);
bool http_token(const char *s, size_t len);
// Append an exact body part in bounded reads. Returns 1, -2 on timeout or -1 on error.
int http_read_body_part(RtNetSlot *s, NetBuf *out, size_t len, int64_t deadline);
// Returns 1 on success, -2 on timeout and -1 on other failures.
int http_read_chunked(RtNetSlot *s, NetBuf *body_out, int64_t deadline_ms);
// Returns 1 after one body chunk, 0 at end, or a negative read error.
int http_upload_part(RtNetSlot *s, NetBuf *out);
bool http_parse_headers_json(const char *hdr_block, size_t hdr_len, NetBuf *hdrs_json,
                             int64_t *content_length, bool *chunked, bool *is_ws);
bool parse_url_parts(V url_v, const char *expect_scheme, int default_port,
                     char host_out[256], int *port_out, char **target_out,
                     char *err, size_t err_cap);
bool http_parse_url(const char *url, size_t len, const char *expect_scheme, int default_port,
                    char host_out[256], int *port_out, char **target_out, char *err, size_t err_cap);
void http_client_close(RtNetSlot *s);
bool http_idle_take(const char *host, int port, bool tls, RtNetSlot *s);
void http_idle_put(const char *host, int port, bool tls, RtNetSlot *s);
char *headers_map_to_wire(V map, bool *own_host, char *err, size_t err_cap);
int http_status_line(const char *line, size_t len);
size_t http_line_len(const char *block, size_t len);
bool http_field_is(const char *line, size_t len, const char *name);
bool http_field_has_token(const char *block, size_t len, const char *name, const char *token);
bool http_has_field(const char *block, size_t len, const char *name);
bool http_extra_headers_ok(const char *block, size_t len);
bool http_start_stream(int64_t handle, bool allow_http10, bool *http10);
typedef bool (*NetOpenTransport)(RtNetSlot *, const char *, int64_t, char *, size_t);
V net_ws_connect(int n, V *args, NetOpenTransport open_transport);
bool http_put_host(NetBuf *b, const char *host, int port);

typedef struct HttpHead {
    int status;
    int64_t content_length; // -1 when the response names none
    bool chunked;
    bool websocket_upgrade;
    bool persistent;
    NetBuf headers; // JSON object
} HttpHead;
// On success the caller frees head->headers.
bool http_read_response_head(RtNetSlot *s, int64_t deadline, HttpHead *head,
                             char *location, size_t location_cap, char *err, size_t err_cap);

#endif

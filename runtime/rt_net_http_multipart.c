#include "rt_net_http_internal.h"
#include "../utf8.h"
#include <string.h>
#include <strings.h>

enum { MULTIPART_HEADER_MAX = 8192, MULTIPART_VALUE_MAX = 255 };

typedef struct MpValue {
    char data[MULTIPART_VALUE_MAX + 1];
    size_t len;
    bool seen;
} MpValue;

static const char *mp_ows(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    return p;
}

static bool mp_equals(const char *p, size_t len, const char *value) {
    return len == strlen(value) && strncasecmp(p, value, len) == 0;
}

static bool mp_value(const char **cursor, const char *end, MpValue *out) {
    const char *p = *cursor;
    bool quoted = *p == '"';
    if (quoted) p++;
    const char *start = p;
    while (p < end && (quoted ? *p != '"' : *p != ';' && *p != ' ' && *p != '\t')) {
        unsigned char ch = (unsigned char)*p++;
        // Preserve a literal path separator from user agents that send one.
        if (quoted && ch == '\\' && p < end && (*p == '"' || *p == '\\')) ch = (unsigned char)*p++;
        if (ch < 32 || ch == 127 || out->len >= MULTIPART_VALUE_MAX) return false;
        out->data[out->len++] = (char)ch;
    }
    if (quoted) {
        if (p == end || *p != '"') return false;
        p++;
    } else if (!http_token(start, (size_t)(p - start))) return false;
    out->seen = true;
    *cursor = mp_ows(p, end);
    return instar_valid_utf8((const unsigned char *)out->data, out->len);
}

static bool mp_parameters(const char *p, size_t len, const char *kind,
                          MpValue *boundary, MpValue *name, MpValue *filename) {
    const char *end = p + len;
    p = mp_ows(p, end);
    const char *type = p;
    while (p < end && *p != ';' && *p != ' ' && *p != '\t') p++;
    if (!mp_equals(type, (size_t)(p - type), kind)) return false;
    p = mp_ows(p, end);
    while (p < end) {
        if (*p++ != ';') return false;
        p = mp_ows(p, end);
        const char *key = p;
        while (p < end && *p != '=' && *p != ' ' && *p != '\t') p++;
        size_t key_len = (size_t)(p - key);
        if (!http_token(key, key_len)) return false;
        p = mp_ows(p, end);
        if (p == end || *p++ != '=') return false;
        p = mp_ows(p, end);
        if (p == end) return false;
        MpValue ignored = {0};
        MpValue *out = &ignored;
        if (boundary && mp_equals(key, key_len, "boundary")) out = boundary;
        if (name && mp_equals(key, key_len, "name")) out = name;
        if (filename && mp_equals(key, key_len, "filename")) out = filename;
        if (out->seen || !mp_value(&p, end, out)) return false;
    }
    return true;
}

static bool mp_boundary_byte(unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || (ch != 0 && strchr("'()+_,-./:=? ", ch));
}

V instar_web_multipart_boundary(int n, V *args) {
    MpValue boundary = {0};
    if (n != 1 || args[0].kind != V_STRING || size(args[0]) > 1024 ||
        !mp_parameters(str(args[0]), (size_t)size(args[0]), "multipart/form-data", &boundary, NULL, NULL) ||
        boundary.len == 0 || boundary.len > 70 || boundary.data[boundary.len - 1] == ' ')
        return rt_err(vs("invalid multipart boundary"));
    for (size_t i = 0; i < boundary.len; i++)
        if (!mp_boundary_byte((unsigned char)boundary.data[i])) return rt_err(vs("invalid multipart boundary"));
    return rt_ok(v_bytes((const uint8_t *)boundary.data, boundary.len));
}

static void mp_filename(MpValue *filename) {
    size_t start = 0;
    for (size_t i = 0; i < filename->len; i++) {
        char c = filename->data[i];
        if (c == '/' || c == '\\' || c == ':') start = i + 1;
    }
    while (start < filename->len && (filename->data[start] == '.' || filename->data[start] == ' ')) start++;
    size_t len = filename->len - start;
    for (size_t i = 0; i < len; i++) {
        char c = filename->data[start + i];
        bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        filename->data[i] = alpha || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ? c : '_';
    }
    while (len && filename->data[len - 1] == '.') len--;
    if (!len) filename->data[len++] = '_';
    filename->len = len;
}

static bool mp_headers(const char *p, size_t len, MpValue *name, MpValue *filename, MpValue *type) {
    const char *end = p + len;
    bool disposition = false;
    unsigned count = 0;
    while (p < end) {
        size_t line_len = http_line_len(p, (size_t)(end - p));
        const char *next = p + line_len;
        const char *colon = memchr(p, ':', line_len);
        if (++count > 32 || !colon || !http_token(p, (size_t)(colon - p))) return false;
        const char *value = mp_ows(colon + 1, next);
        while (next > value && (next[-1] == ' ' || next[-1] == '\t')) next--;
        for (const char *c = value; c < next; c++)
            if ((unsigned char)*c < 32 || *c == 127) return false;
        size_t klen = (size_t)(colon - p), vlen = (size_t)(next - value);
        if (mp_equals(p, klen, "content-disposition")) {
            if (disposition || !mp_parameters(value, vlen, "form-data", NULL, name, filename)) return false;
            disposition = true;
        } else if (mp_equals(p, klen, "content-type")) {
            if (type->seen || vlen == 0 || vlen > MULTIPART_VALUE_MAX ||
                !instar_valid_utf8((const unsigned char *)value, vlen)) return false;
            memcpy(type->data, value, vlen);
            type->len = vlen;
            type->seen = true;
        } else if (mp_equals(p, klen, "content-transfer-encoding")) {
            return false;
        }
        p += line_len;
        if (p != end) p += 2;
    }
    return disposition && name->len != 0;
}

V instar_web_multipart_headers(int n, V *args) {
    MpValue name = {0}, filename = {0}, type = {0};
    if (n != 1 || args[0].kind != V_BYTES || size(args[0]) > MULTIPART_HEADER_MAX ||
        !mp_headers(str(args[0]), (size_t)size(args[0]), &name, &filename, &type))
        return rt_err(vs("invalid multipart part headers"));
    V roots[3] = {VUNIT, VUNIT, VUNIT};
    LmFrame frame = {lm_top, roots, 3};
    lm_top = &frame;
    roots[0] = literal(name.data, name.len);
    if (filename.seen) {
        mp_filename(&filename);
        roots[1] = rt_some(literal(filename.data, filename.len));
    } else roots[1] = rt_none();
    roots[2] = type.seen ? rt_some(literal(type.data, type.len)) : rt_none();
    return lm_return(&frame, rt_ok(lm_tuple(3, roots)));
}

// In body mode only a marker with its two-byte delimiter suffix terminates a part.
V instar_web_multipart_find(int n, V *args) {
    if (n != 3 || args[0].kind != V_BYTES || args[1].kind != V_BYTES || args[2].kind != V_BOOL) return vi(-1);
    const char *data = str(args[0]), *marker = str(args[1]);
    size_t len = (size_t)size(args[0]), width = (size_t)size(args[1]);
    bool body = args[2].i;
    size_t needed = width + (body ? 2 : 0);
    if (!width || len < needed) return vi(-1);
    for (size_t i = 0; i <= len - needed; i++) {
        if (data[i] != marker[0] || memcmp(data + i, marker, width) != 0) continue;
        if (!body || memcmp(data + i + width, "\r\n", 2) == 0 || memcmp(data + i + width, "--", 2) == 0)
            return vi((int64_t)i);
    }
    return vi(-1);
}

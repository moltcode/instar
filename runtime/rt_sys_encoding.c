#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_encoding_internal.h"
#include "rt_internal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// ---------------------------------------------------------------------------
// Hex, Base64 & Base64URL Encoding / Decoding (std::encoding)
// ---------------------------------------------------------------------------
V instar_sys_hex_encode(int n, V *args) {
    if (n < 1) return vs("");
    static const char hx[] = "0123456789abcdef";
    const uint8_t *in = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    char *out;
    V res = lm_text_sized(len * 2, &out);
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hx[in[i] >> 4];
        out[i * 2 + 1] = hx[in[i] & 0x0FU];
    }
    return res;
}

V instar_sys_hex_decode(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid hex"));
    size_t slen = (size_t)size(args[0]);
    if (slen % 2 != 0) return rt_err(vs("odd hex length"));
    const char *s = str(args[0]);
    uint8_t *out;
    V res = lm_bytes_sized(slen / 2, &out);
    for (size_t i = 0; i < slen; i += 2) {
        int hi = sys_hex_nibble(s[i]), lo = sys_hex_nibble(s[i + 1]);
        if (hi < 0 || lo < 0) return rt_err(vs("invalid hex digit"));
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    return rt_ok(res);
}

V instar_sys_b64_encode(int n, V *args) {
    if (n < 2) return vs("");
    bool url_safe = (args[1].i != 0);
    const char *tbl = url_safe
        ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
        : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint8_t *in = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    char *out;
    V res = lm_text_sized(url_safe ? (len * 4 + 2) / 3 : (len + 2) / 3 * 4, &out);
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((i + 1 < len ? (uint32_t)in[i + 1] : 0U) << 8) |
                     (i + 2 < len ? (uint32_t)in[i + 2] : 0U);
        out[j++] = tbl[(v >> 18) & 63U];
        out[j++] = tbl[(v >> 12) & 63U];
        if (i + 1 < len) out[j++] = tbl[(v >> 6) & 63U];
        else if (!url_safe) out[j++] = '=';
        if (i + 2 < len) out[j++] = tbl[v & 63U];
        else if (!url_safe) out[j++] = '=';
    }
    return res;
}

static int sys_b64_val(unsigned char c, bool url_safe) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (url_safe) {
        if (c == '-') return 62;
        if (c == '_') return 63;
    } else {
        if (c == '+') return 62;
        if (c == '/') return 63;
    }
    return -1;
}

V instar_sys_b64_decode(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid base64"));
    bool url_safe = (args[1].i != 0);
    const unsigned char *s = (const unsigned char *)str(args[0]);
    size_t slen = (size_t)size(args[0]);
    // Padding is optional, but when present it must complete the last group of four.
    size_t pad = 0;
    while (pad < 2 && slen > 0 && s[slen - 1] == '=') { slen--; pad++; }
    if (slen % 4 == 1 || (pad > 0 && (slen + pad) % 4 != 0))
        return rt_err(vs("invalid base64 length"));

    uint8_t *out;
    V res = lm_bytes_sized(slen * 3 / 4, &out);
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < slen; i++) {
        int d = sys_b64_val(s[i], url_safe);
        if (d < 0) return rt_err(vs("invalid base64 character"));
        acc = (acc << 6) | (uint32_t)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)((acc >> bits) & 0xFFU);
        }
    }
    // Leftover bits carry no data. Accepting any value would give one input many encodings.
    if ((acc & ((1U << bits) - 1U)) != 0) return rt_err(vs("invalid base64 trailing bits"));
    return rt_ok(res);
}

// ---------------------------------------------------------------------------
// URI & Percent-Encoding Helpers (std::url)
// ---------------------------------------------------------------------------
static bool sys_url_unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
}

V instar_sys_url_encode_comp(int n, V *args) {
    if (n < 1) return vs("");
    static const char hx[] = "0123456789ABCDEF";
    const unsigned char *in = (const unsigned char *)str(args[0]);
    size_t len = (size_t)size(args[0]);
    size_t olen = len;
    for (size_t i = 0; i < len; i++) olen += sys_url_unreserved(in[i]) ? 0 : 2;
    char *out;
    V res = lm_text_sized(olen, &out);
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (sys_url_unreserved(in[i])) {
            out[j++] = (char)in[i];
        } else {
            out[j++] = '%';
            out[j++] = hx[in[i] >> 4];
            out[j++] = hx[in[i] & 0x0FU];
        }
    }
    return res;
}

V instar_sys_url_decode_comp(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid url component"));
    const char *s = str(args[0]);
    size_t len = (size_t)size(args[0]);
    size_t olen = len;
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '%') continue;
        if (i + 2 >= len) return rt_err(vs("truncated percent escape"));
        olen -= 2;
        i += 2;
    }
    uint8_t *out;
    V b = lm_bytes_sized(olen, &out);
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '+') {
            out[j++] = ' ';
        } else if (s[i] == '%') {
            int hi = sys_hex_nibble(s[i + 1]), lo = sys_hex_nibble(s[i + 2]);
            if (hi < 0 || lo < 0) return rt_err(vs("invalid percent escape"));
            out[j++] = (uint8_t)((hi << 4) | lo);
            i += 2;
        } else {
            out[j++] = (uint8_t)s[i];
        }
    }
    V u = B_utf8(b);
    return is_tag(u, "Some") ? rt_ok(at(u, 0)) : rt_err(vs("decoded URL component is not valid UTF-8"));
}

V instar_sys_url_parse(int n, V *args) {
    if (n < 1) return rt_err(vs("empty URL"));
    const char *raw = str(args[0]);
    const char *end = raw + size(args[0]);
    if (raw == end) return rt_err(vs("empty URL"));
    for (const char *p = raw; p < end; p++) {
        if ((unsigned char)*p < 0x20 || *p == 0x7F) return rt_err(vs("URL contains a control character"));
    }

    const char *frag = memchr(raw, '#', (size_t)(end - raw));
    const char * pre_frag_end = frag ? frag : end;
    const char *qmark = memchr(raw, '?', (size_t)(pre_frag_end - raw));
    const char *pre_q_end = qmark ? qmark : pre_frag_end;

    const char *scheme_end = NULL;
    for (const char *p = raw; p + 2 < pre_q_end; p++) {
        if (p[0] == ':' && p[1] == '/' && p[2] == '/') { scheme_end = p; break; }
    }

    const char *host_start = raw, *host_end = raw, *path_start = raw;
    int64_t port = 0;
    if (scheme_end) {
        host_start = scheme_end + 3;
        const char *slash = memchr(host_start, '/', (size_t)(pre_q_end - host_start));
        const char *auth_end = slash ? slash : pre_q_end;
        path_start = slash ? slash : pre_q_end;
        if (memchr(host_start, ' ', (size_t)(auth_end - host_start))) return rt_err(vs("host contains a space"));
        // A Url has no field for them, and to drop them would send the request without its password.
        if (memchr(host_start, '@', (size_t)(auth_end - host_start)))
            return rt_err(vs("a user name or password in a URL is not supported"));
        const char *colon = NULL;
        if (host_start < auth_end && *host_start == '[') {
            const char *rb = memchr(host_start, ']', (size_t)(auth_end - host_start));
            if (!rb) return rt_err(vs("unclosed IPv6 bracket"));
            host_start++;
            host_end = rb;
            if (rb == host_start || (rb + 1 < auth_end && rb[1] != ':')) return rt_err(vs("invalid IPv6 host"));
            if (rb + 1 < auth_end) colon = rb + 1;
        } else {
            colon = memchr(host_start, ':', (size_t)(auth_end - host_start));
            host_end = colon ? colon : auth_end;
        }
        if (colon) {
            for (const char *cp = colon + 1; cp < auth_end; cp++) {
                if (*cp < '0' || *cp > '9') return rt_err(vs("invalid port"));
                port = port * 10 + (*cp - '0');
                if (port > 65535) return rt_err(vs("port out of range"));
            }
            if (port <= 0) return rt_err(vs("port out of range"));
        }
    }

    static const char *keys[6] = { "scheme", "host", "port", "path", "query", "fragment" };
    V vals[6];
    LmFrame fr = { lm_top, vals, 6 };
    lm_top = &fr;
    vals[0] = scheme_end ? literal(raw, (size_t)(scheme_end - raw)) : vs("");
    vals[1] = literal(host_start, (size_t)(host_end - host_start));
    vals[2] = vi(port);
    vals[3] = (path_start < pre_q_end) ? literal(path_start, (size_t)(pre_q_end - path_start))
                                       : (scheme_end ? vs("/") : vs(""));
    vals[4] = qmark ? literal(qmark + 1, (size_t)(pre_frag_end - (qmark + 1))) : vs("");
    vals[5] = frag ? literal(frag + 1, (size_t)(end - (frag + 1))) : vs("");
    return lm_return(&fr, rt_ok(record("Url", 6, keys, vals, VUNIT)));
}

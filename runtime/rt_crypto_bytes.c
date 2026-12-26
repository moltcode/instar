#include "rt_internal.h"
#include "rt_crypto_internal.h"
#include <sodium.h>

#define RT_CRYPTO_MAX_RANDOM (64U * 1024U)

// ---------------------------------------------------------------------------
// Hex & Base64URL
// ---------------------------------------------------------------------------
static void hex_encode_buf(const uint8_t *in, size_t n, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2]     = hx[in[i] >> 4];
        out[i * 2 + 1] = hx[in[i] & 0x0F];
    }
    out[n * 2] = '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex_decode_buf(const char *s, size_t slen, uint8_t *out) {
    if ((slen & 1U) != 0) return false;
    for (size_t i = 0; i < slen; i += 2) {
        int hi = hex_nibble(s[i]);
        int lo = hex_nibble(s[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static size_t b64url_encode_buf(const uint8_t *in, size_t n, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t j = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((i + 1 < n ? (uint32_t)in[i + 1] : 0) << 8) |
                     (i + 2 < n ? (uint32_t)in[i + 2] : 0);
        out[j++] = tbl[(v >> 18) & 63];
        out[j++] = tbl[(v >> 12) & 63];
        if (i + 1 < n) out[j++] = tbl[(v >> 6) & 63];
        if (i + 2 < n) out[j++] = tbl[v & 63];
    }
    out[j] = '\0';
    return j;
}

static int b64url_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-' || c == '+') return 62;
    if (c == '_' || c == '/') return 63;
    return -1;
}

static bool b64url_decode_buf(const char *s, size_t slen, uint8_t *out, size_t *out_len) {
    size_t pad = 0;
    while (pad < 2 && slen > 0 && s[slen - 1] == '=') { slen--; pad++; }
    if ((slen & 3U) == 1 || (pad > 0 && ((slen + pad) & 3U) != 0)) return false;
    size_t j = 0;
    size_t i = 0;
    while (i < slen) {
        int a = b64url_val((unsigned char)s[i++]);
        int b = b64url_val((unsigned char)s[i++]);
        // The last symbol's spare bits must be zero, or one value has several encodings.
        if (a < 0 || b < 0 || (i == slen && (b & 15) != 0)) return false;
        out[j++] = (uint8_t)((a << 2) | (b >> 4));
        if (i < slen) {
            int c = b64url_val((unsigned char)s[i++]);
            if (c < 0 || (i == slen && (c & 3) != 0)) return false;
            out[j++] = (uint8_t)(((b & 15) << 4) | (c >> 2));
            if (i < slen) {
                int d = b64url_val((unsigned char)s[i++]);
                if (d < 0) return false;
                out[j++] = (uint8_t)(((c & 3) << 6) | d);
            }
        }
    }
    *out_len = j;
    return true;
}

V instar_crypto_random_bytes(int n, V *args) {
    if (n < 1) return rt_err(vs("missing length"));
    int64_t len = args[0].i;
    if (len < 0 || (uint64_t)len > RT_CRYPTO_MAX_RANDOM) return rt_err(vs("invalid random length"));
    if (!rt_crypto_sodium_ready()) return rt_err(vs("csprng unavailable"));
    uint8_t *out;
    V b = lm_bytes_sized((size_t)len, &out);
    if (len > 0) randombytes_buf(out, (size_t)len);
    return rt_ok(b);
}

V instar_crypto_secure_eq(int n, V *args) {
    if (n < 2) return vb(false);
    const uint8_t *a = v_bytes_ptr(args[0]);
    size_t la = v_bytes_len(args[0]);
    const uint8_t *b = v_bytes_ptr(args[1]);
    size_t lb = v_bytes_len(args[1]);
    // Length is public. Sodium compares equal-length buffers in constant time.
    return vb(la == lb && rt_crypto_sodium_ready() && sodium_memcmp(a, b, la) == 0);
}

V instar_crypto_hex_encode(int n, V *args) {
    if (n < 1) return vs("");
    const uint8_t *in = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    if (len > RT_CRYPTO_MAX_BYTES) rt_panic("hex_encode input exceeds 16 MiB");
    char *out;
    V res = lm_text_sized(len * 2, &out);
    hex_encode_buf(in, len, out);
    return res;
}

V instar_crypto_hex_decode(int n, V *args) {
    if (n < 1) return rt_err(vs("missing hex string"));
    const char *s = str(args[0]);
    size_t len = (size_t)size(args[0]);
    if (len > RT_CRYPTO_MAX_BYTES * 2) return rt_err(vs("hex input too large"));
    if ((len & 1U) != 0) return rt_err(vs("odd hex length"));
    size_t olen = len / 2;
    uint8_t *out;
    V res = lm_bytes_sized(olen, &out);
    if (!hex_decode_buf(s, len, out)) return rt_err(vs("invalid hex"));
    return rt_ok(res);
}

V instar_crypto_base64url_encode(int n, V *args) {
    if (n < 1) return vs("");
    const uint8_t *in = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    if (len > RT_CRYPTO_MAX_BYTES) rt_panic("base64url_encode input exceeds 16 MiB");
    char *out;
    V res = lm_text_sized((len * 4 + 2) / 3, &out);
    b64url_encode_buf(in, len, out);
    return res;
}

V instar_crypto_base64url_decode(int n, V *args) {
    if (n < 1) return rt_err(vs("missing base64url string"));
    const char *s = str(args[0]);
    size_t len = (size_t)size(args[0]);
    if (len > RT_CRYPTO_MAX_BYTES * 2) return rt_err(vs("base64url input too large"));
    size_t digits = len;
    while (len - digits < 2 && digits > 0 && s[digits - 1] == '=') digits--;
    uint8_t *out;
    V res = lm_bytes_sized(digits * 3 / 4, &out);
    size_t olen = 0;
    if (!b64url_decode_buf(s, len, out, &olen)) return rt_err(vs("invalid base64url"));
    return rt_ok(res);
}

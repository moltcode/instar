#include "rt_net_etf_internal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

bool ei_fail(EtfIn *r, const char *msg) {
    if (!r->err[0]) snprintf(r->err, sizeof(r->err), "%s", msg);
    return false;
}

bool ei_u8(EtfIn *r, uint8_t *out) {
    if (r->off >= r->len) return ei_fail(r, "truncated ETF payload");
    *out = r->bytes[r->off++];
    return true;
}

static bool ei_u16(EtfIn *r, uint16_t *out) {
    if (r->len - r->off < 2) return ei_fail(r, "truncated ETF payload");
    *out = (uint16_t)(((uint16_t)r->bytes[r->off] << 8) | r->bytes[r->off + 1]);
    r->off += 2;
    return true;
}

bool ei_u32(EtfIn *r, uint32_t *out) {
    if (r->len - r->off < 4) return ei_fail(r, "truncated ETF payload");
    *out = ((uint32_t)r->bytes[r->off] << 24) | ((uint32_t)r->bytes[r->off + 1] << 16) |
           ((uint32_t)r->bytes[r->off + 2] << 8) | (uint32_t)r->bytes[r->off + 3];
    r->off += 4;
    return true;
}

static bool ei_u64(EtfIn *r, uint64_t *out) {
    if (r->len - r->off < 8) return ei_fail(r, "truncated ETF payload");
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | r->bytes[r->off + i];
    r->off += 8;
    *out = v;
    return true;
}

static bool ei_take(EtfIn *r, size_t n, const uint8_t **ptr) {
    if (r->len - r->off < n) return ei_fail(r, "truncated ETF payload");
    *ptr = r->bytes + r->off;
    r->off += n;
    return true;
}

bool ei_read_key_or_opt_str(EtfIn *r, bool allow_nil, const uint8_t **out_p, size_t *out_n,
                                   bool *is_nil) {
    uint8_t tg = 0;
    if (!ei_u8(r, &tg)) return false;
    *is_nil = false;
    *out_p = NULL;
    *out_n = 0;
    if (tg == ETF_BINARY) {
        uint32_t l = 0;
        if (!ei_u32(r, &l)) return false;
        if (l > RT_NET_MAX_FRAME_BYTES) return ei_fail(r, "ETF binary too large");
        const uint8_t *p = NULL;
        if (!ei_take(r, l, &p)) return false;
        *out_p = p; *out_n = l;
        return true;
    }
    if (tg == ETF_SMALL_ATOM_UTF8 || tg == ETF_ATOM_UTF8 || tg == ETF_ATOM) {
        size_t n = 0;
        if (tg == ETF_SMALL_ATOM_UTF8) {
            uint8_t l = 0;
            if (!ei_u8(r, &l)) return false;
            n = l;
        } else {
            uint16_t l = 0;
            if (!ei_u16(r, &l)) return false;
            n = l;
        }
        const uint8_t *p = NULL;
        if (!ei_take(r, n, &p)) return false;
        if (allow_nil && n == 3 && memcmp(p, "nil", 3) == 0) {
            *is_nil = true;
            return true;
        }
        if (!allow_nil) {
            *out_p = p; *out_n = n;
            return true;
        }
        return ei_fail(r, "unexpected atom where string or nil expected");
    }
    return ei_fail(r, "expected binary string or atom");
}

bool ei_term_to_json(EtfIn *r, NetBuf *out, int depth) {
    if (depth > RT_ETF_MAX_DEPTH) return ei_fail(r, "ETF nesting too deep");
    uint8_t tg = 0;
    if (!ei_u8(r, &tg)) return false;

    switch (tg) {
    case ETF_SMALL_INTEGER: {
        uint8_t v = 0;
        if (!ei_u8(r, &v)) return false;
        char tmp[16];
        snprintf(tmp, sizeof(tmp), "%u", (unsigned)v);
        return nb_puts(out, tmp);
    }
    case ETF_INTEGER: {
        uint32_t u = 0;
        if (!ei_u32(r, &u)) return false;
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%d", (int32_t)u);
        return nb_puts(out, tmp);
    }
    case ETF_SMALL_BIG:
    case ETF_LARGE_BIG: {
        uint32_t n = 0;
        if (tg == ETF_SMALL_BIG) {
            uint8_t b = 0;
            if (!ei_u8(r, &b)) return false;
            n = b;
        } else {
            if (!ei_u32(r, &n)) return false;
        }
        uint8_t sign = 0;
        if (!ei_u8(r, &sign)) return false;
        if (sign > 1) return ei_fail(r, "ETF bigint sign is neither 0 nor 1");
        const uint8_t *digits = NULL;
        if (!ei_take(r, n, &digits)) return false;
        if (n <= 8) {
            uint64_t mag = 0;
            for (uint32_t i = n; i > 0; i--) mag = (mag << 8) | digits[i - 1];
            char tmp[32];
            if (sign) {
                if (mag == (1ULL << 63)) snprintf(tmp, sizeof(tmp), "-9223372036854775808");
                else if (mag > (1ULL << 63)) return ei_fail(r, "ETF bigint exceeds int64");
                else snprintf(tmp, sizeof(tmp), "-%llu", (unsigned long long)mag);
            } else {
                if (mag > (uint64_t)INT64_MAX) return ei_fail(r, "ETF bigint exceeds int64");
                snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)mag);
            }
            return nb_puts(out, tmp);
        }
        return ei_fail(r, "ETF bigint exceeds 64 bits");
    }
    case ETF_NEW_FLOAT: {
        uint64_t bits = 0;
        if (!ei_u64(r, &bits)) return false;
        double d = 0.0;
        memcpy(&d, &bits, sizeof(d));
        if (!isfinite(d)) return ei_fail(r, "ETF requires finite float");
        char tmp[64];
        lm_format_float(tmp, d);
        if (!strpbrk(tmp, ".eE")) strncat(tmp, ".0", sizeof(tmp) - strlen(tmp) - 1);
        return nb_puts(out, tmp);
    }
    case ETF_ATOM:
    case ETF_ATOM_UTF8:
    case ETF_SMALL_ATOM_UTF8: {
        size_t n = 0;
        if (tg == ETF_SMALL_ATOM_UTF8) {
            uint8_t l = 0;
            if (!ei_u8(r, &l)) return false;
            n = l;
        } else {
            uint16_t l = 0;
            if (!ei_u16(r, &l)) return false;
            n = l;
        }
        const uint8_t *p = NULL;
        if (!ei_take(r, n, &p)) return false;
        if (n == 3 && memcmp(p, "nil", 3) == 0)   return nb_puts(out, "null");
        if (n == 4 && memcmp(p, "true", 4) == 0)  return nb_puts(out, "true");
        if (n == 5 && memcmp(p, "false", 5) == 0) return nb_puts(out, "false");
        return nb_append_json_str(out, (const char *)p, n);
    }
    case ETF_BINARY: {
        uint32_t n = 0;
        if (!ei_u32(r, &n)) return false;
        if (n > RT_NET_MAX_FRAME_BYTES) return ei_fail(r, "ETF binary too large");
        const uint8_t *p = NULL;
        if (!ei_take(r, n, &p)) return false;
        return nb_append_json_str(out, (const char *)p, n);
    }
    case ETF_NIL:
        return nb_puts(out, "[]");
    case ETF_STRING: {
        uint16_t n = 0;
        if (!ei_u16(r, &n)) return false;
        const uint8_t *p = NULL;
        if (!ei_take(r, n, &p)) return false;
        if (!nb_putc(out, '[')) return false;
        for (uint16_t i = 0; i < n; i++) {
            if (i > 0 && !nb_putc(out, ',')) return false;
            char tmp[8];
            snprintf(tmp, sizeof(tmp), "%u", (unsigned)p[i]);
            if (!nb_puts(out, tmp)) return false;
        }
        return nb_putc(out, ']');
    }
    case ETF_LIST: {
        uint32_t n = 0;
        if (!ei_u32(r, &n)) return false;
        if (n > RT_ETF_MAX_COLL) return ei_fail(r, "ETF list too large");
        if (!nb_putc(out, '[')) return false;
        for (uint32_t i = 0; i < n; i++) {
            if (i > 0 && !nb_putc(out, ',')) return false;
            if (!ei_term_to_json(r, out, depth + 1)) return false;
        }
        uint8_t tail = 0;
        if (!ei_u8(r, &tail) || tail != ETF_NIL) return ei_fail(r, "improper ETF list");
        return nb_putc(out, ']');
    }
    case ETF_SMALL_TUPLE:
    case ETF_LARGE_TUPLE: {
        uint32_t n = 0;
        if (tg == ETF_SMALL_TUPLE) {
            uint8_t b = 0;
            if (!ei_u8(r, &b)) return false;
            n = b;
        } else {
            if (!ei_u32(r, &n)) return false;
        }
        if (n > RT_ETF_MAX_COLL) return ei_fail(r, "ETF tuple too large");
        if (!nb_putc(out, '[')) return false;
        for (uint32_t i = 0; i < n; i++) {
            if (i > 0 && !nb_putc(out, ',')) return false;
            if (!ei_term_to_json(r, out, depth + 1)) return false;
        }
        return nb_putc(out, ']');
    }
    case ETF_MAP: {
        uint32_t n = 0;
        if (!ei_u32(r, &n)) return false;
        if (n > RT_ETF_MAX_COLL) return ei_fail(r, "ETF map too large");
        if (!nb_putc(out, '{')) return false;
        for (uint32_t i = 0; i < n; i++) {
            if (i > 0 && !nb_putc(out, ',')) return false;
            const uint8_t *kp = NULL;
            size_t kn = 0;
            bool is_nil = false;
            if (!ei_read_key_or_opt_str(r, false, &kp, &kn, &is_nil)) return false;
            if (!nb_append_json_str(out, (const char *)kp, kn) || !nb_putc(out, ':')) return false;
            if (!ei_term_to_json(r, out, depth + 1)) return false;
        }
        return nb_putc(out, '}');
    }
    default:
        return ei_fail(r, "unsupported ETF tag");
    }
}

V instar_etf_decode(int n, V *args) {
    if (n < 1 || args[0].kind != V_BYTES) return rt_err(vs("etf::decode expects Bytes"));
    const uint8_t *p = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    if (len == 0 || len > RT_NET_MAX_FRAME_BYTES) {
        return rt_err(vs("ETF payload empty or exceeds 4 MiB"));
    }
    EtfIn r = {.bytes = p, .len = len, .off = 0};
    uint8_t ver = 0;
    if (!ei_u8(&r, &ver) || ver != ETF_VERSION) return rt_err(vs("invalid ETF version byte"));
    NetBuf jbuf;
    nb_init_held(&jbuf, RT_NET_MAX_FRAME_BYTES);
    if (!ei_term_to_json(&r, &jbuf, 0) || r.off != r.len) {
        const char *msg = r.err[0] ? r.err : (jbuf.oom ? "decoded ETF exceeds 4 MiB" : "trailing bytes after ETF term");
        rt_release();
        return rt_err(vs(msg));
    }
    V s = literal((const char *)jbuf.data, jbuf.len);
    rt_release();
    return lm_json_decode(s);
}

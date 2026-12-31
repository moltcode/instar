#include "rt_net_etf_internal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static bool nb_put_u16be(NetBuf *b, uint16_t v) {
    uint8_t d[2] = {(uint8_t)(v >> 8), (uint8_t)(v & 0xFF)};
    return nb_append(b, d, 2);
}

static bool nb_put_u32be(NetBuf *b, uint32_t v) {
    uint8_t d[4] = {
        (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)(v & 0xFF)
    };
    return nb_append(b, d, 4);
}

bool etf_write_atom(NetBuf *b, const char *a) {
    size_t n = strlen(a);
    if (n <= 255) {
        return nb_putc(b, ETF_SMALL_ATOM_UTF8) && nb_putc(b, (uint8_t)n) && nb_append(b, a, n);
    }
    return nb_putc(b, ETF_ATOM_UTF8) && nb_put_u16be(b, (uint16_t)n) && nb_append(b, a, n);
}

bool etf_write_binary(NetBuf *b, const char *s, size_t n) {
    return nb_putc(b, ETF_BINARY) && nb_put_u32be(b, (uint32_t)n) && nb_append(b, s, n);
}

static bool etf_write_int(NetBuf *b, int64_t v) {
    if (v >= 0 && v <= 255) {
        return nb_putc(b, ETF_SMALL_INTEGER) && nb_putc(b, (uint8_t)v);
    }
    if (v >= INT32_MIN && v <= INT32_MAX) {
        return nb_putc(b, ETF_INTEGER) && nb_put_u32be(b, (uint32_t)(int32_t)v);
    }
    uint64_t mag = (v < 0) ? (uint64_t)(-(v + 1)) + 1ULL : (uint64_t)v;
    uint8_t digits[8];
    int n = 0;
    while (mag > 0) {
        digits[n++] = (uint8_t)(mag & 0xFF);
        mag >>= 8;
    }
    return nb_putc(b, ETF_SMALL_BIG) && nb_putc(b, (uint8_t)n) &&
           nb_putc(b, v < 0 ? 1 : 0) && nb_append(b, digits, (size_t)n);
}

static bool etf_write_float(NetBuf *b, double d) {
    if (!isfinite(d)) return false;
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof(bits));
    uint8_t out[8];
    for (int i = 7; i >= 0; i--) { out[i] = (uint8_t)(bits & 0xFF); bits >>= 8; }
    return nb_putc(b, ETF_NEW_FLOAT) && nb_append(b, out, 8);
}

bool etf_encode_json_val(V v, NetBuf *out, int depth, char *err, size_t err_cap) {
    if (depth > RT_ETF_MAX_DEPTH) {
        snprintf(err, err_cap, "ETF encoding nesting exceeds %d", RT_ETF_MAX_DEPTH);
        return false;
    }
    if (is_tag(v, "Null") || v.kind == V_UNIT) {
        return etf_write_atom(out, "nil");
    }
    if (is_tag(v, "Boolean") && size(v) == 1) {
        return etf_write_atom(out, at(v, 0).i ? "true" : "false");
    }
    if (is_tag(v, "Integer") && size(v) == 1) {
        return etf_write_int(out, at(v, 0).i);
    }
    if (is_tag(v, "Decimal") && size(v) == 1) {
        if (!etf_write_float(out, at(v, 0).f)) {
            snprintf(err, err_cap, "ETF requires finite float");
            return false;
        }
        return true;
    }
    if (is_tag(v, "Text") && size(v) == 1) {
        V s = at(v, 0);
        return etf_write_binary(out, str(s), (size_t)size(s));
    }
    if (is_tag(v, "Array") && size(v) == 1) {
        V arr = at(v, 0);
        int n = size(arr);
        if (n > RT_ETF_MAX_COLL) {
            snprintf(err, err_cap, "ETF list exceeds limit (%d)", RT_ETF_MAX_COLL);
            return false;
        }
        if (n == 0) return nb_putc(out, ETF_NIL);
        if (!nb_putc(out, ETF_LIST) || !nb_put_u32be(out, (uint32_t)n)) return false;
        for (int i = 0; i < n; i++) {
            if (!etf_encode_json_val(at(arr, i), out, depth + 1, err, err_cap)) return false;
        }
        return nb_putc(out, ETF_NIL);
    }
    if (is_tag(v, "Object") && size(v) == 1) {
        V map = lm_map_pairs(at(v, 0)); // [k0, v0, k1, v1, ...]
        int total = size(map);
        int count = total / 2;
        if (count > RT_ETF_MAX_COLL) {
            snprintf(err, err_cap, "ETF map exceeds limit (%d)", RT_ETF_MAX_COLL);
            return false;
        }
        if (!nb_putc(out, ETF_MAP) || !nb_put_u32be(out, (uint32_t)count)) return false;
        for (int i = 0; i < total; i += 2) {
            V k = at(map, i);
            V val = at(map, i + 1);
            if (k.kind != V_STRING) {
                snprintf(err, err_cap, "ETF map keys must be strings");
                return false;
            }
            if (!etf_write_binary(out, str(k), (size_t)size(k))) return false;
            if (!etf_encode_json_val(val, out, depth + 1, err, err_cap)) return false;
        }
        return true;
    }
    snprintf(err, err_cap, "unsupported Json value for ETF encoding");
    return false;
}

V instar_etf_encode(int n, V *args) {
    if (n < 1) return rt_err(vs("etf::encode expects a Json value"));
    NetBuf out;
    nb_init_held(&out, RT_WIRE_MAX_FRAME_BYTES);
    char err[256] = {0};
    if (!nb_putc(&out, ETF_VERSION) || !etf_encode_json_val(args[0], &out, 0, err, sizeof(err))) {
        if (!err[0]) snprintf(err, sizeof(err), out.oom ? "ETF payload exceeds 16 MiB" : "ETF encode failed");
        rt_release();
        return rt_err(vs(err));
    }
    V b = v_bytes(out.data, out.len);
    rt_release();
    return rt_ok(b);
}

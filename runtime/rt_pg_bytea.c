// Decode PostgreSQL's textual BYTEA formats for unnamed queries. Prepared
// queries request BYTEA columns in binary format.
#include "rt_internal.h"

static int pg_hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool pg_bytea(const unsigned char *source, size_t len, unsigned char *out, size_t *size) {
    size_t count = 0;
    bool hex = len >= 2 && source[0] == '\\' && source[1] == 'x';
    if (hex && len % 2) return false;
    for (size_t i = hex ? 2 : 0; i < len;) {
        unsigned char ch = source[i++];
        if (hex) {
            int hi = pg_hex(ch), lo = pg_hex(source[i++]);
            if (hi < 0 || lo < 0) return false;
            ch = (unsigned char)(hi * 16 + lo);
        } else if (ch == '\\') {
            if (i < len && source[i] == '\\') {
                i++;
            } else {
                if (len - i < 3 || source[i] < '0' || source[i] > '3' ||
                    source[i + 1] < '0' || source[i + 1] > '7' ||
                    source[i + 2] < '0' || source[i + 2] > '7') return false;
                ch = (unsigned char)((source[i] - '0') * 64 + (source[i + 1] - '0') * 8 + source[i + 2] - '0');
                i += 3;
            }
        }
        if (out) out[count] = ch;
        count++;
    }
    *size = count;
    return true;
}

V std_pg_decode_bytea(int n, V *args) {
    if (n != 1 || args[0].kind != V_BYTES) return rt_err(vs("invalid PostgreSQL BYTEA"));
    size_t count, len = (size_t)size(args[0]);
    if (!pg_bytea((const unsigned char *)str(args[0]), len, NULL, &count))
        return rt_err(vs("invalid PostgreSQL BYTEA"));
    V roots[2] = {args[0], VUNIT};
    LmFrame frame = {lm_top, roots, 2};
    lm_top = &frame;
    unsigned char *out;
    roots[1] = lm_bytes_sized(count, &out);
    pg_bytea((const unsigned char *)str(roots[0]), len, out, &count);
    return lm_return(&frame, rt_ok(roots[1]));
}

#ifndef INSTAR_RT_NET_ETF_INTERNAL_H
#define INSTAR_RT_NET_ETF_INTERNAL_H

#include "rt_internal.h"
#include "rt_net_buffer.h"

enum {
    ETF_VERSION         = 131,
    ETF_NEW_FLOAT       = 70,
    ETF_SMALL_INTEGER   = 97,
    ETF_INTEGER         = 98,
    ETF_ATOM            = 100,
    ETF_SMALL_TUPLE     = 104,
    ETF_LARGE_TUPLE     = 105,
    ETF_NIL             = 106,
    ETF_STRING          = 107,
    ETF_LIST            = 108,
    ETF_BINARY          = 109,
    ETF_SMALL_BIG       = 110,
    ETF_LARGE_BIG       = 111,
    ETF_MAP             = 116,
    ETF_ATOM_UTF8       = 118,
    ETF_SMALL_ATOM_UTF8 = 119,
};

enum { RT_ETF_MAX_DEPTH = 48, RT_ETF_MAX_COLL = 65536 };

// The JSON bridge may escape a single ETF string byte as six bytes.
enum { RT_ETF_MAX_JSON_BYTES = 6 * RT_WIRE_MAX_FRAME_BYTES };

typedef struct EtfIn {
    const uint8_t *bytes;
    size_t len;
    size_t off;
    char err[256];
} EtfIn;

bool etf_write_atom(NetBuf *b, const char *a);
bool etf_write_binary(NetBuf *b, const char *s, size_t n);
bool etf_encode_json_val(V v, NetBuf *out, int depth, char *err, size_t err_cap);
bool ei_fail(EtfIn *r, const char *msg);
bool ei_u8(EtfIn *r, uint8_t *out);
bool ei_u32(EtfIn *r, uint32_t *out);
bool ei_read_key_or_opt_str(EtfIn *r, bool allow_nil, const uint8_t **out_p, size_t *out_n,
                           bool *out_nil);
bool ei_binary(EtfIn *r, const uint8_t **data, size_t *len);
bool ei_term_to_json(EtfIn *r, NetBuf *out, int depth);

#endif

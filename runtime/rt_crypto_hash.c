#include "rt_internal.h"
#include "rt_crypto_internal.h"
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// SHA-256 (RFC 6234)
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t s[8];
    uint64_t total;
    uint8_t buf[64];
    size_t len;
} Sha256Ctx;

static inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(Sha256Ctx *c, const uint8_t blk[64]) {
    static const uint32_t K[64] = {
        0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
        0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
        0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
        0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
        0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
        0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
        0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->s[0], b = c->s[1], cc = c->s[2], d = c->s[3];
    uint32_t e = c->s[4], f = c->s[5], g = c->s[6], h = c->s[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d;
    c->s[4] += e; c->s[5] += f; c->s[6] += g; c->s[7] += h;
    secure_zero(w, sizeof(w)); // the block may hold a key
}

static void sha256_init(Sha256Ctx *c) {
    c->s[0] = 0x6a09e667U; c->s[1] = 0xbb67ae85U; c->s[2] = 0x3c6ef372U; c->s[3] = 0xa54ff53aU;
    c->s[4] = 0x510e527fU; c->s[5] = 0x9b05688cU; c->s[6] = 0x1f83d9abU; c->s[7] = 0x5be0cd19U;
    c->total = 0;
    c->len = 0;
}

static void sha256_update(Sha256Ctx *c, const uint8_t *data, size_t n) {
    c->total += n;
    size_t i = 0;
    if (c->len > 0) {
        size_t take = 64 - c->len;
        if (take > n) take = n;
        memcpy(c->buf + c->len, data, take);
        c->len += take;
        i += take;
        if (c->len == 64) { sha256_block(c, c->buf); c->len = 0; }
    }
    while (i + 64 <= n) {
        sha256_block(c, data + i);
        i += 64;
    }
    if (i < n) {
        c->len = n - i;
        memcpy(c->buf, data + i, c->len);
    }
}

static void sha256_final(Sha256Ctx *c, uint8_t out[32]) {
    uint64_t bits = c->total * 8ULL;
    c->buf[c->len++] = 0x80;
    if (c->len > 56) {
        memset(c->buf + c->len, 0, 64 - c->len);
        sha256_block(c, c->buf);
        c->len = 0;
    }
    memset(c->buf + c->len, 0, 56 - c->len);
    for (int i = 0; i < 8; i++) c->buf[63 - i] = (uint8_t)(bits >> (i * 8));
    sha256_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (uint8_t)(c->s[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->s[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->s[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->s[i]);
    }
    secure_zero(c, sizeof(*c));
}

void rt_crypto_sha256_oneshot(const uint8_t *data, size_t n, uint8_t out[32]) {
    Sha256Ctx c;
    sha256_init(&c);
    if (n > 0) sha256_update(&c, data, n);
    sha256_final(&c, out);
}

void rt_crypto_hmac_sha256_raw(const uint8_t *key, size_t klen,
                            const uint8_t *data, size_t dlen, uint8_t out[32]) {
    uint8_t kblk[64];
    memset(kblk, 0, sizeof(kblk));
    if (klen > 64) rt_crypto_sha256_oneshot(key, klen, kblk);
    else if (klen > 0) memcpy(kblk, key, klen);

    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = kblk[i] ^ 0x36;
        opad[i] = kblk[i] ^ 0x5c;
    }
    uint8_t inner[32];
    Sha256Ctx c;
    sha256_init(&c);
    sha256_update(&c, ipad, 64);
    if (dlen > 0) sha256_update(&c, data, dlen);
    sha256_final(&c, inner);

    sha256_init(&c);
    sha256_update(&c, opad, 64);
    sha256_update(&c, inner, 32);
    sha256_final(&c, out);

    secure_zero(kblk, sizeof(kblk));
    secure_zero(ipad, sizeof(ipad));
    secure_zero(opad, sizeof(opad));
    secure_zero(inner, sizeof(inner));
}

bool rt_crypto_hkdf_sha256_raw(const uint8_t *ikm, size_t ikm_len,
                               const uint8_t *salt, size_t salt_len,
                               const uint8_t *info, size_t info_len,
                               uint8_t *okm, size_t okm_len) {
    if (okm_len > 255U * 32U) return false;
    uint8_t zero_salt[32] = {0};
    const uint8_t *sptr = (salt && salt_len > 0) ? salt : zero_salt;
    size_t slen = (salt && salt_len > 0) ? salt_len : 32;
    uint8_t prk[32];
    rt_crypto_hmac_sha256_raw(sptr, slen, ikm, ikm_len, prk);

    uint8_t prev[32];
    size_t prev_len = 0;
    size_t written = 0;
    uint8_t ctr = 1;
    uint8_t *buf = (uint8_t *)malloc(32 + info_len + 1);
    if (!buf) { secure_zero(prk, sizeof(prk)); return false; }

    while (written < okm_len) {
        size_t pos = 0;
        if (prev_len > 0) { memcpy(buf, prev, 32); pos = 32; }
        if (info_len > 0) { memcpy(buf + pos, info, info_len); pos += info_len; }
        buf[pos++] = ctr++;
        rt_crypto_hmac_sha256_raw(prk, 32, buf, pos, prev);
        prev_len = 32;
        size_t take = okm_len - written;
        if (take > 32) take = 32;
        memcpy(okm + written, prev, take);
        written += take;
    }
    secure_zero(buf, 32 + info_len + 1);
    free(buf);
    secure_zero(prk, sizeof(prk));
    secure_zero(prev, sizeof(prev));
    return true;
}

// ---------------------------------------------------------------------------
// SHA-512 (RFC 6234 — used by Ed25519 and exposed directly)
// ---------------------------------------------------------------------------

static inline uint64_t rotr64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

static void sha512_block(Sha512Ctx *c, const uint8_t blk[128]) {
    static const uint64_t K[80] = {
        0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
        0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
        0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
        0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
        0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
        0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
        0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
        0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
        0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
        0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
        0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
        0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
        0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
        0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
        0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
        0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
        0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
    };
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint64_t)blk[i * 8] << 56) | ((uint64_t)blk[i * 8 + 1] << 48) |
               ((uint64_t)blk[i * 8 + 2] << 40) | ((uint64_t)blk[i * 8 + 3] << 32) |
               ((uint64_t)blk[i * 8 + 4] << 24) | ((uint64_t)blk[i * 8 + 5] << 16) |
               ((uint64_t)blk[i * 8 + 6] << 8) | (uint64_t)blk[i * 8 + 7];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = c->s[0], b = c->s[1], cc = c->s[2], d = c->s[3];
    uint64_t e = c->s[4], f = c->s[5], g = c->s[6], h = c->s[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + K[i] + w[i];
        uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        uint64_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint64_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d;
    c->s[4] += e; c->s[5] += f; c->s[6] += g; c->s[7] += h;
    secure_zero(w, sizeof(w)); // the block may hold a key
}

void rt_crypto_sha512_init(Sha512Ctx *c) {
    c->s[0] = 0x6a09e667f3bcc908ULL; c->s[1] = 0xbb67ae8584caa73bULL;
    c->s[2] = 0x3c6ef372fe94f82bULL; c->s[3] = 0xa54ff53a5f1d36f1ULL;
    c->s[4] = 0x510e527fade682d1ULL; c->s[5] = 0x9b05688c2b3e6c1fULL;
    c->s[6] = 0x1f83d9abfb41bd6bULL; c->s[7] = 0x5be0cd19137e2179ULL;
    c->total_lo = c->total_hi = 0;
    c->len = 0;
}

void rt_crypto_sha512_update(Sha512Ctx *c, const uint8_t *data, size_t n) {
    uint64_t prev = c->total_lo;
    c->total_lo += (uint64_t)n;
    if (c->total_lo < prev) c->total_hi++;
    size_t i = 0;
    if (c->len > 0) {
        size_t take = 128 - c->len;
        if (take > n) take = n;
        memcpy(c->buf + c->len, data, take);
        c->len += take;
        i += take;
        if (c->len == 128) { sha512_block(c, c->buf); c->len = 0; }
    }
    while (i + 128 <= n) {
        sha512_block(c, data + i);
        i += 128;
    }
    if (i < n) {
        c->len = n - i;
        memcpy(c->buf, data + i, c->len);
    }
}

void rt_crypto_sha512_final(Sha512Ctx *c, uint8_t out[64]) {
    uint64_t bits_lo = c->total_lo << 3;
    uint64_t bits_hi = (c->total_hi << 3) | (c->total_lo >> 61);
    c->buf[c->len++] = 0x80;
    if (c->len > 112) {
        memset(c->buf + c->len, 0, 128 - c->len);
        sha512_block(c, c->buf);
        c->len = 0;
    }
    memset(c->buf + c->len, 0, 112 - c->len);
    for (int i = 0; i < 8; i++) c->buf[119 - i] = (uint8_t)(bits_hi >> (i * 8));
    for (int i = 0; i < 8; i++) c->buf[127 - i] = (uint8_t)(bits_lo >> (i * 8));
    sha512_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        for (int b = 0; b < 8; b++) out[i * 8 + b] = (uint8_t)(c->s[i] >> (56 - b * 8));
    }
    secure_zero(c, sizeof(*c));
}

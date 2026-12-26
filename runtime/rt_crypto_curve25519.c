#include "rt_crypto_internal.h"
#include <string.h>

// ---------------------------------------------------------------------------
// Curve25519 (X25519, RFC 7748) & Ed25519 (RFC 8032) — TweetNaCl exact gf25519
// ---------------------------------------------------------------------------
typedef int64_t gf[16];

static const gf gf0 = {0};
static const gf gf1 = {1};
static const gf _121665 = {0xDB41, 1};
static const gf D = {
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203
};
static const gf D2 = {
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406
};
static const gf X_BASE = {
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169
};
static const gf Y_BASE = {
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666
};
static const gf I_CONST = {
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83
};

static void car25519(gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * (1LL << 16);
    }
}

static void sel25519(gf p, gf q, int b) {
    int64_t c = ~(int64_t)(b - 1);
    for (int i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack25519(uint8_t o[32], const gf n) {
    gf m, t;
    for (int i = 0; i < 16; i++) t[i] = n[i];
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (uint8_t)(t[i] & 0xff);
        o[2 * i + 1] = (uint8_t)(t[i] >> 8);
    }
    secure_zero(t, sizeof(t)); // for x25519 this is the shared secret
    secure_zero(m, sizeof(m));
}

static int neq25519(const gf a, const gf b) {
    uint8_t c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return rt_crypto_ct_memeq(c, 32, d, 32) ? 0 : 1;
}

static uint8_t par25519(const gf a) {
    uint8_t d[32];
    pack25519(d, a);
    return d[0] & 1;
}

static void unpack25519(gf o, const uint8_t n[32]) {
    for (int i = 0; i < 16; i++) o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}

static void A25519(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; i++) o[i] = a[i] + b[i];
}
static void Z25519(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; i++) o[i] = a[i] - b[i];
}
static void M25519(gf o, const gf a, const gf b) {
    int64_t t[31] = {0};
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    car25519(o);
    car25519(o);
}
static void S25519(gf o, const gf a) { M25519(o, a, a); }

static void inv25519(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 253; a >= 0; a--) {
        S25519(c, c);
        if (a != 2 && a != 4) M25519(c, c, i);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
    secure_zero(c, sizeof(c));
}

static void pow2523(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 250; a >= 0; a--) {
        S25519(c, c);
        if (a != 1) M25519(c, c, i);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}

void rt_crypto_x25519_scalarmult(uint8_t q[32], const uint8_t n[32], const uint8_t p[32]) {
    uint8_t z[32];
    int64_t x[80];
    gf a, b, c, d, e, f;
    memcpy(z, n, 32);
    z[31] = (uint8_t)((z[31] & 127) | 64);
    z[0] &= 248;
    unpack25519(x, p);
    for (int i = 0; i < 16; i++) {
        b[i] = x[i];
        d[i] = a[i] = c[i] = 0;
    }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r);
        sel25519(c, d, r);
        A25519(e, a, c);
        Z25519(a, a, c);
        A25519(c, b, d);
        Z25519(b, b, d);
        S25519(d, e);
        S25519(f, a);
        M25519(a, c, a);
        M25519(c, b, e);
        A25519(e, a, c);
        Z25519(a, a, c);
        S25519(b, a);
        Z25519(c, d, f);
        M25519(a, c, _121665);
        A25519(a, a, d);
        M25519(c, c, a);
        M25519(a, d, f);
        M25519(d, b, x);
        S25519(b, e);
        sel25519(a, b, r);
        sel25519(c, d, r);
    }
    for (int i = 0; i < 16; i++) {
        x[i + 16] = a[i];
        x[i + 32] = c[i];
        x[i + 48] = b[i];
        x[i + 64] = d[i];
    }
    inv25519(x + 32, x + 32);
    M25519(x + 16, x + 16, x + 32);
    pack25519(q, x + 16);
    secure_zero(z, sizeof(z));
    secure_zero(x, sizeof(x));
    secure_zero(a, sizeof(a));
    secure_zero(b, sizeof(b));
    secure_zero(c, sizeof(c));
    secure_zero(d, sizeof(d));
    secure_zero(e, sizeof(e));
    secure_zero(f, sizeof(f));
}

static void ed_add(gf p[4], gf q[4]) {
    gf a, b, c, d, t, e, f, g, h;
    Z25519(a, p[1], p[0]);
    Z25519(t, q[1], q[0]);
    M25519(a, a, t);
    A25519(b, p[0], p[1]);
    A25519(t, q[0], q[1]);
    M25519(b, b, t);
    M25519(c, p[3], q[3]);
    M25519(c, c, D2);
    M25519(d, p[2], q[2]);
    A25519(d, d, d);
    Z25519(e, b, a);
    Z25519(f, d, c);
    A25519(g, d, c);
    A25519(h, b, a);
    M25519(p[0], e, f);
    M25519(p[1], h, g);
    M25519(p[2], g, f);
    M25519(p[3], e, h);
}

static void ed_cswap(gf p[4], gf q[4], uint8_t b) {
    for (int i = 0; i < 4; i++) sel25519(p[i], q[i], b);
}

static void ed_pack(uint8_t r[32], gf p[4]) {
    gf tx, ty, zi;
    inv25519(zi, p[2]);
    M25519(tx, p[0], zi);
    M25519(ty, p[1], zi);
    pack25519(r, ty);
    r[31] ^= (uint8_t)(par25519(tx) << 7);
    secure_zero(tx, sizeof(tx));
    secure_zero(zi, sizeof(zi));
}

static void ed_scalarmult(gf p[4], gf q[4], const uint8_t s[32]) {
    memcpy(p[0], gf0, sizeof(gf));
    memcpy(p[1], gf1, sizeof(gf));
    memcpy(p[2], gf1, sizeof(gf));
    memcpy(p[3], gf0, sizeof(gf));
    for (int i = 255; i >= 0; --i) {
        uint8_t b = (s[i / 8] >> (i & 7)) & 1;
        ed_cswap(p, q, b);
        ed_add(q, p);
        ed_add(p, p);
        ed_cswap(p, q, b);
    }
}

static void ed_scalarbase(gf p[4], const uint8_t s[32]) {
    gf q[4];
    memcpy(q[0], X_BASE, sizeof(gf));
    memcpy(q[1], Y_BASE, sizeof(gf));
    memcpy(q[2], gf1, sizeof(gf));
    M25519(q[3], X_BASE, Y_BASE);
    ed_scalarmult(p, q, s);
    secure_zero(q, sizeof(q));
}

// Fails unless `p` is the one encoding of a point: y below the field prime, no sign on x = 0.
static int ed_unpackneg(gf r[4], const uint8_t p[32]) {
    gf t, chk, num, den, den2, den4, den6;
    memcpy(r[2], gf1, sizeof(gf));
    unpack25519(r[1], p);
    S25519(num, r[1]);
    M25519(den, num, D);
    Z25519(num, num, r[2]);
    A25519(den, r[2], den);
    S25519(den2, den);
    S25519(den4, den2);
    M25519(den6, den4, den2);
    M25519(t, den6, num);
    M25519(t, t, den);
    pow2523(t, t);
    M25519(t, t, num);
    M25519(t, t, den);
    M25519(t, t, den);
    M25519(r[0], t, den);
    S25519(chk, r[0]);
    M25519(chk, chk, den);
    if (neq25519(chk, num)) M25519(r[0], r[0], I_CONST);
    S25519(chk, r[0]);
    M25519(chk, chk, den);
    if (neq25519(chk, num)) return -1;
    uint8_t y[32];
    pack25519(y, r[1]);
    y[31] |= p[31] & 0x80;
    if (memcmp(y, p, 32) != 0 || ((p[31] & 0x80) && !neq25519(r[0], gf0))) return -1;
    if (par25519(r[0]) == (p[31] >> 7)) Z25519(r[0], gf0, r[0]);
    M25519(r[3], r[0], r[1]);
    return 0;
}

// Eight points have an order of at most 8. As a public key, one makes a signature that fits many
// messages, and no secret key produces them.
static bool ed_small_order(gf p[4]) {
    gf q[4];
    memcpy(q, p, sizeof(q));
    for (int i = 0; i < 3; i++) ed_add(q, q);
    return !neq25519(q[0], gf0) && !neq25519(q[1], q[2]);
}

static const uint64_t ED_L[32] = {
    0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10
};

static void modL(uint8_t r[32], int64_t x[64]) {
    for (int i = 63; i >= 32; --i) {
        int64_t carry = 0;
        for (int j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * (int64_t)ED_L[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[i - 12] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    for (int j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * (int64_t)ED_L[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; j++) x[j] -= carry * (int64_t)ED_L[j];
    for (int i = 0; i < 32; i++) {
        x[i + 1] += x[i] >> 8;
        r[i] = (uint8_t)(x[i] & 255);
    }
}

static void reduce_scalar(uint8_t r[64]) {
    int64_t x[64];
    for (int i = 0; i < 64; i++) x[i] = (int64_t)r[i];
    for (int i = 0; i < 64; i++) r[i] = 0;
    modL(r, x);
    secure_zero(x, sizeof(x)); // the nonce of a signature
}

void rt_crypto_ed25519_from_seed_raw(const uint8_t seed[32], uint8_t pk[32], uint8_t sk[64]) {
    uint8_t d[64];
    Sha512Ctx c;
    rt_crypto_sha512_init(&c);
    rt_crypto_sha512_update(&c, seed, 32);
    rt_crypto_sha512_final(&c, d);
    d[0] &= 248;
    d[31] &= 127;
    d[31] |= 64;
    gf p[4];
    ed_scalarbase(p, d);
    ed_pack(pk, p);
    memcpy(sk, seed, 32);
    memcpy(sk + 32, pk, 32);
    secure_zero(d, sizeof(d));
    secure_zero(p, sizeof(p));
}

void rt_crypto_ed25519_sign_raw(const uint8_t sk[64], const uint8_t *msg, size_t mlen, uint8_t sig[64]) {
    uint8_t d[64], r[64], hram[64];
    Sha512Ctx c;
    rt_crypto_sha512_init(&c);
    rt_crypto_sha512_update(&c, sk, 32);
    rt_crypto_sha512_final(&c, d);
    d[0] &= 248;
    d[31] &= 127;
    d[31] |= 64;

    rt_crypto_sha512_init(&c);
    rt_crypto_sha512_update(&c, d + 32, 32);
    if (mlen > 0) rt_crypto_sha512_update(&c, msg, mlen);
    rt_crypto_sha512_final(&c, r);
    reduce_scalar(r);

    gf p[4];
    ed_scalarbase(p, r);
    ed_pack(sig, p);

    rt_crypto_sha512_init(&c);
    rt_crypto_sha512_update(&c, sig, 32);
    rt_crypto_sha512_update(&c, sk + 32, 32);
    if (mlen > 0) rt_crypto_sha512_update(&c, msg, mlen);
    rt_crypto_sha512_final(&c, hram);
    reduce_scalar(hram);

    int64_t x[64] = {0};
    for (int i = 0; i < 32; i++) x[i] = (int64_t)r[i];
    for (int i = 0; i < 32; i++)
        for (int j = 0; j < 32; j++)
            x[i + j] += (int64_t)hram[i] * (int64_t)d[j];
    modL(sig + 32, x);

    secure_zero(d, sizeof(d));
    secure_zero(r, sizeof(r));
    secure_zero(hram, sizeof(hram));
    secure_zero(x, sizeof(x));
    secure_zero(p, sizeof(p)); // the coordinates before division tell something about the nonce
}

static bool ed25519_scalar_canonical(const uint8_t s[32]) {
    // Require s < L (RFC 8032 non-malleability check)
    for (int i = 31; i >= 0; i--) {
        if (s[i] < (uint8_t)ED_L[i]) return true;
        if (s[i] > (uint8_t)ED_L[i]) return false;
    }
    return false;
}

bool rt_crypto_ed25519_verify_raw(const uint8_t pk[32], const uint8_t *msg, size_t mlen, const uint8_t sig[64]) {
    if (!ed25519_scalar_canonical(sig + 32)) return false;
    gf p[4], q[4];
    if (ed_unpackneg(q, pk) != 0 || ed_small_order(q)) return false;

    uint8_t h[64];
    Sha512Ctx c;
    rt_crypto_sha512_init(&c);
    rt_crypto_sha512_update(&c, sig, 32);
    rt_crypto_sha512_update(&c, pk, 32);
    if (mlen > 0) rt_crypto_sha512_update(&c, msg, mlen);
    rt_crypto_sha512_final(&c, h);
    reduce_scalar(h);

    ed_scalarmult(p, q, h);
    ed_scalarbase(q, sig + 32);
    ed_add(p, q);
    uint8_t t[32];
    ed_pack(t, p);
    return rt_crypto_ct_memeq(sig, 32, t, 32);
}

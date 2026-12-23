// Self-contained C11 cryptography runtime for Instar std::crypto.
// Zero external dependencies (libSystem / standard C11 only):
//   - CSPRNG (arc4random_buf / /dev/urandom)
//   - Constant-time equality & secure buffer wiping
//   - Hex & Base64URL codecs
//   - SHA-256, SHA-512 (RFC 6234), HMAC-SHA256 (RFC 2104), HKDF-SHA256 (RFC 5869)
//   - ChaCha20-Poly1305 AEAD (RFC 8439)
//   - X25519 (RFC 7748) & Ed25519 (RFC 8032) via constant-time gf25519 arithmetic
// Heavy ops (>4 KiB or asymmetric) offload to the 2*ncpu dirty FFI pool so
// std::task::async_stream scales across all CPU cores without touching GC heap.
// RAM bound: 16 MiB max input per call, 0 B persistent idle memory.

#include "rt_internal.h"
#include "rt_crypto_internal.h"
#include <stdlib.h>
#include <string.h>

#define RT_CRYPTO_DIRTY_BYTES 4096U

// ---------------------------------------------------------------------------
// Dirty-Pool Offload Helpers (for heavy crypto / multi-core task::async_stream)
// ---------------------------------------------------------------------------
typedef struct {
    int op; // 1=sha256, 2=sha512, 3=hmac256, 4=aead_seal, 5=aead_open, 6=x25519, 7=ed_sign, 8=ed_verify, 9=hkdf256
    uint8_t key[64];
    uint8_t nonce[12];
    uint8_t sig[64];
    uint8_t *mac_key; // of any length: the key of hmac, the salt of hkdf
    size_t mac_key_len;
    uint8_t *aad; // also the info of hkdf
    size_t aad_len;
    uint8_t *in;
    size_t in_len;
    uint8_t *out;
    size_t out_len;
    bool ok;
} CryptoJob;

static void cleanup_crypto_job(void *ud) {
    CryptoJob *j = (CryptoJob *)ud;
    if (j->mac_key) { secure_zero(j->mac_key, j->mac_key_len); free(j->mac_key); }
    if (j->aad) { secure_zero(j->aad, j->aad_len); free(j->aad); }
    if (j->in) { secure_zero(j->in, j->in_len); free(j->in); }
    if (j->out) { secure_zero(j->out, j->out_len); free(j->out); }
    secure_zero(j, sizeof(*j));
    free(j);
}

static void run_crypto_job(void *ud) {
    CryptoJob *j = (CryptoJob *)ud;
    j->ok = false;
    switch (j->op) {
    case 1:
        rt_crypto_sha256_oneshot(j->in, j->in_len, j->out);
        j->out_len = 32;
        j->ok = true;
        break;
    case 2: {
        Sha512Ctx c;
        rt_crypto_sha512_init(&c);
        if (j->in_len > 0) rt_crypto_sha512_update(&c, j->in, j->in_len);
        rt_crypto_sha512_final(&c, j->out);
        j->out_len = 64;
        j->ok = true;
        break;
    }
    case 3:
        rt_crypto_hmac_sha256_raw(j->mac_key, j->mac_key_len, j->in, j->in_len, j->out);
        j->out_len = 32;
        j->ok = true;
        break;
    case 4:
        rt_crypto_chacha20_xor(j->key, 1, j->nonce, j->in, j->out, j->in_len);
        rt_crypto_aead_mac(j->key, j->nonce, j->aad, j->aad_len, j->out, j->in_len, j->out + j->in_len);
        j->out_len = j->in_len + 16;
        j->ok = true;
        break;
    case 5: {
        size_t pt_len = j->in_len - 16;
        uint8_t expected[16];
        rt_crypto_aead_mac(j->key, j->nonce, j->aad, j->aad_len, j->in, pt_len, expected);
        if (rt_crypto_ct_memeq(expected, 16, j->in + pt_len, 16)) {
            rt_crypto_chacha20_xor(j->key, 1, j->nonce, j->in, j->out, pt_len);
            j->out_len = pt_len;
            j->ok = true;
        }
        secure_zero(expected, sizeof(expected));
        break;
    }
    case 6: {
        rt_crypto_x25519_scalarmult(j->out, j->key, j->in);
        // RFC 7748 §6.1: reject all-zero shared secret (low-order peer public key)
        uint8_t acc = 0;
        for (int i = 0; i < 32; i++) acc |= j->out[i];
        j->out_len = 32;
        j->ok = (acc != 0);
        break;
    }
    case 7:
        rt_crypto_ed25519_sign_raw(j->key, j->in, j->in_len, j->out);
        j->out_len = 64;
        j->ok = true;
        break;
    case 8:
        j->ok = rt_crypto_ed25519_verify_raw(j->key, j->in, j->in_len, j->sig);
        break;
    case 9:
        j->ok = rt_crypto_hkdf_sha256_raw(j->in, j->in_len, j->mac_key, j->mac_key_len,
                                          j->aad, j->aad_len, j->out, j->out_len);
        break;
    default:
        break;
    }
}

static uint8_t *copy_input(V bytes, size_t *len) {
    *len = v_bytes_len(bytes);
    uint8_t *copy = (uint8_t *)malloc(*len > 0 ? *len : 1);
    if (*len > 0) memcpy(copy, v_bytes_ptr(bytes), *len);
    return copy;
}

static bool exec_crypto_job(CryptoJob *j, bool offload) {
    if (offload && rt_sched && rt_sched->current) {
        return rt_dirty_submit_owned(run_crypto_job, cleanup_crypto_job, j);
    }
    run_crypto_job(j);
    rt_hold(cleanup_crypto_job, j);
    return true;
}

// ---------------------------------------------------------------------------
// Instar extern fn Exports: V instar_crypto_*(int n, V *args)
// ---------------------------------------------------------------------------

V instar_crypto_sha256(int n, V *args) {
    if (n < 1) rt_panic("sha256 requires data");
    const uint8_t *in = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    if (len > RT_CRYPTO_MAX_BYTES) rt_panic("sha256 input exceeds 16 MiB");
    if (len <= RT_CRYPTO_DIRTY_BYTES) {
        uint8_t d[32];
        rt_crypto_sha256_oneshot(in, len, d);
        return v_bytes(d, 32);
    }
    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 1;
    j->in_len = len;
    j->in = (uint8_t *)malloc(len);
    j->out = (uint8_t *)malloc(32);
    memcpy(j->in, in, len);
    if (!exec_crypto_job(j, true)) { rt_panic("dirty pool overloaded"); }
    V res = v_bytes(j->out, 32);
    rt_release();
    return res;
}

V instar_crypto_sha512(int n, V *args) {
    if (n < 1) rt_panic("sha512 requires data");
    const uint8_t *in = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    if (len > RT_CRYPTO_MAX_BYTES) rt_panic("sha512 input exceeds 16 MiB");
    if (len <= RT_CRYPTO_DIRTY_BYTES) {
        uint8_t d[64];
        Sha512Ctx c;
        rt_crypto_sha512_init(&c);
        if (len > 0) rt_crypto_sha512_update(&c, in, len);
        rt_crypto_sha512_final(&c, d);
        return v_bytes(d, 64);
    }
    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 2;
    j->in_len = len;
    j->in = (uint8_t *)malloc(len);
    j->out = (uint8_t *)malloc(64);
    memcpy(j->in, in, len);
    if (!exec_crypto_job(j, true)) { rt_panic("dirty pool overloaded"); }
    V res = v_bytes(j->out, 64);
    rt_release();
    return res;
}

V instar_crypto_hmac_sha256(int n, V *args) {
    if (n < 2) rt_panic("hmac_sha256 requires key and data");
    const uint8_t *key = v_bytes_ptr(args[0]);
    size_t klen = v_bytes_len(args[0]);
    const uint8_t *in = v_bytes_ptr(args[1]);
    size_t len = v_bytes_len(args[1]);
    if (klen > RT_CRYPTO_MAX_BYTES || len > RT_CRYPTO_MAX_BYTES) rt_panic("hmac input exceeds 16 MiB");
    if (klen + len <= RT_CRYPTO_DIRTY_BYTES) {
        uint8_t d[32];
        rt_crypto_hmac_sha256_raw(key, klen, in, len, d);
        return v_bytes(d, 32);
    }
    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 3;
    j->mac_key = copy_input(args[0], &j->mac_key_len);
    j->in = copy_input(args[1], &j->in_len);
    j->out = (uint8_t *)malloc(32);
    if (!exec_crypto_job(j, true)) { rt_panic("dirty pool overloaded"); }
    V res = v_bytes(j->out, 32);
    rt_release();
    return res;
}

V instar_crypto_hkdf_sha256(int n, V *args) {
    if (n < 4) return rt_err(vs("hkdf_sha256 requires ikm, salt, info, len"));
    int64_t olen = args[3].i;
    if (olen < 0 || olen > 255 * 32) return rt_err(vs("invalid hkdf output length"));
    for (int i = 0; i < 3; i++)
        if (v_bytes_len(args[i]) > RT_CRYPTO_MAX_BYTES) return rt_err(vs("hkdf input too large"));

    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 9;
    j->in = copy_input(args[0], &j->in_len);
    j->mac_key = copy_input(args[1], &j->mac_key_len);
    j->aad = copy_input(args[2], &j->aad_len);
    j->out_len = (size_t)olen;
    j->out = (uint8_t *)malloc(olen > 0 ? (size_t)olen : 1);

    // Every 32 bytes of output read all of info again.
    size_t rounds = ((size_t)olen + 31) / 32;
    size_t work = j->in_len + j->mac_key_len + rounds * (j->aad_len + 64);
    if (!exec_crypto_job(j, work > RT_CRYPTO_DIRTY_BYTES)) return rt_err(vs("dirty pool overloaded"));
    V res = j->ok ? rt_ok(v_bytes(j->out, j->out_len)) : rt_err(vs("hkdf failed"));
    rt_release();
    return res;
}

V instar_crypto_aead_seal(int n, V *args) {
    if (n < 4) return rt_err(vs("aead_seal requires key, nonce, aad, plaintext"));
    if (v_bytes_len(args[0]) != 32) return rt_err(vs("key must be 32 bytes"));
    if (v_bytes_len(args[1]) != 12) return rt_err(vs("nonce must be 12 bytes"));
    size_t alen = v_bytes_len(args[2]);
    size_t plen = v_bytes_len(args[3]);
    if (alen > RT_CRYPTO_MAX_BYTES || plen > RT_CRYPTO_MAX_BYTES) return rt_err(vs("aead input too large"));

    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 4;
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    memcpy(j->nonce, v_bytes_ptr(args[1]), 12);
    j->aad_len = alen;
    if (alen > 0) { j->aad = (uint8_t *)malloc(alen); memcpy(j->aad, v_bytes_ptr(args[2]), alen); }
    j->in_len = plen;
    if (plen > 0) { j->in = (uint8_t *)malloc(plen); memcpy(j->in, v_bytes_ptr(args[3]), plen); }
    j->out_len = plen + 16;
    j->out = (uint8_t *)malloc(j->out_len);

    if (!exec_crypto_job(j, alen + plen > RT_CRYPTO_DIRTY_BYTES)) {
        rt_release();
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = rt_ok(v_bytes(j->out, j->out_len));
    rt_release();
    return res;
}

V instar_crypto_aead_open(int n, V *args) {
    if (n < 4) return rt_err(vs("aead_open requires key, nonce, aad, ciphertext"));
    if (v_bytes_len(args[0]) != 32) return rt_err(vs("key must be 32 bytes"));
    if (v_bytes_len(args[1]) != 12) return rt_err(vs("nonce must be 12 bytes"));
    size_t alen = v_bytes_len(args[2]);
    size_t clen = v_bytes_len(args[3]);
    if (clen < 16) return rt_err(vs("ciphertext truncated"));
    if (alen > RT_CRYPTO_MAX_BYTES || clen > RT_CRYPTO_MAX_BYTES + 16) return rt_err(vs("aead input too large"));

    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 5;
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    memcpy(j->nonce, v_bytes_ptr(args[1]), 12);
    j->aad_len = alen;
    if (alen > 0) { j->aad = (uint8_t *)malloc(alen); memcpy(j->aad, v_bytes_ptr(args[2]), alen); }
    j->in_len = clen;
    j->in = (uint8_t *)malloc(clen);
    memcpy(j->in, v_bytes_ptr(args[3]), clen);
    j->out_len = clen - 16;
    j->out = (uint8_t *)malloc(j->out_len > 0 ? j->out_len : 1);

    if (!exec_crypto_job(j, alen + clen > RT_CRYPTO_DIRTY_BYTES)) {
        rt_release();
        return rt_err(vs("dirty pool overloaded"));
    }
    if (!j->ok) {
        rt_release();
        return rt_err(vs("authentication failed"));
    }
    V res = rt_ok(v_bytes(j->out, j->out_len));
    rt_release();
    return res;
}

// X25519: returns 64-byte concat (public[32] || secret[32]) so crypto.ins slices cleanly into KeyPair
V instar_crypto_x25519_keypair(int n, V *args) {
    (void)n; (void)args;
    uint8_t sk[32], pk[32], pair[64];
    static const uint8_t basepoint[32] = {9};
    if (!rt_crypto_csprng_fill(sk, 32)) return rt_err(vs("csprng unavailable"));
    rt_crypto_x25519_scalarmult(pk, sk, basepoint);
    memcpy(pair, pk, 32);
    memcpy(pair + 32, sk, 32);
    V res = rt_ok(v_bytes(pair, 64));
    secure_zero(sk, sizeof(sk));
    secure_zero(pair, sizeof(pair));
    return res;
}

V instar_crypto_x25519_public(int n, V *args) {
    if (n < 1 || v_bytes_len(args[0]) != 32) return rt_err(vs("secret key must be 32 bytes"));
    static const uint8_t basepoint[32] = {9};
    uint8_t pk[32];
    rt_crypto_x25519_scalarmult(pk, v_bytes_ptr(args[0]), basepoint);
    return rt_ok(v_bytes(pk, 32));
}

V instar_crypto_x25519_shared(int n, V *args) {
    if (n < 2) return rt_err(vs("x25519_shared requires secret_key and peer_public"));
    if (v_bytes_len(args[0]) != 32 || v_bytes_len(args[1]) != 32) return rt_err(vs("keys must be 32 bytes"));
    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 6;
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    j->in_len = 32;
    j->in = (uint8_t *)malloc(32);
    memcpy(j->in, v_bytes_ptr(args[1]), 32);
    j->out = (uint8_t *)malloc(32);
    j->out_len = 32;
    if (!exec_crypto_job(j, true)) { return rt_err(vs("dirty pool overloaded")); }
    if (!j->ok) { rt_release(); return rt_err(vs("low-order public key")); }
    V res = rt_ok(v_bytes(j->out, 32));
    rt_release();
    return res;
}

// Ed25519: returns 96-byte concat (public[32] || secret[64]) so crypto.ins slices into KeyPair
V instar_crypto_ed25519_from_seed(int n, V *args) {
    if (n < 1 || v_bytes_len(args[0]) != 32) return rt_err(vs("seed must be 32 bytes"));
    uint8_t pk[32], sk[64], pair[96];
    rt_crypto_ed25519_from_seed_raw(v_bytes_ptr(args[0]), pk, sk);
    memcpy(pair, pk, 32);
    memcpy(pair + 32, sk, 64);
    V res = rt_ok(v_bytes(pair, 96));
    secure_zero(sk, sizeof(sk));
    secure_zero(pair, sizeof(pair));
    return res;
}

V instar_crypto_ed25519_keypair(int n, V *args) {
    (void)n; (void)args;
    uint8_t seed[32], pk[32], sk[64], pair[96];
    if (!rt_crypto_csprng_fill(seed, 32)) return rt_err(vs("csprng unavailable"));
    rt_crypto_ed25519_from_seed_raw(seed, pk, sk);
    memcpy(pair, pk, 32);
    memcpy(pair + 32, sk, 64);
    V res = rt_ok(v_bytes(pair, 96));
    secure_zero(seed, sizeof(seed));
    secure_zero(sk, sizeof(sk));
    secure_zero(pair, sizeof(pair));
    return res;
}

V instar_crypto_ed25519_sign(int n, V *args) {
    if (n < 2) return rt_err(vs("ed25519_sign requires secret_key and message"));
    size_t sklen = v_bytes_len(args[0]);
    if (sklen != 64 && sklen != 32) return rt_err(vs("secret key must be 32-byte seed or 64-byte secret"));
    size_t mlen = v_bytes_len(args[1]);
    if (mlen > RT_CRYPTO_MAX_BYTES) return rt_err(vs("message too large"));

    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 7;
    if (sklen == 32) {
        uint8_t pk[32];
        rt_crypto_ed25519_from_seed_raw(v_bytes_ptr(args[0]), pk, j->key);
    } else {
        memcpy(j->key, v_bytes_ptr(args[0]), 64);
    }
    j->in_len = mlen;
    if (mlen > 0) { j->in = (uint8_t *)malloc(mlen); memcpy(j->in, v_bytes_ptr(args[1]), mlen); }
    j->out = (uint8_t *)malloc(64);
    j->out_len = 64;

    if (!exec_crypto_job(j, true)) { return rt_err(vs("dirty pool overloaded")); }
    V res = rt_ok(v_bytes(j->out, 64));
    rt_release();
    return res;
}

V instar_crypto_ed25519_verify(int n, V *args) {
    if (n < 3) return vb(false);
    if (v_bytes_len(args[0]) != 32 || v_bytes_len(args[2]) != 64) return vb(false);
    size_t mlen = v_bytes_len(args[1]);
    if (mlen > RT_CRYPTO_MAX_BYTES) return vb(false);

    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    j->op = 8;
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    memcpy(j->sig, v_bytes_ptr(args[2]), 64);
    j->in_len = mlen;
    if (mlen > 0) { j->in = (uint8_t *)malloc(mlen); memcpy(j->in, v_bytes_ptr(args[1]), mlen); }
    if (!exec_crypto_job(j, true)) { return vb(false); }
    bool ok = j->ok;
    rt_release();
    return vb(ok);
}

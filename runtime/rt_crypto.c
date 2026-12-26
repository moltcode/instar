// Libsodium primitives for std::crypto. Heavy jobs copy their inputs off the
// actor heap before running in the dirty pool.

#include "rt_internal.h"
#include "rt_crypto_internal.h"
#include <sodium.h>
#include <stdlib.h>

#define RT_CRYPTO_DIRTY_BYTES 4096U

static pthread_once_t sodium_once = PTHREAD_ONCE_INIT;
static bool sodium_ready;

static void init_sodium(void) {
    sodium_ready = sodium_init() >= 0;
}

bool rt_crypto_sodium_ready(void) {
    return pthread_once(&sodium_once, init_sodium) == 0 && sodium_ready;
}

typedef enum {
    SHA256, SHA512, HMAC_SHA256, HKDF_SHA256, AEAD_SEAL, AEAD_OPEN,
    X25519_SHARED, ED25519_SIGN, ED25519_VERIFY
} CryptoOp;

typedef struct {
    CryptoOp op;
    uint8_t key[64];
    uint8_t nonce[12];
    uint8_t sig[64];
    bool sign_from_seed;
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
    if (j->mac_key) { sodium_memzero(j->mac_key, j->mac_key_len); free(j->mac_key); }
    if (j->aad) { sodium_memzero(j->aad, j->aad_len); free(j->aad); }
    if (j->in) { sodium_memzero(j->in, j->in_len); free(j->in); }
    if (j->out) { sodium_memzero(j->out, j->out_len); free(j->out); }
    sodium_memzero(j, sizeof(*j));
    free(j);
}

static void hmac_sha256(const uint8_t *key, size_t key_len,
                        const uint8_t *data, size_t len, uint8_t out[32]) {
    crypto_auth_hmacsha256_state state;
    crypto_auth_hmacsha256_init(&state, key, key_len);
    crypto_auth_hmacsha256_update(&state, data, len);
    crypto_auth_hmacsha256_final(&state, out);
    sodium_memzero(&state, sizeof(state));
}

// RFC 5869 extract and expand, using the streaming HMAC API in libsodium 1.0.18.
static void hkdf_sha256(CryptoJob *j) {
    if (j->out_len == 0) return;
    const uint8_t zero_salt[32] = {0};
    const uint8_t *salt = j->mac_key_len ? j->mac_key : zero_salt;
    size_t salt_len = j->mac_key_len ? j->mac_key_len : sizeof(zero_salt);
    uint8_t prk[32], block[32];
    hmac_sha256(salt, salt_len, j->in, j->in_len, prk);

    crypto_auth_hmacsha256_state state;
    uint8_t counter = 1;
    for (size_t written = 0; written < j->out_len; written += sizeof(block), counter++) {
        crypto_auth_hmacsha256_init(&state, prk, sizeof(prk));
        if (written > 0) crypto_auth_hmacsha256_update(&state, block, sizeof(block));
        crypto_auth_hmacsha256_update(&state, j->aad, j->aad_len);
        crypto_auth_hmacsha256_update(&state, &counter, sizeof(counter));
        crypto_auth_hmacsha256_final(&state, block);
        size_t left = j->out_len - written;
        memcpy(j->out + written, block, left < sizeof(block) ? left : sizeof(block));
    }
    sodium_memzero(&state, sizeof(state));
    sodium_memzero(prk, sizeof(prk));
    sodium_memzero(block, sizeof(block));
}

static bool ed25519_sign(CryptoJob *j) {
    if (!j->sign_from_seed)
        return crypto_sign_ed25519_detached(j->out, NULL, j->in, j->in_len, j->key) == 0;

    uint8_t pk[32], sk[64];
    bool ok = crypto_sign_ed25519_seed_keypair(pk, sk, j->key) == 0 &&
              crypto_sign_ed25519_detached(j->out, NULL, j->in, j->in_len, sk) == 0;
    sodium_memzero(sk, sizeof(sk));
    return ok;
}

static void run_crypto_job(void *ud) {
    CryptoJob *j = ud;
    switch (j->op) {
    case SHA256:
        crypto_hash_sha256(j->out, j->in, j->in_len);
        break;
    case SHA512:
        crypto_hash_sha512(j->out, j->in, j->in_len);
        break;
    case HMAC_SHA256:
        hmac_sha256(j->mac_key, j->mac_key_len, j->in, j->in_len, j->out);
        break;
    case HKDF_SHA256:
        hkdf_sha256(j);
        break;
    case AEAD_SEAL:
        j->ok = crypto_aead_chacha20poly1305_ietf_encrypt(
            j->out, NULL, j->in, j->in_len, j->aad, j->aad_len, NULL, j->nonce, j->key) == 0;
        break;
    case AEAD_OPEN:
        j->ok = crypto_aead_chacha20poly1305_ietf_decrypt(
            j->out, NULL, NULL, j->in, j->in_len, j->aad, j->aad_len, j->nonce, j->key) == 0;
        break;
    case X25519_SHARED:
        // Sodium rejects small-order peer keys.
        j->ok = crypto_scalarmult_curve25519(j->out, j->key, j->in) == 0;
        break;
    case ED25519_SIGN:
        j->ok = ed25519_sign(j);
        break;
    case ED25519_VERIFY:
        j->ok = crypto_sign_ed25519_verify_detached(j->sig, j->in, j->in_len, j->key) == 0;
        break;
    }
}

// The actor holds the job from here on, so a panic wipes and frees it too.
static CryptoJob *new_crypto_job(CryptoOp op) {
    CryptoJob *j = (CryptoJob *)calloc(1, sizeof(CryptoJob));
    if (!j) rt_panic("out of memory");
    j->op = op;
    rt_hold(cleanup_crypto_job, j);
    return j;
}

static uint8_t *job_alloc(size_t len) {
    uint8_t *p = (uint8_t *)malloc(len > 0 ? len : 1);
    if (!p) rt_panic("out of memory");
    return p;
}

// `*len` is set last: cleanup wipes that many bytes.
static void job_copy(uint8_t **to, size_t *len, V bytes) {
    size_t n = v_bytes_len(bytes);
    *to = job_alloc(n);
    if (n > 0) memcpy(*to, v_bytes_ptr(bytes), n);
    *len = n;
}

static void job_output(CryptoJob *j, size_t len) {
    j->out = job_alloc(len);
    j->out_len = len;
}

static bool exec_crypto_job(CryptoJob *j, bool offload) {
    if (offload && rt_sched && rt_sched->current) {
        return rt_dirty_submit_owned(run_crypto_job, cleanup_crypto_job, j);
    }
    run_crypto_job(j);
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
    if (!rt_crypto_sodium_ready()) rt_panic("libsodium initialization failed");
    if (len <= RT_CRYPTO_DIRTY_BYTES) {
        uint8_t d[32];
        crypto_hash_sha256(d, in, len);
        return v_bytes(d, 32);
    }
    CryptoJob *j = new_crypto_job(SHA256);
    job_copy(&j->in, &j->in_len, args[0]);
    job_output(j, 32);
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
    if (!rt_crypto_sodium_ready()) rt_panic("libsodium initialization failed");
    if (len <= RT_CRYPTO_DIRTY_BYTES) {
        uint8_t d[64];
        crypto_hash_sha512(d, in, len);
        return v_bytes(d, 64);
    }
    CryptoJob *j = new_crypto_job(SHA512);
    job_copy(&j->in, &j->in_len, args[0]);
    job_output(j, 64);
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
    if (!rt_crypto_sodium_ready()) rt_panic("libsodium initialization failed");
    if (klen + len <= RT_CRYPTO_DIRTY_BYTES) {
        uint8_t d[32];
        hmac_sha256(key, klen, in, len, d);
        return v_bytes(d, 32);
    }
    CryptoJob *j = new_crypto_job(HMAC_SHA256);
    job_copy(&j->mac_key, &j->mac_key_len, args[0]);
    job_copy(&j->in, &j->in_len, args[1]);
    job_output(j, 32);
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

    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));
    CryptoJob *j = new_crypto_job(HKDF_SHA256);
    job_copy(&j->in, &j->in_len, args[0]);
    job_copy(&j->mac_key, &j->mac_key_len, args[1]);
    job_copy(&j->aad, &j->aad_len, args[2]);
    job_output(j, (size_t)olen);

    // Every 32 bytes of output read all of info again.
    size_t rounds = ((size_t)olen + 31) / 32;
    size_t work = j->in_len + j->mac_key_len + rounds * (j->aad_len + 64);
    if (!exec_crypto_job(j, work > RT_CRYPTO_DIRTY_BYTES)) return rt_err(vs("dirty pool overloaded"));
    V res = rt_ok(v_bytes(j->out, j->out_len));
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

    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));
    CryptoJob *j = new_crypto_job(AEAD_SEAL);
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    memcpy(j->nonce, v_bytes_ptr(args[1]), 12);
    job_copy(&j->aad, &j->aad_len, args[2]);
    job_copy(&j->in, &j->in_len, args[3]);
    job_output(j, plen + 16);

    if (!exec_crypto_job(j, alen + plen > RT_CRYPTO_DIRTY_BYTES))
        return rt_err(vs("dirty pool overloaded"));
    V res = j->ok ? rt_ok(v_bytes(j->out, j->out_len)) : rt_err(vs("encryption failed"));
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

    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));
    CryptoJob *j = new_crypto_job(AEAD_OPEN);
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    memcpy(j->nonce, v_bytes_ptr(args[1]), 12);
    job_copy(&j->aad, &j->aad_len, args[2]);
    job_copy(&j->in, &j->in_len, args[3]);
    job_output(j, clen - 16);

    if (!exec_crypto_job(j, alen + clen > RT_CRYPTO_DIRTY_BYTES))
        return rt_err(vs("dirty pool overloaded"));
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
    if (!rt_crypto_sodium_ready()) return rt_err(vs("csprng unavailable"));
    uint8_t pair[64];
    randombytes_buf(pair + 32, 32);
    bool ok = crypto_scalarmult_curve25519_base(pair, pair + 32) == 0;
    V res = ok ? rt_ok(v_bytes(pair, sizeof(pair))) : rt_err(vs("key generation failed"));
    sodium_memzero(pair, sizeof(pair));
    return res;
}

V instar_crypto_x25519_public(int n, V *args) {
    if (n < 1 || v_bytes_len(args[0]) != 32) return rt_err(vs("secret key must be 32 bytes"));
    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));
    uint8_t pk[32];
    if (crypto_scalarmult_curve25519_base(pk, v_bytes_ptr(args[0])) != 0)
        return rt_err(vs("public key derivation failed"));
    return rt_ok(v_bytes(pk, sizeof(pk)));
}

V instar_crypto_x25519_shared(int n, V *args) {
    if (n < 2) return rt_err(vs("x25519_shared requires secret_key and peer_public"));
    if (v_bytes_len(args[0]) != 32 || v_bytes_len(args[1]) != 32) return rt_err(vs("keys must be 32 bytes"));
    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));
    CryptoJob *j = new_crypto_job(X25519_SHARED);
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    job_copy(&j->in, &j->in_len, args[1]);
    job_output(j, 32);
    if (!exec_crypto_job(j, true)) { return rt_err(vs("dirty pool overloaded")); }
    if (!j->ok) { rt_release(); return rt_err(vs("low-order public key")); }
    V res = rt_ok(v_bytes(j->out, 32));
    rt_release();
    return res;
}

// Ed25519: returns 96-byte concat (public[32] || secret[64]) so crypto.ins slices into KeyPair
V instar_crypto_ed25519_from_seed(int n, V *args) {
    if (n < 1 || v_bytes_len(args[0]) != 32) return rt_err(vs("seed must be 32 bytes"));
    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));
    uint8_t pair[96];
    bool ok = crypto_sign_ed25519_seed_keypair(pair, pair + 32, v_bytes_ptr(args[0])) == 0;
    V res = ok ? rt_ok(v_bytes(pair, sizeof(pair))) : rt_err(vs("key derivation failed"));
    sodium_memzero(pair, sizeof(pair));
    return res;
}

V instar_crypto_ed25519_keypair(int n, V *args) {
    (void)n; (void)args;
    if (!rt_crypto_sodium_ready()) return rt_err(vs("csprng unavailable"));
    uint8_t pair[96];
    bool ok = crypto_sign_ed25519_keypair(pair, pair + 32) == 0;
    V res = ok ? rt_ok(v_bytes(pair, sizeof(pair))) : rt_err(vs("key generation failed"));
    sodium_memzero(pair, sizeof(pair));
    return res;
}

V instar_crypto_ed25519_sign(int n, V *args) {
    if (n < 2) return rt_err(vs("ed25519_sign requires secret_key and message"));
    size_t sklen = v_bytes_len(args[0]);
    if (sklen != 64 && sklen != 32) return rt_err(vs("secret key must be 32-byte seed or 64-byte secret"));
    size_t mlen = v_bytes_len(args[1]);
    if (mlen > RT_CRYPTO_MAX_BYTES) return rt_err(vs("message too large"));

    if (!rt_crypto_sodium_ready()) return rt_err(vs("libsodium initialization failed"));
    CryptoJob *j = new_crypto_job(ED25519_SIGN);
    j->sign_from_seed = sklen == 32;
    memcpy(j->key, v_bytes_ptr(args[0]), sklen);
    job_copy(&j->in, &j->in_len, args[1]);
    job_output(j, 64);

    if (!exec_crypto_job(j, true)) { return rt_err(vs("dirty pool overloaded")); }
    V res = j->ok ? rt_ok(v_bytes(j->out, j->out_len)) : rt_err(vs("signing failed"));
    rt_release();
    return res;
}

V instar_crypto_ed25519_verify(int n, V *args) {
    if (n < 3) return vb(false);
    if (v_bytes_len(args[0]) != 32 || v_bytes_len(args[2]) != 64) return vb(false);
    size_t mlen = v_bytes_len(args[1]);
    if (mlen > RT_CRYPTO_MAX_BYTES) return vb(false);

    if (!rt_crypto_sodium_ready()) return vb(false);
    CryptoJob *j = new_crypto_job(ED25519_VERIFY);
    memcpy(j->key, v_bytes_ptr(args[0]), 32);
    memcpy(j->sig, v_bytes_ptr(args[2]), 64);
    job_copy(&j->in, &j->in_len, args[1]);
    if (!exec_crypto_job(j, true)) { return vb(false); }
    bool ok = j->ok;
    rt_release();
    return vb(ok);
}

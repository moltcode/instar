#ifndef INSTAR_RT_CRYPTO_INTERNAL_H
#define INSTAR_RT_CRYPTO_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define RT_CRYPTO_MAX_BYTES   (16U * 1024U * 1024U)

// The barrier makes the compiler assume that the zeros are read, so it can't drop the memset.
static inline void secure_zero(void *p, size_t n) {
    if (n == 0) return;
    memset(p, 0, n);
    __asm__ __volatile__("" : : "r"(p) : "memory");
}

typedef struct {
    uint64_t s[8];
    uint64_t total_lo, total_hi;
    uint8_t buf[128];
    size_t len;
} Sha512Ctx;

bool rt_crypto_ct_memeq(const uint8_t *a, size_t la, const uint8_t *b, size_t lb);
bool rt_crypto_csprng_fill(uint8_t *out, size_t n); // false leaves `out` unusable: stop there
void rt_crypto_sha256_oneshot(const uint8_t *data, size_t n, uint8_t out[32]);
void rt_crypto_hmac_sha256_raw(const uint8_t *key, size_t klen,
                            const uint8_t *data, size_t dlen, uint8_t out[32]);
bool rt_crypto_hkdf_sha256_raw(const uint8_t *ikm, size_t ikm_len,
                               const uint8_t *salt, size_t salt_len,
                               const uint8_t *info, size_t info_len,
                               uint8_t *okm, size_t okm_len);
void rt_crypto_sha512_init(Sha512Ctx *c);
void rt_crypto_sha512_update(Sha512Ctx *c, const uint8_t *data, size_t n);
void rt_crypto_sha512_final(Sha512Ctx *c, uint8_t out[64]);
void rt_crypto_chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         const uint8_t *in, uint8_t *out, size_t n);
void rt_crypto_aead_mac(const uint8_t key[32], const uint8_t nonce[12],
                     const uint8_t *aad, size_t aad_len,
                     const uint8_t *ct, size_t ct_len, uint8_t tag[16]);
void rt_crypto_x25519_scalarmult(uint8_t q[32], const uint8_t n[32], const uint8_t p[32]);
void rt_crypto_ed25519_from_seed_raw(const uint8_t seed[32], uint8_t pk[32], uint8_t sk[64]);
void rt_crypto_ed25519_sign_raw(const uint8_t sk[64], const uint8_t *msg, size_t mlen, uint8_t sig[64]);
bool rt_crypto_ed25519_verify_raw(const uint8_t pk[32], const uint8_t *msg, size_t mlen, const uint8_t sig[64]);

#endif

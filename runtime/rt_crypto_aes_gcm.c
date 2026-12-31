// Keep EVP in its own object so programs using only libsodium can link without OpenSSL.
#include "rt_crypto_internal.h"
#include <openssl/evp.h>

static bool aes256_gcm(bool seal, const uint8_t *key, const uint8_t *nonce,
                       const uint8_t *aad, size_t aad_len, uint8_t *in, size_t in_len,
                       uint8_t *out) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    // The shared AEAD entry point checks the 12-byte GCM IV and 16 MiB input caps.
    int payload_len = (int)(seal ? in_len : in_len - RT_CRYPTO_TAG_BYTES);
    int written = 0;
    int final_len = 0;
    uint8_t final[EVP_MAX_BLOCK_LENGTH];
    bool ok = EVP_CipherInit_ex(ctx, EVP_aes_256_gcm(), NULL, key, nonce, seal) == 1 &&
              (aad_len == 0 || EVP_CipherUpdate(ctx, NULL, &written, aad, (int)aad_len) == 1) &&
              EVP_CipherUpdate(ctx, out, &written, in, payload_len) == 1 &&
              written == payload_len &&
              (seal || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, RT_CRYPTO_TAG_BYTES,
                                           in + payload_len) == 1) &&
              EVP_CipherFinal_ex(ctx, final, &final_len) == 1 && final_len == 0 &&
              (!seal || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, RT_CRYPTO_TAG_BYTES,
                                            out + payload_len) == 1);
    OPENSSL_cleanse(final, sizeof(final));
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

V instar_crypto_aes256_gcm_seal(int n, V *args) {
    return rt_crypto_aead(n, args, true, aes256_gcm);
}

V instar_crypto_aes256_gcm_open(int n, V *args) {
    return rt_crypto_aead(n, args, false, aes256_gcm);
}

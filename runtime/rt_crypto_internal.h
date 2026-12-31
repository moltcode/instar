#ifndef INSTAR_RT_CRYPTO_INTERNAL_H
#define INSTAR_RT_CRYPTO_INTERNAL_H

#include "../value.h"
#include <stdbool.h>

#define RT_CRYPTO_MAX_BYTES (16U * 1024U * 1024U)

#define RT_CRYPTO_TAG_BYTES 16U

typedef bool (*RtCryptoAead)(bool seal, const uint8_t *key, const uint8_t *nonce,
                            const uint8_t *aad, size_t aad_len, uint8_t *in, size_t in_len,
                            uint8_t *out);

bool rt_crypto_sodium_ready(void);
V rt_crypto_aead(int n, V *args, bool seal, RtCryptoAead aead);

#endif

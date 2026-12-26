#ifndef INSTAR_RT_CRYPTO_INTERNAL_H
#define INSTAR_RT_CRYPTO_INTERNAL_H

#include <stdbool.h>

#define RT_CRYPTO_MAX_BYTES (16U * 1024U * 1024U)

bool rt_crypto_sodium_ready(void);

#endif

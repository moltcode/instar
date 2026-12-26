#ifndef INSTAR_RT_CSPRNG_H
#define INSTAR_RT_CSPRNG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// On failure, the caller must discard the output, which may be partially filled.
bool rt_csprng_fill(uint8_t *out, size_t n);

#endif

#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_encoding_internal.h"
#include "rt_sys_fs_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// CSPRNG Helper (never touches Keychain; uses arc4random_buf / /dev/urandom)
// ---------------------------------------------------------------------------

bool sys_random_bytes(uint8_t *out, size_t len) {
#ifdef __APPLE__
    arc4random_buf(out, len);
    return true;
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, out + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    close(fd);
    return off == len;
#endif
}

// UUIDv4 & Time-Ordered UUIDv7 (std::uuid)
static V sys_format_uuid(const uint8_t b[16]) {
    char out[37];
    snprintf(out, sizeof(out),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return vs(out);
}

V instar_sys_uuid_v4(int n, V *args) {
    (void)n; (void)args;
    uint8_t b[16];
    if (!sys_random_bytes(b, 16)) lm_fail("CSPRNG failure generating UUIDv4");
    b[6] = (uint8_t)((b[6] & 0x0FU) | 0x40U);
    b[8] = (uint8_t)((b[8] & 0x3FU) | 0x80U);
    return sys_format_uuid(b);
}

V instar_sys_uuid_v7(int n, V *args) {
    (void)n; (void)args;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
    uint8_t b[16];
    if (!sys_random_bytes(b, 16)) lm_fail("CSPRNG failure generating UUIDv7");
    b[0] = (uint8_t)((ms >> 40) & 0xFFU);
    b[1] = (uint8_t)((ms >> 32) & 0xFFU);
    b[2] = (uint8_t)((ms >> 24) & 0xFFU);
    b[3] = (uint8_t)((ms >> 16) & 0xFFU);
    b[4] = (uint8_t)((ms >> 8) & 0xFFU);
    b[5] = (uint8_t)(ms & 0xFFU);
    b[6] = (uint8_t)((b[6] & 0x0FU) | 0x70U);
    b[8] = (uint8_t)((b[8] & 0x3FU) | 0x80U);
    return sys_format_uuid(b);
}

V instar_sys_uuid_is_valid(int n, V *args) {
    if (n < 1 || size(args[0]) != 36) return vb(false);
    const char *s = str(args[0]);
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return vb(false);
        } else if (sys_hex_nibble(s[i]) < 0) {
            return vb(false);
        }
    }
    return vb(true);
}

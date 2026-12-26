#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_csprng.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/random.h>
#endif

bool rt_csprng_fill(uint8_t *out, size_t n) {
    if (n == 0) return true;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, n);
    return true;
#else
    size_t off = 0;
#ifdef __linux__
    // Needs no descriptor, so a process that has run out of them still gets random bytes.
    while (off < n) {
        ssize_t r = getrandom(out + off, n - off, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        off += (size_t)r;
    }
#else
    int fd;
    do {
        fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return false;
    while (off < n) {
        ssize_t r = read(fd, out + off, n - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
#endif
    return off == n;
#endif
}

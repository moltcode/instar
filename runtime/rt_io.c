#define _POSIX_C_SOURCE 200809L
#include "rt_internal.h"
#include <errno.h>
#include <string.h>

V instar_io_kind(int n, V *args) {
    (void)n;
    const char *name;
    switch (args[0].i) {
        case ENOENT: name = "IoNotFound"; break;
        case EACCES: case EPERM: name = "IoPermissionDenied"; break;
        case ECONNREFUSED: name = "IoConnectionRefused"; break;
        case ECONNRESET: name = "IoConnectionReset"; break;
        case ECONNABORTED: name = "IoConnectionAborted"; break;
        case ENOTCONN: name = "IoNotConnected"; break;
        case EADDRINUSE: name = "IoAddrInUse"; break;
        case EADDRNOTAVAIL: name = "IoAddrNotAvailable"; break;
        case EPIPE: name = "IoBrokenPipe"; break;
        case EEXIST: name = "IoAlreadyExists"; break;
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
            name = "IoWouldBlock"; break;
        case EINVAL: name = "IoInvalidInput"; break;
        case ETIMEDOUT: name = "IoTimedOut"; break;
        case EINTR: name = "IoInterrupted"; break;
        case ENOSYS: case EOPNOTSUPP: name = "IoUnsupported"; break;
        case ENOMEM: name = "IoOutOfMemory"; break;
        default: name = "IoOther"; break;
    }
    return tag(name, 0, NULL);
}

V instar_io_message(int n, V *args) {
    (void)n;
    char message[256];
    if (strerror_r((int)args[0].i, message, sizeof(message)) != 0)
        return vs("unknown I/O error");
    return vs(message);
}

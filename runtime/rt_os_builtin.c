#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include "../utf8.h"
#include <errno.h>
#include <limits.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "capture.inc"

V B_os_capture(V command, V args) { return capture_command(command, args); }

V B_eprint(V v) {
    flockfile(stderr);
    if (v.kind == V_STRING) fwrite(str(v), 1, (size_t)size(v), stderr);
    else show(stderr, v);
    fputc('\n', stderr);
    funlockfile(stderr);
    return VUNIT;
}

V B_env_get(V name) {
    const char *val = rt_c_string(name) ? getenv(str(name)) : NULL;
    return val ? rt_some(rt_text(val, strlen(val))) : rt_none();
}

V B_os_cwd(void) {
    char buf[4096];
    return getcwd(buf, sizeof(buf)) ? rt_text(buf, strlen(buf)) : vs("");
}

V instar_env_remove_var(int argc, V *argv) {
    (void)argc;
    if (!rt_c_string(argv[0])) return rt_err(vs("invalid environment variable name"));
    if (unsetenv(str(argv[0])) != 0) return rt_err(vs(strerror(errno)));
    return rt_ok(VUNIT);
}

V instar_env_current_exe(int argc, V *argv) {
    (void)argc;
    (void)argv;
#if defined(__APPLE__)
    uint32_t length = 0;
    (void)_NSGetExecutablePath(NULL, &length);
    char *path = malloc(length);
    if (!path) return rt_err(vs("out of memory"));
    char *resolved = _NSGetExecutablePath(path, &length) == 0 ? realpath(path, NULL) : NULL;
    free(path);
    if (!resolved) return rt_err(vs("cannot resolve executable path"));
    V output = rt_text(resolved, strlen(resolved));
    free(resolved);
    return rt_ok(output);
#elif defined(__linux__)
    char path[PATH_MAX];
    ssize_t size = readlink("/proc/self/exe", path, sizeof(path));
    if (size < 0) return rt_err(vs(strerror(errno)));
    if ((size_t)size == sizeof(path)) return rt_err(vs("executable path exceeds PATH_MAX"));
    return rt_ok(rt_text(path, (size_t)size));
#else
    return rt_err(vs("current executable path is unavailable"));
#endif
}

V instar_process_id(int argc, V *argv) {
    (void)argc;
    (void)argv;
    return vi((int64_t)getpid());
}

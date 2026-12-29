#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include "../utf8.h"
#include <errno.h>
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

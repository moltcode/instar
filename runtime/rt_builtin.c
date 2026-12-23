#include "rt_internal.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_argc = 0;
static char **g_argv = NULL;

void rt_set_args(int argc, char **argv) {
    // `instar run` and `instar test` hold their build cache until the program is running.
    const char *lock = getenv("INSTAR_CACHE_LOCK");
    if (lock) {
        int fd = atoi(lock);
        if (fd > STDERR_FILENO) close(fd);
        unsetenv("INSTAR_CACHE_LOCK");
    }
    g_argc = argc;
    g_argv = argv;
}

// Library functions that need more than one call into the runtime. The rest are in rt.h.
static V child_spec(V id, V start, const char *restart) {
    const char *keys[4] = { "id", "start", "restart", "shutdown" };
    V vals[4] = { id, start, tag(restart, 0, NULL), vd(5000) };
    return v_record(4, keys, vals);
}
V B_ChildSpec_permanent(V id, V start) { return child_spec(id, start, "Permanent"); }
V B_ChildSpec_transient(V id, V start) { return child_spec(id, start, "Transient"); }
V B_ChildSpec_temporary(V id, V start) { return child_spec(id, start, "Temporary"); }

V B_args(void) {
    V out = VUNIT;
    LmFrame frame = {lm_top, &out, 1};
    lm_top = &frame;
    out = lm_list_sized(g_argc);
    for (int i = 0; i < g_argc; i++) lm_list_put(out, i, rt_text(g_argv[i], strlen(g_argv[i])));
    return lm_return(&frame, out);
}

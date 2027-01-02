#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "driver_map.h"
#include "driver_internal.h"
#include <errno.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum { UI_MAX_ACTIONS = 64 };

struct UiAction {
    bool is_input;
    const char *spec; /* "id" for click, "id=text" for input */
};

static int parse_dim(const char *raw, int max, const char *flag) {
    char *end = NULL;
    errno = 0;
    long v = strtol(raw, &end, 10);
    if (errno || !*raw || *end || v < 1 || v > max)
        die(flag);
    return (int)v;
}

static int wait_child(pid_t pid, const char *what) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) ioerr(what);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
}

static bool is_prebuilt_binary(const char *app) {
    struct stat st;
    if (stat(app, &st)) return false;
    return S_ISREG(st.st_mode) && !ends(app, ".ins") && access(app, X_OK) == 0;
}

static char *make_env_entry(const char *key, const char *val) {
    size_t klen = strlen(key), vlen = strlen(val);
    char *s = malloc(klen + vlen + 2);
    if (!s) die("out of memory");
    memcpy(s, key, klen);
    s[klen] = '=';
    memcpy(s + klen + 1, val, vlen);
    s[klen + vlen + 1] = 0;
    return s;
}

static bool is_ui_env_key(const char *entry) {
    return strncmp(entry, "INSTAR_UI_", 10) == 0 &&
           strncmp(entry, "INSTAR_UI_BACKEND=", sizeof("INSTAR_UI_BACKEND=") - 1) != 0 &&
           strncmp(entry, "INSTAR_UI_PROFILE=", sizeof("INSTAR_UI_PROFILE=") - 1) != 0;
}

int instar_driver_ui(const char *root, const char *executable, int argc, char **argv) {
    if (argc < 2 || strcmp(argv[0], "shot") != 0)
        die("usage: instar ui shot <APP> [--out frame.png] [--layout out.json] "
            "[--width W] [--height H] [--scale 1..4] [--dark] [--click id] [--input id=text]");
    const char *app = NULL;
    const char *out_png = NULL;
    const char *out_layout = NULL;
    int width = 0, height = 0, scale = 1;
    bool dark = false;
    struct UiAction actions[UI_MAX_ACTIONS];
    int action_n = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) out_png = argv[++i];
        else if (!strcmp(argv[i], "--layout") && i + 1 < argc) out_layout = argv[++i];
        else if (!strcmp(argv[i], "--width") && i + 1 < argc)
            width = parse_dim(argv[++i], 4096, "--width must be 1..4096");
        else if (!strcmp(argv[i], "--height") && i + 1 < argc)
            height = parse_dim(argv[++i], 4096, "--height must be 1..4096");
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc)
            scale = parse_dim(argv[++i], 4, "--scale must be 1..4");
        else if (!strcmp(argv[i], "--dark")) dark = true;
        else if (!strcmp(argv[i], "--click") && i + 1 < argc) {
            if (action_n == UI_MAX_ACTIONS) die("at most 64 UI actions");
            actions[action_n++] = (struct UiAction){.is_input = false, .spec = argv[++i]};
        } else if (!strcmp(argv[i], "--input") && i + 1 < argc) {
            if (action_n == UI_MAX_ACTIONS) die("at most 64 UI actions");
            const char *spec = argv[++i];
            const char *eq = strchr(spec, '=');
            if (!eq || eq == spec) die("--input expects id=text");
            actions[action_n++] = (struct UiAction){.is_input = true, .spec = spec};
        } else if (argv[i][0] == '-') {
            die("invalid option for instar ui shot");
        } else if (!app) {
            app = argv[i];
        } else {
            die("unexpected extra argument for instar ui shot");
        }
    }
    if (!app) die("missing <APP> for instar ui shot");
    if (!out_png && !out_layout) out_png = "frame.png";

    char tmp_bin[PATH_MAX] = "";
    const char *run_bin = app;
    bool built_temp = false;
    if (!is_prebuilt_binary(app)) {
        char bin_dir[PATH_MAX];
        path(bin_dir, root, "bin");
        if (mkdir(bin_dir, 0700) && errno != EEXIST) ioerr(bin_dir);
        path(tmp_bin, bin_dir, "ui-shot.XXXXXX");
        int fd = mkstemp(tmp_bin);
        if (fd < 0) ioerr(tmp_bin);
        close(fd);
        unlink(tmp_bin);
        char *bargv[] = {(char *)executable, "build", (char *)app, "-o", tmp_bin, NULL};
        pid_t bpid;
        int rc = posix_spawn(&bpid, executable, NULL, NULL, bargv, environ);
        if (rc) { errno = rc; ioerr(executable); }
        int brc = wait_child(bpid, "instar build");
        if (brc != 0) {
            unlink(tmp_bin);
            return brc;
        }
        run_bin = tmp_bin;
        built_temp = true;
    }

    size_t base_n = 0;
    while (environ[base_n]) base_n++;
    size_t extra_cap = (size_t)action_n + 10;
    char **envp = malloc((base_n + extra_cap + 1) * sizeof *envp);
    if (!envp) die("out of memory");
    char **owned = malloc(extra_cap * sizeof *owned);
    if (!owned) die("out of memory");
    size_t env_n = 0, owned_n = 0;
    for (size_t i = 0; i < base_n; i++)
        if (!is_ui_env_key(environ[i])) envp[env_n++] = environ[i];

#define ADD_ENV(k, v) do { \
    char *_e = make_env_entry((k), (v)); \
    envp[env_n++] = _e; \
    owned[owned_n++] = _e; \
} while (0)

    ADD_ENV("INSTAR_UI_SHOT", "1");
    if (out_png && *out_png) ADD_ENV("INSTAR_UI_OUT", out_png);
    if (out_layout && *out_layout) ADD_ENV("INSTAR_UI_LAYOUT", out_layout);
    char num[32];
    if (width > 0) { snprintf(num, sizeof num, "%d", width); ADD_ENV("INSTAR_UI_WIDTH", num); }
    if (height > 0) { snprintf(num, sizeof num, "%d", height); ADD_ENV("INSTAR_UI_HEIGHT", num); }
    if (scale > 1) { snprintf(num, sizeof num, "%d", scale); ADD_ENV("INSTAR_UI_SCALE", num); }
    if (dark) ADD_ENV("INSTAR_UI_DARK", "1");
    snprintf(num, sizeof num, "%d", action_n);
    ADD_ENV("INSTAR_UI_ACTION_COUNT", num);
    for (int i = 0; i < action_n; i++) {
        char kbuf[48];
        snprintf(kbuf, sizeof kbuf, "INSTAR_UI_ACTION_%d", i);
        const char *pfx = actions[i].is_input ? "input:" : "click:";
        size_t plen = strlen(pfx), slen = strlen(actions[i].spec);
        char *val = malloc(plen + slen + 1);
        if (!val) die("out of memory");
        memcpy(val, pfx, plen);
        memcpy(val + plen, actions[i].spec, slen);
        val[plen + slen] = 0;
        ADD_ENV(kbuf, val);
        free(val);
    }
#undef ADD_ENV
    envp[env_n] = NULL;

    char *rargv[] = {(char *)run_bin, NULL};
    pid_t rpid;
    int rc = posix_spawn(&rpid, run_bin, NULL, NULL, rargv, envp);
    int exit_code = 1;
    if (rc) {
        errno = rc;
        perror(run_bin);
    } else {
        exit_code = wait_child(rpid, run_bin);
    }
    for (size_t i = 0; i < owned_n; i++) free(owned[i]);
    free(owned);
    free(envp);
    if (built_temp) unlink(tmp_bin);
    return exit_code;
}

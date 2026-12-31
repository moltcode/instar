#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "driver_internal.h"
#include "driver_pkg.h"
#include <ctype.h>
#include <inttypes.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

const char *instar_driver_canonical_target(const char *t) {
    if (!strcmp(t, "js")) return "js";
    if (!strcmp(t, "darwin-arm64") || !strcmp(t, "macos-arm64")) return "darwin-arm64";
    if (!strcmp(t, "darwin-amd64") || !strcmp(t, "darwin-x64") || !strcmp(t, "macos-x86_64")) return "darwin-amd64";
    if (!strcmp(t, "linux-arm64") || !strcmp(t, "linux-aarch64")) return "linux-arm64";
    if (!strcmp(t, "linux-amd64") || !strcmp(t, "linux-x64") || !strcmp(t, "linux-x86_64")) return "linux-amd64";
    die("unsupported --target (use js, darwin-arm64, darwin-amd64, linux-arm64, or linux-amd64)");
}

static bool have_prog(const char *prog) {
    const char *pathvar = getenv("PATH");
    if (!pathvar) return false;
    char copy[4096];
    snprintf(copy, sizeof copy, "%s", pathvar);
    for (char *tok = strtok(copy, ":"); tok; tok = strtok(NULL, ":")) {
        char cand[PATH_MAX];
        if (snprintf(cand, sizeof cand, "%s/%s", tok, prog) < (int)sizeof cand && !access(cand, X_OK))
            return true;
    }
    return false;
}
static void wait_cmd(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) ioerr("waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        exit(1);
}

static void run_cmd(const char *root, char **args) {
    char zglobal[PATH_MAX], zlocal[PATH_MAX];
    path(zglobal, root, "bin/zig-cache");
    path(zlocal, root, "bin/zig-local");
    setenv("ZIG_GLOBAL_CACHE_DIR", zglobal, 0);
    setenv("ZIG_LOCAL_CACHE_DIR", zlocal, 0);
    pid_t pid;
    int rc = posix_spawnp(&pid, args[0], NULL, NULL, args, environ);
    if (rc) {
        errno = rc;
        ioerr(args[0]);
    }
    wait_cmd(pid);
}

static bool host_target(const char *t) {
#if defined(__APPLE__) && defined(__aarch64__)
    return !strcmp(t, "darwin-arm64");
#elif defined(__APPLE__) && defined(__x86_64__)
    return !strcmp(t, "darwin-amd64");
#elif defined(__linux__) && defined(__aarch64__)
    return !strcmp(t, "linux-arm64");
#elif defined(__linux__) && defined(__x86_64__)
    return !strcmp(t, "linux-amd64");
#else
    (void)t;
    return false;
#endif
}

static int dependency_prefix(const char *root, const char *wrapper, char *script, char *mode, char **args) {
    path(script, root, wrapper);
    args[0] = "sh";
    args[1] = script;
    args[2] = mode;
    return 3;
}

static int setup_target_cc(const char *t, char **args, bool *is_darwin_out, bool *use_zig_ar) {
    bool t_darwin = !strncmp(t, "darwin-", 7);
    bool t_arm64 = ends(t, "-arm64");
    *is_darwin_out = t_darwin;
    *use_zig_ar = false;
    int i = 0;
#ifdef __APPLE__
    if (t_darwin) {
        char *cc = getenv("CC");
        args[i++] = (cc && *cc) ? cc : "cc";
#ifdef INSTAR_SDK
        args[i++] = "-isysroot";
        args[i++] = INSTAR_SDK;
#endif
        args[i++] = "-arch";
        args[i++] = t_arm64 ? "arm64" : "x86_64";
        return i;
    }
#endif
#ifdef __linux__
    if (host_target(t)) {
        char *cc = getenv("CC");
        args[i++] = (cc && *cc) ? cc : "cc";
        return i;
    }
#endif
    const char *override_cc = getenv("INSTAR_TARGET_CC");
    if (override_cc && *override_cc) {
        args[i++] = (char *)override_cc;
        return i;
    }
    if (!t_darwin) {
        const char *musl_gcc = t_arm64 ? "aarch64-linux-musl-gcc" : "x86_64-linux-musl-gcc";
        const char *gnu_gcc = t_arm64 ? "aarch64-linux-gnu-gcc" : "x86_64-linux-gnu-gcc";
        if (have_prog(musl_gcc)) {
            args[i++] = (char *)musl_gcc;
            args[i++] = "-static";
            return i;
        }
        if (have_prog(gnu_gcc)) {
            args[i++] = (char *)gnu_gcc;
            return i;
        }
        if (have_prog("zig")) {
            *use_zig_ar = true;
            args[i++] = "zig";
            args[i++] = "cc";
            args[i++] = "-target";
            args[i++] = t_arm64 ? "aarch64-linux-musl" : "x86_64-linux-musl";
            args[i++] = "-static";
            return i;
        }
    } else if (have_prog("zig")) {
        *use_zig_ar = true;
        args[i++] = "zig";
        args[i++] = "cc";
        args[i++] = "-target";
        args[i++] = t_arm64 ? "aarch64-macos" : "x86_64-macos";
        return i;
    }
    die("no cross-compiler found for --target (install zig, <arch>-linux-musl-gcc, or set INSTAR_TARGET_CC)");
}
static int collect_target_runtime(const char *root, const char *t, bool need_sql, bool need_crypto, bool need_tls, bool need_zlib, bool need_pg,
                                  char *val_obj, char out_objs[][PATH_MAX], int max_objs) {
    char tdir_rel[128], tdir[PATH_MAX], ready[PATH_MAX], stamp[PATH_MAX], rt_dir[PATH_MAX];
    // Give each dependency combination its own objects and readiness stamp.
    snprintf(tdir_rel, sizeof tdir_rel, "bin/target-%s-%s%s%s%s%s", t,
             need_sql ? "sql" : "core", need_crypto ? "-crypto" : "", need_tls ? "-tls" : "",
             need_zlib ? "-zlib" : "", need_pg ? "-pg" : "");
    path(tdir, root, tdir_rel);
    if (mkdir(tdir, 0700) && errno != EEXIST) ioerr(tdir);
    int lock = open(tdir, O_RDONLY | O_CLOEXEC);
    if (lock < 0 || flock(lock, LOCK_EX)) ioerr(tdir);

    char val_ref[PATH_MAX];
    path(val_obj, tdir, "value.o");
    path(ready, tdir, "ready");
    path(stamp, root, "runtime/libinstarrt.a");
    path(val_ref, root, "value.o");
    path(rt_dir, root, "runtime");
    bool t_arm64 = ends(t, "-arm64");

    struct stat st_rdy, st_val, st_ref, st_vref;
    bool cached = !stat(ready, &st_rdy) && !stat(val_obj, &st_val) && !stat(stamp, &st_ref) &&
                  !stat(val_ref, &st_vref) &&
                  st_rdy.st_mtime >= st_ref.st_mtime && st_val.st_mtime >= st_ref.st_mtime &&
                  st_rdy.st_mtime >= st_vref.st_mtime && st_val.st_mtime >= st_vref.st_mtime;

    bool is_darwin = false, zig_ar = false;
    bool host = host_target(t);
    char *cc_prefix[16];
    int pfx = cached ? 0 : setup_target_cc(t, cc_prefix, &is_darwin, &zig_ar);

    if (!cached) {
        char val_src[PATH_MAX];
        path(val_src, root, "value.c");
        char *args[32];
        int i = 0;
        for (int k = 0; k < pfx; k++) args[i++] = cc_prefix[k];
        args[i++] = "-std=c11";
        args[i++] = "-Os";
        args[i++] = "-ffunction-sections";
        args[i++] = "-fdata-sections";
        args[i++] = "-I";
        args[i++] = (char *)root;
        args[i++] = "-c";
        args[i++] = val_src;
        args[i++] = "-o";
        args[i++] = val_obj;
        args[i] = NULL;
        run_cmd(root, args);
    }

    int obj_n = 0;
    path(out_objs[obj_n], tdir, t_arm64 ? "ctx_arm64.o" : "ctx_x86_64.o");
    if (!cached) {
        char asm_src[PATH_MAX];
        path(asm_src, rt_dir, t_arm64 ? "ctx_arm64.S" : "ctx_x86_64.S");
        char *args[24];
        int i = 0;
        for (int k = 0; k < pfx; k++) args[i++] = cc_prefix[k];
        args[i++] = "-O2";
        args[i++] = "-c";
        args[i++] = asm_src;
        args[i++] = "-o";
        args[i++] = out_objs[obj_n];
        args[i] = NULL;
        run_cmd(root, args);
    }
    obj_n++;

    DIR *d = opendir(rt_dir);
    if (!d) ioerr(rt_dir);
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *nm = e->d_name;
        if (!ends(nm, ".c")) continue;
        if (strncmp(nm, "rt.", 3) && strncmp(nm, "rt_", 3)) continue;
        bool is_sql = !strncmp(nm, "rt_sql", 6);
        bool is_crypto = !strncmp(nm, "rt_crypto", 9);
        bool is_pg = !strcmp(nm, "rt_pg_tls.c");
        bool is_tls = !strcmp(nm, "rt_net_http_client.c") || !strcmp(nm, "rt_crypto_aes_gcm.c");
        bool is_zlib = !strcmp(nm, "rt_sys_compress.c");
        if ((is_sql && !need_sql) || (is_crypto && !need_crypto) || (is_tls && !need_tls) ||
            (is_zlib && !need_zlib) || (is_pg && !need_pg))
            continue;
        if (obj_n >= max_objs) die("too many runtime objects");
        char csrc[PATH_MAX], oname[128];
        path(csrc, rt_dir, nm);
        snprintf(oname, sizeof oname, "%.*s.o", (int)strlen(nm) - 2, nm);
        path(out_objs[obj_n], tdir, oname);
        if (!cached) {
            char *args[36];
            char script[PATH_MAX];
            int i = 0;
            if (host && is_sql)
                i = dependency_prefix(root, "sqlite-cc.sh", script, "--compile", args);
            if (host && is_crypto)
                i = dependency_prefix(root, "sodium-cc.sh", script, "--compile", args);
            if (host && (is_tls || is_pg))
                i = dependency_prefix(root, "tls-cc.sh", script, "--compile", args);
            if (host && is_zlib)
                i = dependency_prefix(root, "zlib-cc.sh", script, "--compile", args);
            for (int k = 0; k < pfx; k++) args[i++] = cc_prefix[k];
            args[i++] = "-std=c11";
            args[i++] = "-Os";
            args[i++] = "-ffunction-sections";
            args[i++] = "-fdata-sections";
            args[i++] = "-I";
            args[i++] = (char *)root;
            args[i++] = "-I";
            args[i++] = rt_dir;
            args[i++] = "-c";
            args[i++] = csrc;
            args[i++] = "-o";
            args[i++] = out_objs[obj_n];
            args[i] = NULL;
            run_cmd(root, args);
        }
        obj_n++;
    }
    closedir(d);

    if (!cached) {
        FILE *rf = fopen(ready, "wb");
        if (!rf || fclose(rf)) ioerr(ready);
    }
    close(lock);
    return obj_n;
}

#include "driver_native_pkg.inc"

void instar_driver_native(const struct NativeBuild *build, const char *cfile, const char *exe,
                          bool need_sql, bool need_crypto, bool need_tls, bool need_zlib, bool need_pg) {
    const char *root = build->root;
    char value[PATH_MAX], rt[PATH_MAX], dest[PATH_MAX];
    char target_objs[96][PATH_MAX];
    int target_obj_n = 0;
    if (exe[0] == '-') {
        path(dest, ".", exe);
        exe = dest;
    }
    char *args[160];
    char sqlite_cc[PATH_MAX], sodium_cc[PATH_MAX], tls_cc[PATH_MAX], zlib_cc[PATH_MAX];
    // Cross compilers resolve libraries in the target sysroot.
    bool host_link = !*build->target || host_target(build->target);
    int i = 0;
    if (host_link && need_sql)
        i += dependency_prefix(root, "sqlite-cc.sh", sqlite_cc, "--link", args + i);
    if (host_link && need_crypto)
        i += dependency_prefix(root, "sodium-cc.sh", sodium_cc, "--link", args + i);
    if (host_link && (need_tls || need_pg))
        i += dependency_prefix(root, "tls-cc.sh", tls_cc, "--link", args + i);
    if (host_link && need_zlib)
        i += dependency_prefix(root, "zlib-cc.sh", zlib_cc, "--link", args + i);
    bool is_darwin = false;
    int cc_start = i;
    if (*build->target) {
        bool zig_ar = false;
        target_obj_n = collect_target_runtime(root, build->target, need_sql, need_crypto, need_tls, need_zlib,
                                              need_pg, value, target_objs, 96);
        i += setup_target_cc(build->target, args + i, &is_darwin, &zig_ar);
    } else {
        path(value, root, "value.o");
        path(rt, root, "runtime/libinstarrt.a");
#ifdef __APPLE__
        is_darwin = true;
#endif
        char *cc = getenv("CC");
        args[i++] = (cc && *cc) ? cc : "cc";
#ifdef INSTAR_SDK
        args[i++] = "-isysroot";
        args[i++] = INSTAR_SDK;
#endif
    }
    struct NativeArgs objects = {0}, libs = {0};
    int native_lock = native_objects(build, is_darwin, host_link, args + cc_start, i - cc_start, &objects, &libs);
    args[i++] = "-std=c11";
    args[i++] = build->release ? "-O2" : "-O0";
    args[i++] = "-Wframe-larger-than=49152"; // entry.h promotes this diagnostic to an error
    if (build->release && !is_darwin) {
        args[i++] = "-ffunction-sections";
        args[i++] = "-fdata-sections";
    }
    args[i++] = "-I";
    args[i++] = (char *)root;
    args[i++] = (char *)cfile;
    for (int j = 0; j < build->link_count; j++) args[i++] = build->link_inputs[j];
    struct NativeArgs link = {0};
    for (int j = 0; j < i; j++) push_arg(&link, args[j]);
    append_args(&link, &objects);
    i = 0;
    args[i++] = value;
    if (*build->target) {
        for (int j = 0; j < target_obj_n; j++) args[i++] = target_objs[j];
    } else {
        args[i++] = rt;
    }
    for (int j = 0; j < i; j++) push_arg(&link, args[j]);
    append_args(&link, &libs);
    i = 0;
    if (build->release) {
        if (is_darwin) {
            args[i++] = "-Wl,-dead_strip";
            args[i++] = "-Wl,-x";
        } else {
            args[i++] = "-Wl,--gc-sections";
            args[i++] = "-s";
        }
    }
    args[i++] = "-lpthread";
    if (need_sql && !host_link)
        args[i++] = "-lsqlite3";
    if (need_crypto && !host_link)
        args[i++] = "-lsodium";
    if ((need_tls || need_pg) && !host_link) {
        args[i++] = "-lssl";
        args[i++] = "-lcrypto";
    }
    if (need_zlib && !host_link)
        args[i++] = "-lz";
    if (need_pg) {
        args[i++] = is_darwin ? "-licucore" : "-licuuc";
        if (!is_darwin && !host_link) args[i++] = "-licudata";
    }
    if (!is_darwin) {
        args[i++] = "-lm";
        if (host_link)
            args[i++] = "-lutil";
    }
    for (int j = 0; j < i; j++) push_arg(&link, args[j]);
    push_arg(&link, "-o");
    push_arg(&link, exe);
    run_cmd(root, link.items);
    free_args(&link);
    free_args(&objects);
    free_args(&libs);
    if (native_lock >= 0) close(native_lock);
}

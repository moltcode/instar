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

enum {
    TU_FN_THRESHOLD = 128,
    TU_MIN_PER_SHARD = 16,
    TU_AUTO_MAX_JOBS = 16,
    TU_MAX_JOBS = 64,
};

static char active_tu_dir[PATH_MAX];
static int active_tu_count;

static void tu_name(char *buf, size_t cap, int idx, int total, const char *ext) {
    int width = total > 100 ? 3 : 2;
    snprintf(buf, cap, "tu_%0*d.%s", width, idx, ext);
}

static void cleanup_tu_dir(const char *dir, int total) {
    if (!dir || !*dir) return;
    char p[PATH_MAX];
    path(p, dir, "program_decls.h");
    unlink(p);
    for (int i = 0; i < total; i++) {
        char name[32];
        tu_name(name, sizeof name, i, total, "c");
        path(p, dir, name);
        unlink(p);
        tu_name(name, sizeof name, i, total, "o");
        path(p, dir, name);
        unlink(p);
    }
    rmdir(dir);
}

static void cleanup_active_tu_dir(void) {
    if (active_tu_dir[0]) {
        cleanup_tu_dir(active_tu_dir, active_tu_count);
        active_tu_dir[0] = 0;
        active_tu_count = 0;
    }
}

static void register_tu_cleanup(void) {
    static bool registered;
    if (!registered) {
        atexit(cleanup_active_tu_dir);
        registered = true;
    }
}

static int resolve_jobs(int requested) {
    if (requested > 0) return requested > TU_MAX_JOBS ? TU_MAX_JOBS : requested;
    const char *env = getenv("INSTAR_JOBS");
    if (env && *env && strspn(env, "0123456789") == strlen(env)) {
        errno = 0;
        unsigned long val = strtoul(env, NULL, 10);
        if (!errno && val > 0) return val > TU_MAX_JOBS ? TU_MAX_JOBS : (int)val;
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) return 1;
    if (ncpu > TU_AUTO_MAX_JOBS) return TU_AUTO_MAX_JOBS;
    return (int)ncpu;
}

static bool chunk_starts(const char *p, size_t n, const char *prefix) {
    size_t len = strlen(prefix);
    return n >= len && !memcmp(p, prefix, len);
}

static bool chunk_contains(const char *p, size_t n, char ch) {
    return memchr(p, ch, n) != NULL;
}

enum ChunkKind {
    CHK_INCLUDE,
    CHK_EXTERN_FN,
    CHK_PROTO_PRIV,
    CHK_DEF_PRIV,
    CHK_SCHEMA_FWD,
    CHK_DATA_LOCAL,
    CHK_DATA_EXPORT,
    CHK_STATIC_HELPER,
    CHK_DEF_PROMOTED,
    CHK_MAIN,
    CHK_UNKNOWN,
};

struct CChunk {
    size_t off, len;
    enum ChunkKind kind;
};

struct TuGroup {
    size_t *chunk_indices;
    size_t count;
    size_t bytes;
    int orig_index;
    int assigned_tu;
};

static const struct TuGroup *sort_groups_ref;

static int cmp_group_lpt(const void *a, const void *b) {
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    const struct TuGroup *ga = &sort_groups_ref[ia];
    const struct TuGroup *gb = &sort_groups_ref[ib];
    if (ga->bytes != gb->bytes) return ga->bytes > gb->bytes ? -1 : 1;
    return ga->orig_index < gb->orig_index ? -1 : ga->orig_index > gb->orig_index ? 1 : 0;
}

static enum ChunkKind classify_chunk(const char *p, size_t n) {
    if (chunk_starts(p, n, "#include ")) return CHK_INCLUDE;
    if (chunk_starts(p, n, "extern V ") && !chunk_contains(p, n, '{')) return CHK_EXTERN_FN;
    if (chunk_starts(p, n, "LM_PRIVATE ")) return chunk_contains(p, n, '{') ? CHK_DEF_PRIV : CHK_PROTO_PRIV;
    if (chunk_starts(p, n, "static const LmSchema "))
        return (!chunk_contains(p, n, '=') && !chunk_contains(p, n, '{')) ? CHK_SCHEMA_FWD : CHK_DATA_EXPORT;
    if (chunk_starts(p, n, "static const LmRecordLayout ") ||
        chunk_starts(p, n, "static const InstarFn ") ||
        chunk_starts(p, n, "static const V "))
        return CHK_DATA_EXPORT;
    if (chunk_starts(p, n, "static const LmStaticString ") ||
        chunk_starts(p, n, "static const LmStaticTag ") ||
        chunk_starts(p, n, "static const char *const keys_"))
        return CHK_DATA_LOCAL;
    if (chunk_starts(p, n, "static V lambda_") || chunk_starts(p, n, "static int "))
        return CHK_STATIC_HELPER;
    if (chunk_starts(p, n, "static V P_") || chunk_starts(p, n, "static V L_"))
        return CHK_DEF_PROMOTED;
    if (chunk_starts(p, n, "int main(")) return CHK_MAIN;
    return CHK_UNKNOWN;
}

static bool scan_chunks(const char *src, size_t size, struct CChunk **out, size_t *out_count) {
    size_t cap = 1024, count = 0;
    struct CChunk *chunks = malloc(cap * sizeof *chunks);
    if (!chunks) ioerr("malloc");
    size_t i = 0;
    while (i < size) {
        while (i < size && isspace((unsigned char)src[i])) i++;
        if (i >= size) break;
        size_t start = i;
        if (src[i] == '#') {
            bool escaped = false;
            while (i < size) {
                char c = src[i++];
                if (c == '\n' && !escaped) break;
                escaped = (c == '\\');
            }
        } else {
            int depth = 0;
            bool in_str = false, in_char = false, esc = false;
            bool in_line = false, in_block = false;
            bool done = false;
            while (i < size && !done) {
                char c = src[i++];
                if (in_line) {
                    if (c == '\n') in_line = false;
                } else if (in_block) {
                    if (c == '*' && i < size && src[i] == '/') {
                        i++;
                        in_block = false;
                    }
                } else if (in_str) {
                    if (esc) esc = false;
                    else if (c == '\\') esc = true;
                    else if (c == '"') in_str = false;
                } else if (in_char) {
                    if (esc) esc = false;
                    else if (c == '\\') esc = true;
                    else if (c == '\'') in_char = false;
                } else if (c == '/' && i < size && src[i] == '/') {
                    i++;
                    in_line = true;
                } else if (c == '/' && i < size && src[i] == '*') {
                    i++;
                    in_block = true;
                } else if (c == '"') {
                    in_str = true;
                } else if (c == '\'') {
                    in_char = true;
                } else if (c == '{') {
                    depth++;
                } else if (c == '}') {
                    if (depth == 0) { free(chunks); return false; }
                    depth--;
                    if (depth == 0) {
                        size_t j = i;
                        while (j < size && (src[j] == ' ' || src[j] == '\t')) j++;
                        if (j < size && src[j] == ';') i = j + 1;
                        done = true;
                    }
                } else if (c == ';' && depth == 0) {
                    done = true;
                }
            }
            if (!done || depth != 0 || in_str || in_char || in_block) {
                free(chunks);
                return false;
            }
            if (i < size && src[i] == '\r') i++;
            if (i < size && src[i] == '\n') i++;
        }
        size_t len = i - start;
        enum ChunkKind kind = classify_chunk(src + start, len);
        if (kind == CHK_UNKNOWN) {
            free(chunks);
            return false;
        }
        if (count == cap) {
            cap *= 2;
            chunks = realloc(chunks, cap * sizeof *chunks);
            if (!chunks) ioerr("realloc");
        }
        chunks[count++] = (struct CChunk){.off = start, .len = len, .kind = kind};
    }
    *out = chunks;
    *out_count = count;
    return true;
}

static void write_all(FILE *f, const char *data, size_t n, const char *label) {
    if (n && fwrite(data, 1, n, f) != n) ioerr(label);
}

static void copy_file_to(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) ioerr(src);
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); ioerr(dst); }
    char buf[32768];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) write_all(out, buf, n, dst);
    if (ferror(in) || fclose(in) || fclose(out)) ioerr(dst);
}

static void dump_tu_dir(const char *tudir, int total_tus) {
    const char *dump = getenv("INSTAR_DUMP_TU");
    if (!dump || !*dump) return;
    if (mkdir(dump, 0700) && errno != EEXIST) ioerr(dump);
    char src[PATH_MAX], dst[PATH_MAX];
    path(src, tudir, "program_decls.h");
    path(dst, dump, "program_decls.h");
    copy_file_to(src, dst);
    for (int i = 0; i < total_tus; i++) {
        char name[32];
        tu_name(name, sizeof name, i, total_tus, "c");
        path(src, tudir, name);
        path(dst, dump, name);
        copy_file_to(src, dst);
    }
}

static bool write_data_extern(FILE *hdr, const char *p, size_t n, const char *label) {
    if (n <= 7 || memcmp(p, "static ", 7)) return false;
    const char *decl = p + 7;
    size_t rem = n - 7;
    size_t eq = 0;
    while (eq < rem && decl[eq] != '=') eq++;
    if (eq == 0 || eq >= rem) return false;
    write_all(hdr, "extern ", 7, label);
    write_all(hdr, decl, eq, label);
    write_all(hdr, ";\n", 2, label);
    return true;
}

static bool write_promoted_proto(FILE *hdr, const char *p, size_t n, const char *label) {
    if (n <= 7 || memcmp(p, "static ", 7)) return false;
    const char *decl = p + 7;
    size_t rem = n - 7;
    size_t close_paren = 0;
    while (close_paren < rem && decl[close_paren] != ')') close_paren++;
    if (close_paren == 0 || close_paren >= rem) return false;
    write_all(hdr, "LM_PRIVATE ", 11, label);
    write_all(hdr, decl, close_paren + 1, label);
    write_all(hdr, ";\n", 2, label);
    return true;
}

static void free_groups(struct TuGroup *groups, size_t count) {
    for (size_t i = 0; i < count; i++) free(groups[i].chunk_indices);
    free(groups);
}

static bool emit_sharded_tus(const char *cfile, int jobs, char *tudir, int *out_total_tus) {
    if (jobs <= 1) return false;
    FILE *in = fopen(cfile, "rb");
    if (!in) ioerr(cfile);
    if (fseek(in, 0, SEEK_END)) ioerr(cfile);
    long sz = ftell(in);
    if (sz < 0) ioerr(cfile);
    if (fseek(in, 0, SEEK_SET)) ioerr(cfile);
    size_t size = (size_t)sz;
    char *src = malloc(size + 1);
    if (!src) ioerr("malloc");
    if (size && fread(src, 1, size, in) != size) ioerr(cfile);
    src[size] = 0;
    fclose(in);

    struct CChunk *chunks = NULL;
    size_t chunk_count = 0;
    if (!scan_chunks(src, size, &chunks, &chunk_count)) {
        free(src);
        return false;
    }

    size_t fn_count = 0;
    for (size_t i = 0; i < chunk_count; i++) {
        if (chunks[i].kind == CHK_DEF_PRIV || chunks[i].kind == CHK_DEF_PROMOTED)
            fn_count++;
    }
    if (fn_count <= TU_FN_THRESHOLD) {
        free(chunks);
        free(src);
        return false;
    }

    struct TuGroup *groups = NULL;
    size_t group_count = 0, group_cap = 0;
    size_t *pending = NULL;
    size_t pending_count = 0, pending_cap = 0;
    for (size_t i = 0; i < chunk_count; i++) {
        if (chunks[i].kind == CHK_STATIC_HELPER) {
            if (pending_count == pending_cap) {
                pending_cap = pending_cap ? pending_cap * 2 : 16;
                pending = realloc(pending, pending_cap * sizeof *pending);
                if (!pending) ioerr("realloc");
            }
            pending[pending_count++] = i;
        } else if (chunks[i].kind == CHK_DEF_PRIV) {
            size_t total = pending_count + 1;
            size_t *idxs = malloc(total * sizeof *idxs);
            if (!idxs) ioerr("malloc");
            size_t bytes = 0;
            for (size_t k = 0; k < pending_count; k++) {
                idxs[k] = pending[k];
                bytes += chunks[pending[k]].len;
            }
            idxs[pending_count] = i;
            bytes += chunks[i].len;
            pending_count = 0;
            if (group_count == group_cap) {
                group_cap = group_cap ? group_cap * 2 : 256;
                groups = realloc(groups, group_cap * sizeof *groups);
                if (!groups) ioerr("realloc");
            }
            groups[group_count] = (struct TuGroup){
                .chunk_indices = idxs,
                .count = total,
                .bytes = bytes,
                .orig_index = (int)group_count,
                .assigned_tu = 0,
            };
            group_count++;
        }
    }
    free(pending);
    if (pending_count > 0 || group_count < 2) {
        free_groups(groups, group_count);
        free(chunks);
        free(src);
        return false;
    }

    int max_code_tus = (int)(group_count / TU_MIN_PER_SHARD);
    if (max_code_tus < 1) max_code_tus = 1;
    int code_tus = jobs - 1;
    if (code_tus > max_code_tus) code_tus = max_code_tus;
    int total_tus = code_tus + 1; /* tu_00.c = data + promoted stubs + main; tu_01..tu_NN.c = code */

    /* Deterministic LPT assignment (descending bytes, tie-break ascending orig_index). */
    int *order = malloc(group_count * sizeof *order);
    size_t *tu_bytes = calloc((size_t)code_tus, sizeof *tu_bytes);
    if (!order || !tu_bytes) ioerr("malloc");
    for (size_t i = 0; i < group_count; i++) order[i] = (int)i;
    sort_groups_ref = groups;
    qsort(order, group_count, sizeof *order, cmp_group_lpt);
    for (size_t i = 0; i < group_count; i++) {
        struct TuGroup *g = &groups[order[i]];
        int best = 0;
        for (int t = 1; t < code_tus; t++) {
            if (tu_bytes[t] < tu_bytes[best]) best = t;
        }
        g->assigned_tu = best + 1;
        tu_bytes[best] += g->bytes;
    }
    free(tu_bytes);
    free(order);

    /* Create temp directory alongside cfile so paths stay short and local. */
    char base[PATH_MAX];
    strncpy(base, cfile, sizeof base - 1);
    base[sizeof base - 1] = 0;
    char *slash = strrchr(base, '/');
    if (slash) *slash = 0;
    else strcpy(base, ".");
    if (snprintf(tudir, PATH_MAX, "%s/tu.XXXXXX", base) >= PATH_MAX) die("path too long");
    if (!mkdtemp(tudir)) ioerr(tudir);
    register_tu_cleanup();
    strncpy(active_tu_dir, tudir, sizeof active_tu_dir - 1);
    active_tu_dir[sizeof active_tu_dir - 1] = 0;
    active_tu_count = total_tus;

    char hdr_path[PATH_MAX];
    path(hdr_path, tudir, "program_decls.h");
    FILE *hdr = fopen(hdr_path, "wb");
    if (!hdr) ioerr(hdr_path);
    static const char hdr_preamble[] =
        "#ifndef INSTAR_PROGRAM_DECLS_H\n"
        "#define INSTAR_PROGRAM_DECLS_H\n"
        "#ifndef LM_PRIVATE\n"
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "#define LM_PRIVATE __attribute__((visibility(\"hidden\")))\n"
        "#else\n"
        "#define LM_PRIVATE\n"
        "#endif\n"
        "#endif\n"
        "#ifndef LM_DATA\n"
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "#define LM_DATA __attribute__((visibility(\"hidden\")))\n"
        "#else\n"
        "#define LM_DATA\n"
        "#endif\n"
        "#endif\n"
        "#include \"entry.h\"\n";
    write_all(hdr, hdr_preamble, sizeof hdr_preamble - 1, hdr_path);

    char data_path[PATH_MAX];
    char data_name[32];
    tu_name(data_name, sizeof data_name, 0, total_tus, "c");
    path(data_path, tudir, data_name);
    FILE *data_tu = fopen(data_path, "wb");
    if (!data_tu) ioerr(data_path);
    static const char tu_include[] = "#include \"program_decls.h\"\n";
    write_all(data_tu, tu_include, sizeof tu_include - 1, data_path);

    bool seen_entry_include = false;
    bool ok = true;
    for (size_t i = 0; i < chunk_count && ok; i++) {
        const struct CChunk *c = &chunks[i];
        const char *p = src + c->off;
        switch (c->kind) {
        case CHK_INCLUDE:
            if (!seen_entry_include && chunk_contains(p, c->len, '"') &&
                strstr(p, "entry.h") && (size_t)(strstr(p, "entry.h") - p) < c->len) {
                seen_entry_include = true;
            } else {
                write_all(data_tu, p, c->len, data_path);
            }
            break;
        case CHK_EXTERN_FN:
        case CHK_PROTO_PRIV:
            write_all(hdr, p, c->len, hdr_path);
            break;
        case CHK_SCHEMA_FWD:
            if (c->len > 7 && !memcmp(p, "static ", 7)) {
                write_all(hdr, "extern ", 7, hdr_path);
                write_all(hdr, p + 7, c->len - 7, hdr_path);
            } else ok = false;
            break;
        case CHK_DATA_LOCAL:
            write_all(data_tu, p, c->len, data_path);
            break;
        case CHK_DATA_EXPORT:
            ok = write_data_extern(hdr, p, c->len, hdr_path);
            if (ok) {
                write_all(data_tu, "LM_DATA ", 8, data_path);
                write_all(data_tu, p + 7, c->len - 7, data_path);
            }
            break;
        case CHK_DEF_PROMOTED:
            ok = write_promoted_proto(hdr, p, c->len, hdr_path);
            if (ok) {
                write_all(data_tu, "LM_PRIVATE ", 11, data_path);
                write_all(data_tu, p + 7, c->len - 7, data_path);
            }
            break;
        case CHK_MAIN:
            write_all(data_tu, p, c->len, data_path);
            break;
        case CHK_STATIC_HELPER:
        case CHK_DEF_PRIV:
            break;
        case CHK_UNKNOWN:
            ok = false;
            break;
        }
    }
    static const char hdr_end[] = "#endif\n";
    write_all(hdr, hdr_end, sizeof hdr_end - 1, hdr_path);
    if (fclose(hdr)) ioerr(hdr_path);
    if (fclose(data_tu)) ioerr(data_path);

    if (!ok) {
        cleanup_active_tu_dir();
        free_groups(groups, group_count);
        free(chunks);
        free(src);
        return false;
    }

    FILE **code_files = calloc((size_t)code_tus, sizeof *code_files);
    if (!code_files) ioerr("calloc");
    for (int t = 0; t < code_tus; t++) {
        char name[32], p[PATH_MAX];
        tu_name(name, sizeof name, t + 1, total_tus, "c");
        path(p, tudir, name);
        code_files[t] = fopen(p, "wb");
        if (!code_files[t]) ioerr(p);
        write_all(code_files[t], tu_include, sizeof tu_include - 1, p);
    }
    /* Emit assigned groups in ascending original order inside each TU. */
    for (size_t g_idx = 0; g_idx < group_count; g_idx++) {
        const struct TuGroup *g = &groups[g_idx];
        FILE *out = code_files[g->assigned_tu - 1];
        for (size_t k = 0; k < g->count; k++) {
            const struct CChunk *c = &chunks[g->chunk_indices[k]];
            write_all(out, src + c->off, c->len, tudir);
        }
    }
    for (int t = 0; t < code_tus; t++) {
        if (fclose(code_files[t])) ioerr(tudir);
    }
    free(code_files);
    free_groups(groups, group_count);
    free(chunks);
    free(src);

    dump_tu_dir(tudir, total_tus);
    *out_total_tus = total_tus;
    return true;
}

static void compile_tus_parallel(const char *root, const char *tudir, int total_tus, int workers,
                                 char **cc_prefix, int cc_count, bool release, bool is_darwin,
                                 char obj_paths[][PATH_MAX]) {
    char zglobal[PATH_MAX], zlocal[PATH_MAX];
    path(zglobal, root, "bin/zig-cache");
    path(zlocal, root, "bin/zig-local");
    setenv("ZIG_GLOBAL_CACHE_DIR", zglobal, 0);
    setenv("ZIG_LOCAL_CACHE_DIR", zlocal, 0);
    fflush(NULL);

    int active = 0;
    bool failed = false;
    for (int t = 0; t < total_tus; t++) {
        while (active >= workers) {
            int status;
            pid_t done = waitpid(-1, &status, 0);
            if (done < 0) {
                if (errno == EINTR) continue;
                failed = true;
                break;
            }
            active--;
            if (!WIFEXITED(status) || WEXITSTATUS(status)) failed = true;
        }
        if (failed) break;

        char cname[32], oname[32], cpath[PATH_MAX];
        tu_name(cname, sizeof cname, t, total_tus, "c");
        tu_name(oname, sizeof oname, t, total_tus, "o");
        path(cpath, tudir, cname);
        path(obj_paths[t], tudir, oname);

        char *cmd[48];
        int k = 0;
        for (int j = 0; j < cc_count; j++) cmd[k++] = cc_prefix[j];
        cmd[k++] = "-std=c11";
        cmd[k++] = release ? "-O2" : "-O0";
        cmd[k++] = "-Wframe-larger-than=49152";
        if (release && !is_darwin) {
            cmd[k++] = "-ffunction-sections";
            cmd[k++] = "-fdata-sections";
        }
        cmd[k++] = "-I";
        cmd[k++] = (char *)root;
        cmd[k++] = "-I";
        cmd[k++] = (char *)tudir;
        cmd[k++] = "-c";
        cmd[k++] = cpath;
        cmd[k++] = "-o";
        cmd[k++] = obj_paths[t];
        cmd[k] = NULL;

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            failed = true;
            break;
        }
        if (pid == 0) {
            execvp(cmd[0], cmd);
            perror(cmd[0]);
            _exit(127);
        }
        active++;
    }
    while (active > 0) {
        int status;
        pid_t done = waitpid(-1, &status, 0);
        if (done < 0) {
            if (errno == EINTR) continue;
            failed = true;
            break;
        }
        active--;
        if (!WIFEXITED(status) || WEXITSTATUS(status)) failed = true;
    }
    if (failed) {
        cleanup_active_tu_dir();
        exit(1);
    }
}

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
    int cc_count = i - cc_start;
    int eff_jobs = resolve_jobs(build->jobs);
    char tudir[PATH_MAX];
    int total_tus = 0;
    bool sharded = emit_sharded_tus(cfile, eff_jobs, tudir, &total_tus);
    char (*tu_objs)[PATH_MAX] = NULL;
    if (sharded) {
        bool link_has_c = false;
        for (int j = 0; j < build->link_count; j++)
            if (ends(build->link_inputs[j], ".c")) link_has_c = true;
        if (link_has_c) {
            args[i++] = "-std=c11";
            args[i++] = build->release ? "-O2" : "-O0";
            args[i++] = "-I";
            args[i++] = (char *)root;
        }
        tu_objs = calloc((size_t)total_tus, sizeof *tu_objs);
        if (!tu_objs) ioerr("calloc");
        compile_tus_parallel(root, tudir, total_tus, eff_jobs, args + cc_start, cc_count,
                             build->release, is_darwin, tu_objs);
    } else {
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
    }
    for (int j = 0; j < build->link_count; j++) args[i++] = build->link_inputs[j];
    struct NativeArgs link = {0};
    for (int j = 0; j < i; j++) push_arg(&link, args[j]);
    if (sharded) {
        for (int t = 0; t < total_tus; t++) push_arg(&link, tu_objs[t]);
    }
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
    free(tu_objs);
    cleanup_active_tu_dir();
    free_args(&link);
    free_args(&objects);
    free_args(&libs);
    if (native_lock >= 0) close(native_lock);
}

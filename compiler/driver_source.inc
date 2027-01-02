// Source collection and snapshots share the origin table used by diagnostics.
// Keep original file positions and module ownership without modifying source bytes.
enum { NAME_CAP = 65, MODULE_CAP = PATH_MAX, MAX_SOURCE_BYTES = 256 << 20 };
static char tool_module[MODULE_CAP];
static struct Origin {
    char *file;
    const char *module;
    int line, offset, length, owner;
    dev_t device;
    ino_t inode;
} *files;
static int file_count, file_capacity;
static struct NativePackage *native_packages;
static off_t source_bytes;
// Discovery lists use indices across growth. Only strings owned by their entries
// are passed across another append.
static void *discovery_grow(void *items, int count, int *capacity, size_t size) {
    if (count < *capacity) return items;
    if (*capacity > INT_MAX / 2) die("discovery list exceeds index range");
    int next = *capacity ? 2 * *capacity : 16;
    if ((size_t)next > SIZE_MAX / size) die("discovery list exceeds address space");
    void *grown = realloc(items, (size_t)next * size);
    if (!grown) ioerr("source discovery");
    *capacity = next;
    return grown;
}

#include "driver_fix.inc"

static char *diagnostic_expected, *diagnostic_found, *diagnostic_candidates;
bool lm_diagnostic_features(void) {
    return check_cli && !fix_overlay && (fix_collect || lm_json);
}
void lm_diagnostic_details(const char *expected, const char *found, const char *candidates) {
    free(diagnostic_expected);
    free(diagnostic_found);
    free(diagnostic_candidates);
    diagnostic_expected = *expected ? strdup(expected) : NULL;
    diagnostic_found = *found ? strdup(found) : NULL;
    diagnostic_candidates = *candidates ? strdup(candidates) : NULL;
    if ((*expected && !diagnostic_expected) || (*found && !diagnostic_found) ||
        (*candidates && !diagnostic_candidates)) ioerr("diagnostic metadata");
}
static void diagnostic_end(struct LmDiagnosticDetails *details, int line, int col, int start, int end) {
    details->end_line = line;
    details->end_col = col;
    char bytes[1024];
    while (lm_input && start >= 0 && start < end) {
        int left = end - start;
        ssize_t n = pread(fileno(lm_input), bytes, left < (int)sizeof bytes ? left : (int)sizeof bytes, start);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (bytes[i] == '\n') {
                details->end_line++;
                details->end_col = 1;
            } else details->end_col++;
        }
        start += (int)n;
    }
}

static const struct Origin *source_origin(int line) {
    int lo = 0, hi = file_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (line > files[mid].line) lo = mid + 1;
        else hi = mid;
    }
    return lo ? &files[lo - 1] : NULL;
}

const char *lm_source_module(int line) {
    const struct Origin *origin = source_origin(line);
    return origin ? origin->module : tool_module;
}

extern _Noreturn void lm_abort_diagnostic(void);
extern bool lm_probing_signature(void);

static _Noreturn void stop_diagnostics(void) {
    lm_cleanup();
    exit(1);
}

_Noreturn void lm_stop_input(void) {
    if (lm_collect_diagnostics) longjmp(input_abort, 1);
    stop_diagnostics();
}

static void report_diagnostic(const char *code, const char *msg, int line, int col, int start, int end,
                              const char *hint, struct LmFix *fix, bool warning) {
    const struct Origin *origin = source_origin(line);
    const char *file = lm_path;
    int offset = 0;
    if (origin) {
        file = origin->file;
        line -= origin->line;
        offset = origin->offset;
        if (start > offset + origin->length) start = offset + origin->length;
        if (end > offset + origin->length) end = offset + origin->length;
    }
    if (fix) {
        if (fix->start < 0) {
            fix->start = fix->end = 0;
        } else {
            fix->start -= offset;
            fix->end -= offset;
            if (fix->start < 0 || fix->end < fix->start || (origin && fix->end > origin->length))
                fix = NULL;
        }
    }
    bool safe = fix && origin && !origin->owner && strncmp(origin->module, "std::", 5);
    struct LmDiagnosticDetails details = {.expected = diagnostic_expected, .found = diagnostic_found,
        .candidates = diagnostic_candidates, .safe = safe, .warning = warning};
    if (lm_json) diagnostic_end(&details, line, col, start, end);
    if (fix_collect && safe) remember_fix(file, offset, origin->length, fix);
    if (!warning || lm_json)
        lm_diagnostic_with_fix(file, lm_json, code, msg, line, col, start - offset, end - offset,
                               hint, fix, details);
    lm_diagnostic_details("", "", "");
    if (!warning) diagnostic_count++;
    if (!fix_collect && max_errors && diagnostic_count >= max_errors) stop_diagnostics();
}

_Noreturn void lm_error(const char *code, const char *msg, int line, int col, int start, int end) {
    report_diagnostic(code, msg, line, col, start, end, "", NULL, false);
    stop_diagnostics();
}

void lm_report(const char *code, const char *msg, int line, int col, int start, int end,
               const char *hint, int from, int to, const char *replacement,
               const char *description, bool resume) {
    if (lm_probing_signature()) lm_abort_diagnostic();
    struct LmFix fix = {from, to, replacement, description};
    report_diagnostic(code, msg, line, col, start, end, hint, *description ? &fix : NULL, false);
    if (!lm_collect_diagnostics) stop_diagnostics();
    if (!resume) lm_abort_diagnostic();
}

struct UnusedWarning {
    char *file, *msg;
    int line, col, start, end;
};
static struct UnusedWarning *unused_warnings;
static int unused_count, unused_capacity;
static const char discard_title[] = "Discard unused binding";

void lm_unused(const char *name, int line, int col, int start, int end) {
    const struct Origin *origin = source_origin(line);
    if (!origin || origin->owner || !strncmp(origin->module, "std::", 5) || diagnostic_count) return;
    char *msg;
    if (asprintf(&msg, "unused binding %s", name) < 0) ioerr(origin->file);
    struct LmFix fix = {start - origin->offset, end - origin->offset, "_", discard_title};
    if (fix_collect) remember_fix(origin->file, origin->offset, origin->length, &fix);
    unused_warnings = discovery_grow(unused_warnings, unused_count, &unused_capacity, sizeof *unused_warnings);
    char *file = strdup(origin->file);
    if (!file) ioerr(origin->file);
    unused_warnings[unused_count++] = (struct UnusedWarning){
        file, msg, line - origin->line, col, fix.start, fix.end
    };
}

static void finish_warnings(void) {
    for (int i = 0; i < unused_count; i++) {
        struct UnusedWarning *w = &unused_warnings[i];
        if (lm_json && !diagnostic_count) {
            struct LmFix fix = {w->start, w->end, "_", discard_title};
            struct LmDiagnosticDetails details = {.warning = true, .safe = true,
                .end_line = w->line, .end_col = w->col + w->end - w->start};
            lm_diagnostic_with_fix(w->file, true, "L110", w->msg, w->line, w->col, w->start, w->end,
                                   "Use _ to discard the result", &fix, details);
        }
        free(w->file);
        free(w->msg);
    }
    unused_count = 0;
}

static void reset_modules(void);

static void cleanup(void) {
    if (*tmp)
        unlink(tmp);
    for (int i = 0; i < file_count; i++)
        free(files[i].file);
    reset_modules();
    tmp[0] = 0;
    file_count = 0;
    source_bytes = 0;
    instar_native_free(&native_packages);
}

static int by_name(const void *a, const void *b) {
    return strcmp(((const struct Origin *)a)->file, ((const struct Origin *)b)->file);
}
static FILE *source_input(const char *file) {
    FILE *edited = edited_input(file);
    if (edited) return edited;
    const struct LspDocument *doc = instar_lsp_document(file);
    if (!doc) return fopen(file, "rb");
    if (!doc->length) return tmpfile();
    return fmemopen(doc->text, doc->length, "r");
}

static bool source_path_real(const char *file, char *full) {
    if (realpath(file, full)) return true;
    if (!instar_lsp_document(file)) return false;
    strcpy(full, file);
    return true;
}

static int add_file(const char *path) {
    const struct LspDocument *doc = instar_lsp_document(path);
    struct stat st = {0};
    if (stat(path, &st) && !doc) ioerr(path);
    if (!doc && !S_ISREG(st.st_mode)) die("expected regular source file");
    if (doc) st.st_size = (off_t)doc->length;
    // Different import paths may refer to the same source in a diamond.
    for (int i = 0; i < file_count; i++)
        if (!strcmp(files[i].file, path) ||
            (st.st_ino && files[i].device == st.st_dev && files[i].inode == st.st_ino)) return i;
    if (st.st_size > MAX_SOURCE_BYTES - source_bytes) die("program exceeds 256 MiB");
    source_bytes += st.st_size;
    files = discovery_grow(files, file_count, &file_capacity, sizeof *files);
    char *name = strdup(path);
    if (!name) ioerr("strdup");
    files[file_count] = (struct Origin){.file=name, .module="", .device=st.st_dev, .inode=st.st_ino};
    return file_count++;
}
static bool collect(const char *directory) {
    bool present = false;
    DIR *dir = opendir(directory);
    if (!dir) {
        if (errno == ENOENT || errno == ENOTDIR)
            return false;
        ioerr(directory);
    }
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno)
                ioerr(directory);
            break;
        }
        if (e->d_name[0] == '.' || !ends(e->d_name, ".ins"))
            continue;
        char p[PATH_MAX];
        path(p, directory, e->d_name);
        struct stat st;
        if (stat(p, &st))
            ioerr(p);
        if (!S_ISREG(st.st_mode))
            continue;
        present = true;
        add_file(p);
    }
    closedir(dir);
    for (const struct LspDocument *doc = instar_lsp_documents(); doc; doc = doc->next) {
        size_t n = strlen(directory);
        if (strncmp(doc->path, directory, n) || doc->path[n] != '/') continue;
        const char *name = doc->path + n + 1;
        if (name[0] != '.' && !strchr(name, '/') && ends(name, ".ins")) {
            present = true;
            add_file(doc->path);
        }
    }
    return present;
}
#include "workspace.h"

// Check, emit and build never replace a cached program's input snapshot.
static FILE *scratch(void) {
    char name[PATH_MAX];
    path(name, root, "bin/input.XXXXXX");
    int fd = mkstemp(name);
    if (fd < 0 || unlink(name))
        ioerr(name);
    return fdopen(fd, "w+b");
}
static FILE *snapshot(const char *src, const char *dest) {
    if (!dest && !file_count)
        return NULL;
    FILE *out = dest ? fopen(dest, "w+b") : scratch();
    if (!out)
        ioerr(src);
    // Cache snapshots with no discovery table still need a source, but have
    // no origin entry to update.
    int lines = 0;
    size_t total = 0;
    for (int i = 0; i < (file_count ? file_count : 1); i++) {
        const char *file = file_count ? files[i].file : src;
        FILE *in = source_input(file);
        if (!in)
            ioerr(file);
        if (file_count) {
            files[i].line = lines;
            files[i].offset = (int)total;
        }
        size_t n;
        char buf[32768];
        while ((n = fread(buf, 1, sizeof buf, in))) {
            total += n;
            if (total > MAX_SOURCE_BYTES)
                die("program exceeds 256 MiB");
            if (file_count)
                for (size_t j = 0; j < n; j++)
                    if (buf[j] == '\n')
                        lines++;
            if (fwrite(buf, 1, n, out) != n)
                ioerr(file);
        }
        if (file_count) files[i].length = (int)total - files[i].offset;
        if (i + 1 < file_count) {
            if (fputc('\n', out) == EOF)
                ioerr(file);
            lines++;
            if (++total > MAX_SOURCE_BYTES)
                die("program exceeds 256 MiB");
        }
        if (ferror(in) || fclose(in))
            ioerr(file);
    }
    if (fflush(out))
        ioerr(src);
    rewind(out);
    return out;
}

static bool file_mentions_sql(const char *p) {
    if (ends(p, "/stdlib/sql.ins") || ends(p, "stdlib/sql.ins")) return true;
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    return strstr(buf, "std::sql") != NULL || strstr(buf, "instar_sql_") != NULL;
}
static bool uses_sql(const char *entry_file) {
    for (int i = 0; i < file_count; i++)
        if (ends(files[i].file, "/stdlib/sql.ins") || ends(files[i].file, "stdlib/sql.ins"))
            return true;
    return file_count == 0 && entry_file && file_mentions_sql(entry_file);
}

// The emitter omits unused definitions, including their native declarations.
static void native_dependencies(FILE *generated, bool *need_crypto, bool *need_tls, bool *need_zlib, bool *need_pg) {
    static const char crypto[] = "extern V instar_crypto_";
    static const char aes_gcm[] = "extern V instar_crypto_aes256_gcm_";
    static const char http_client[] = "extern V instar_http_client_request(";
    static const char http_tls[] = "extern V instar_http_tls_";
    static const char pg[] = "extern V std_pg_";
    static const char compress[] = "extern V instar_compress_";
    if (fseek(generated, 0, SEEK_SET)) ioerr("generated C");
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, generated) >= 0) {
        if (!strncmp(line, crypto, sizeof(crypto) - 1)) *need_crypto = true;
        if (!strncmp(line, http_client, sizeof(http_client) - 1) ||
            !strncmp(line, http_tls, sizeof(http_tls) - 1) ||
            !strncmp(line, aes_gcm, sizeof(aes_gcm) - 1)) *need_tls = true;
        if (!strncmp(line, pg, sizeof(pg) - 1)) *need_pg = true;
        if (!strncmp(line, compress, sizeof(compress) - 1)) *need_zlib = true;
        if (*need_crypto && *need_tls && *need_zlib && *need_pg) break;
    }
    if (!(*need_crypto && *need_tls && *need_zlib && *need_pg) && !feof(generated)) ioerr("generated C");
    free(line);
}

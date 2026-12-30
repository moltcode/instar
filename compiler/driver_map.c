#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "driver_map.h"
#include "diagnostic.h"
#include "driver_internal.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    IDX_MAX_FILES = 4096,
    IDX_MAX_DEPTH = 32,
    IDX_MAX_FILE_BYTES = 4 << 20,
    IDX_MAX_SYMS = 65536,
    IDX_MAX_IMPORTS = 32768,
    IDX_MAX_ROUTES = 16384,
    IDX_MAX_CALLS = 262144,
    MAP_MAX_LINES = 56,
    SYM_MAX_DUMP_LINES = 120,
    IDX_SEARCH_DEFAULT_LIMIT = 25,
};

struct IdxImport {
    int line;
    char *target;
};

struct IdxSym {
    int line, end_line;
    bool is_pub;
    char *kind; /* fn, actor, service, struct, type, trait, test */
    char *name;
    char *sig;
    char *doc;
};

struct IdxRoute {
    int line;
    char *label; /* e.g. "GET /api/tasks" or "RPC projects:ensure" */
};

struct IdxCall {
    int line;
    char *callee;
    char *enclosing;
};

struct IdxFile {
    char *rel_path;
    char *pkg;
    long long mtime_sec;
    long mtime_nsec;
    long long size;
    int lines;
    bool has_pub;
    bool is_test;
    struct IdxImport *imports;
    size_t import_n, import_cap;
    struct IdxSym *syms;
    size_t sym_n, sym_cap;
    struct IdxRoute *routes;
    size_t route_n, route_cap;
    struct IdxCall *calls;
    size_t call_n, call_cap;
};

struct Idx {
    char root[PATH_MAX];
    char cache[PATH_MAX];
    bool is_single_file;
    struct IdxFile *files;
    size_t file_n, file_cap;
    size_t total_syms, total_imports, total_routes, total_calls;
    size_t reindexed, reused, removed;
};

static void *xrealloc(void *p, size_t n, size_t elem) {
    if (n > SIZE_MAX / elem) die("index memory limit exceeded");
    void *q = realloc(p, n * elem);
    if (!q) die("out of memory");
    return q;
}

static char *xstrdup(const char *s) {
    char *p = strdup(s ? s : "");
    if (!p) die("out of memory");
    return p;
}

static char *xstrndup(const char *s, size_t n) {
    char *p = malloc(n + 1);
    if (!p) die("out of memory");
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static void idx_file_free(struct IdxFile *f) {
    free(f->rel_path);
    free(f->pkg);
    for (size_t i = 0; i < f->import_n; i++) free(f->imports[i].target);
    free(f->imports);
    for (size_t i = 0; i < f->sym_n; i++) {
        free(f->syms[i].kind);
        free(f->syms[i].name);
        free(f->syms[i].sig);
        free(f->syms[i].doc);
    }
    free(f->syms);
    for (size_t i = 0; i < f->route_n; i++) free(f->routes[i].label);
    free(f->routes);
    for (size_t i = 0; i < f->call_n; i++) {
        free(f->calls[i].callee);
        free(f->calls[i].enclosing);
    }
    free(f->calls);
    memset(f, 0, sizeof *f);
}

static void idx_free(struct Idx *idx) {
    for (size_t i = 0; i < idx->file_n; i++) idx_file_free(&idx->files[i]);
    free(idx->files);
    memset(idx, 0, sizeof *idx);
}

static uint64_t fnv1a_64(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static bool has_prefix(const char *s, const char *p) {
    return strncmp(s, p, strlen(p)) == 0;
}

static bool contains_ci(const char *hay, const char *needle) {
    if (!*needle) return true;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen) return true;
    }
    return false;
}

static bool starts_ci(const char *hay, const char *prefix) {
    while (*prefix) {
        if (!*hay || tolower((unsigned char)*hay) != tolower((unsigned char)*prefix))
            return false;
        hay++;
        prefix++;
    }
    return true;
}

static bool equals_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == *b;
}

static const char *sym_short_name(const char *name) {
    const char *sep = strrchr(name, ':');
    return (sep && sep > name && sep[-1] == ':') ? sep + 1 : name;
}

static bool is_id_start(int c) {
    return isalpha((unsigned char)c) || c == '_';
}

static bool is_id_char(int c) {
    return isalnum((unsigned char)c) || c == '_';
}

static bool is_qual_char(int c) {
    return is_id_char(c) || c == ':';
}

static bool is_skip_dir(const char *name) {
    return name[0] == '.' || !strcmp(name, "bin") || !strcmp(name, "target") ||
           !strcmp(name, "node_modules") || !strcmp(name, "build") ||
           !strcmp(name, "dist") || !strcmp(name, "__pycache__");
}

static bool is_test_rel_path(const char *rel) {
    return has_prefix(rel, "tests/") || strstr(rel, "/tests/") != NULL;
}

static char *pkg_for_rel(const char *root_dir, const char *rel) {
    const char *seg = rel;
    char buf[256];
    if (has_prefix(rel, "stdlib/")) {
        const char *f = base_name(rel);
        size_t n = strlen(f);
        if (n > 4 && ends(f, ".ins") && n - 4 < sizeof buf - 6) {
            snprintf(buf, sizeof buf, "std::%.*s", (int)(n - 4), f);
            return xstrdup(buf);
        }
    }
    const char *prefixes[] = {"apps/", "packages/", "libraries/packages/", "examples/"};
    for (int i = 0; i < 4; i++) {
        size_t plen = strlen(prefixes[i]);
        const char *hit = NULL;
        if (has_prefix(rel, prefixes[i])) hit = rel + plen;
        else if (i < 2) {
            char needle[32];
            snprintf(needle, sizeof needle, "/%s", prefixes[i]);
            const char *m = strstr(rel, needle);
            if (m) hit = m + strlen(needle);
        }
        if (hit && *hit) {
            const char *slash = strchr(hit, '/');
            if (slash) {
                size_t len = (size_t)(slash - hit);
                if (len > 0 && len < sizeof buf) {
                    memcpy(buf, hit, len);
                    buf[len] = 0;
                    return xstrdup(buf);
                }
            } else if (i == 3 && ends(hit, ".ins")) {
                size_t len = strlen(hit) - 4;
                if (len > 0 && len < sizeof buf) {
                    memcpy(buf, hit, len);
                    buf[len] = 0;
                    return xstrdup(buf);
                }
            }
        }
    }
    if (has_prefix(rel, "src/") || has_prefix(rel, "tests/"))
        return xstrdup(base_name(root_dir));
    const char *slash = strchr(seg, '/');
    if (slash) return xstrndup(seg, (size_t)(slash - seg));
    return xstrdup(base_name(root_dir));
}

static void add_import(struct IdxFile *f, int line, const char *target) {
    if (f->import_n >= IDX_MAX_IMPORTS) return;
    for (size_t i = 0; i < f->import_n; i++)
        if (!strcmp(f->imports[i].target, target)) return;
    if (f->import_n == f->import_cap) {
        f->import_cap = f->import_cap ? f->import_cap * 2 : 8;
        f->imports = xrealloc(f->imports, f->import_cap, sizeof *f->imports);
    }
    f->imports[f->import_n++] = (struct IdxImport){.line = line, .target = xstrdup(target)};
}

static struct IdxSym *add_sym(struct IdxFile *f, const char *kind, bool is_pub,
                              int line, int end_line, const char *name,
                              const char *sig, const char *doc) {
    if (f->sym_n >= IDX_MAX_SYMS) return NULL;
    if (f->sym_n == f->sym_cap) {
        f->sym_cap = f->sym_cap ? f->sym_cap * 2 : 16;
        f->syms = xrealloc(f->syms, f->sym_cap, sizeof *f->syms);
    }
    struct IdxSym *s = &f->syms[f->sym_n++];
    *s = (struct IdxSym){
        .line = line,
        .end_line = end_line >= line ? end_line : line,
        .is_pub = is_pub,
        .kind = xstrdup(kind),
        .name = xstrdup(name),
        .sig = xstrdup(sig),
        .doc = xstrdup(doc),
    };
    return s;
}

static void add_route(struct IdxFile *f, int line, const char *label) {
    if (f->route_n >= IDX_MAX_ROUTES) return;
    for (size_t i = f->route_n; i > 0 && f->routes[i - 1].line == line; i--)
        if (!strcmp(f->routes[i - 1].label, label)) return;
    if (f->route_n == f->route_cap) {
        f->route_cap = f->route_cap ? f->route_cap * 2 : 8;
        f->routes = xrealloc(f->routes, f->route_cap, sizeof *f->routes);
    }
    f->routes[f->route_n++] = (struct IdxRoute){.line = line, .label = xstrdup(label)};
}

static void add_call(struct IdxFile *f, int line, const char *callee, const char *enclosing) {
    if (f->call_n >= IDX_MAX_CALLS) return;
    for (size_t i = f->call_n; i > 0 && f->calls[i - 1].line == line; i--)
        if (!strcmp(f->calls[i - 1].callee, callee)) return;
    if (f->call_n == f->call_cap) {
        f->call_cap = f->call_cap ? f->call_cap * 2 : 32;
        f->calls = xrealloc(f->calls, f->call_cap, sizeof *f->calls);
    }
    f->calls[f->call_n++] = (struct IdxCall){
        .line = line,
        .callee = xstrdup(callee),
        .enclosing = xstrdup(enclosing && *enclosing ? enclosing : "<top>"),
    };
}

static void append_text_cap(char *dst, size_t cap, const char *src, size_t n) {
    size_t cur = strlen(dst);
    if (cur + 1 >= cap) return;
    if (n > cap - cur - 1) n = cap - cur - 1;
    memcpy(dst + cur, src, n);
    dst[cur + n] = 0;
}

static void trim_trailing_ws(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

static void collapse_sig(char *dst, size_t cap, const char *src) {
    size_t w = 0;
    bool prev_ws = false;
    while (*src && isspace((unsigned char)*src)) src++;
    for (; *src && w + 1 < cap; src++) {
        if (src[0] == '/' && src[1] == '/') break;
        if (isspace((unsigned char)*src)) {
            if (!prev_ws && w > 0) dst[w++] = ' ';
            prev_ws = true;
        } else {
            dst[w++] = *src;
            prev_ws = false;
        }
    }
    while (w > 0 && dst[w - 1] == ' ') w--;
    dst[w] = 0;
}

static void strip_body_suffix(char *sig) {
    int depth = 0;
    bool in_str = false;
    for (char *p = sig; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = false;
            continue;
        }
        if (*p == '"') in_str = true;
        else if (*p == '(' || *p == '[' || *p == '{') {
            if (*p == '{' && depth == 0) {
                *p = 0;
                trim_trailing_ws(sig);
                return;
            }
            depth++;
        } else if (*p == ')' || *p == ']' || *p == '}') {
            if (depth > 0) depth--;
        } else if (depth == 0) {
            if (has_prefix(p, " match ") || has_prefix(p, " if ") ||
                has_prefix(p, " nonpreemptive") || has_prefix(p, " with ")) {
                *p = 0;
                trim_trailing_ws(sig);
                return;
            }
        }
    }
    trim_trailing_ws(sig);
}

static bool is_keyword(const char *w) {
    static const char *const kw[] = {
        "if", "else", "match", "while", "for", "in", "return", "let", "var",
        "fn", "pub", "extern", "actor", "service", "struct", "type", "trait",
        "import", "test", "receive", "after", "with", "nonpreemptive",
        "and", "or", "not", "true", "false", "break", "continue", "stop",
        "Some", "None", "Ok", "Err", "impl", NULL
    };
    for (int i = 0; kw[i]; i++)
        if (!strcmp(w, kw[i])) return true;
    return false;
}

static const char *skip_generic_call(const char *p) {
    if (*p != '<') return p;
    const char *q = p + 1;
    int depth = 1;
    while (*q && *q != '\n' && *q != ';') {
        if (*q == '<') depth++;
        else if (*q == '>') {
            depth--;
            if (depth == 0) {
                const char *after = q + 1;
                while (*after == ' ' || *after == '\t') after++;
                return *after == '(' ? q + 1 : p;
            }
        } else if (!(isalnum((unsigned char)*q) || strchr("_:, \t", *q))) {
            return p;
        }
        q++;
    }
    return p;
}

static bool extract_quoted(const char *p, char *out, size_t cap, const char **endp) {
    if (*p != '"') return false;
    p++;
    size_t w = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (w + 1 < cap) out[w++] = *p;
        } else {
            if (w + 1 < cap) out[w++] = *p;
        }
        p++;
    }
    if (*p != '"') return false;
    out[w] = 0;
    if (endp) *endp = p + 1;
    return true;
}

static void scan_routes_line(struct IdxFile *f, const char *line, int lineno) {
    const char *p = strstr(line, "web::route(");
    if (p) {
        p += strlen("web::route(");
        const char *method = "ANY";
        static const struct { const char *tok, *name; } methods[] = {
            {"WebGet", "GET"}, {"WebPost", "POST"}, {"WebPut", "PUT"},
            {"WebDelete", "DELETE"}, {"WebPatch", "PATCH"}, {"WebHead", "HEAD"},
            {"WebOptions", "OPTIONS"}, {NULL, NULL}
        };
        const char *comma = strchr(p, ',');
        if (comma) {
            for (int i = 0; methods[i].tok; i++) {
                const char *hit = strstr(p, methods[i].tok);
                if (hit && hit < comma) { method = methods[i].name; break; }
            }
            const char *q = comma + 1;
            while (*q == ' ' || *q == '\t') q++;
            char rpath[160];
            if (extract_quoted(q, rpath, sizeof rpath, NULL)) {
                char label[192];
                snprintf(label, sizeof label, "%s %s", method, rpath);
                add_route(f, lineno, label);
            }
        }
    }
    static const struct { const char *call, *method; } short_routes[] = {
        {"web::get(", "GET"}, {"web::post(", "POST"}, {"web::put(", "PUT"},
        {"web::delete(", "DELETE"}, {"web::patch(", "PATCH"}, {NULL, NULL}
    };
    for (int i = 0; short_routes[i].call; i++) {
        p = strstr(line, short_routes[i].call);
        if (!p) continue;
        p += strlen(short_routes[i].call);
        while (*p == ' ' || *p == '\t') p++;
        char rpath[160];
        if (extract_quoted(p, rpath, sizeof rpath, NULL)) {
            char label[192];
            snprintf(label, sizeof label, "%s %s", short_routes[i].method, rpath);
            add_route(f, lineno, label);
        }
    }
    const char *rpc = strstr(line, "router::call(");
    if (!rpc) rpc = strstr(line, "router::run");
    if (rpc) {
        const char *arrow = strstr(line, "=>");
        if (arrow && arrow < rpc) {
            const char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            char ev[160];
            if (extract_quoted(s, ev, sizeof ev, NULL)) {
                char label[192];
                snprintf(label, sizeof label, "RPC %s", ev);
                add_route(f, lineno, label);
            }
        }
    }
}

static void scan_calls_line(struct IdxFile *f, const char *line, int lineno,
                            const char *enclosing, bool skip_header, bool *in_str) {
    const char *p = line;
    bool prev_was_colon_type = false;
    while (*p) {
        if (*in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') *in_str = false;
            p++;
            continue;
        }
        if (*p == '/' && p[1] == '/') break;
        if (*p == '"') {
            *in_str = true;
            p++;
            continue;
        }
        if (p[0] == '-' && p[1] == '>') {
            prev_was_colon_type = true;
            p += 2;
            continue;
        }
        if (p[0] == ':' && p[1] != ':' && (p == line || p[-1] != ':')) {
            prev_was_colon_type = true;
            p++;
            continue;
        }
        if (*p == ',' || *p == '=' || *p == '{' || *p == '(' || *p == ';' || *p == '[') {
            prev_was_colon_type = false;
            p++;
            continue;
        }
        if (is_id_start(*p)) {
            const char *start = p;
            char word[128];
            size_t n = 0;
            while (is_qual_char(*p)) {
                if (n + 1 < sizeof word) word[n++] = *p;
                p++;
            }
            word[n] = 0;
            if (n == 0 || is_keyword(word)) continue;
            const char *after = p;
            while (*after == ' ' || *after == '\t') after++;
            const char *after_gen = skip_generic_call(after);
            while (*after_gen == ' ' || *after_gen == '\t') after_gen++;
            bool is_call = (*after_gen == '(');
            (void)start;
            if (is_call) {
                if (!skip_header || !enclosing || strcmp(word, enclosing) != 0)
                    add_call(f, lineno, word, enclosing);
            } else if (!is_call && !prev_was_colon_type && !skip_header) {
                const char *sep = strrchr(word, ':');
                if (sep && sep > word && sep[-1] == ':' && sep[1] &&
                    (islower((unsigned char)sep[1]) || sep[1] == '_')) {
                    add_call(f, lineno, word, enclosing);
                }
            }
            continue;
        }
        p++;
    }
}

static size_t read_file_lines(const char *path_str, char ***out_lines, long long *out_size,
                              long long *out_sec, long *out_nsec) {
    struct stat st;
    if (stat(path_str, &st)) return SIZE_MAX;
    if (!S_ISREG(st.st_mode) || st.st_size > IDX_MAX_FILE_BYTES) return SIZE_MAX;
    *out_size = (long long)st.st_size;
#ifdef __APPLE__
    *out_sec = (long long)st.st_mtimespec.tv_sec;
    *out_nsec = st.st_mtimespec.tv_nsec;
#else
    *out_sec = (long long)st.st_mtim.tv_sec;
    *out_nsec = st.st_mtim.tv_nsec;
#endif
    FILE *fp = fopen(path_str, "rb");
    if (!fp) return SIZE_MAX;
    size_t n = 0, cap = 64;
    char **lines = xrealloc(NULL, cap, sizeof *lines);
    char *line = NULL;
    size_t lcap = 0;
    ssize_t r;
    while ((r = getline(&line, &lcap, fp)) >= 0) {
        while (r > 0 && (line[r - 1] == '\n' || line[r - 1] == '\r')) line[--r] = 0;
        if (n == cap) {
            cap *= 2;
            lines = xrealloc(lines, cap, sizeof *lines);
        }
        lines[n++] = xstrndup(line, (size_t)r);
    }
    free(line);
    fclose(fp);
    *out_lines = lines;
    return n;
}

static void free_lines(char **lines, size_t n) {
    for (size_t i = 0; i < n; i++) free(lines[i]);
    free(lines);
}

static int parse_decl_kind(const char *line, bool *is_pub, const char **kind, const char **rest) {
    const char *p = line;
    *is_pub = false;
    if (has_prefix(p, "pub ")) {
        *is_pub = true;
        p += 4;
        while (*p == ' ' || *p == '\t') p++;
    }
    if (has_prefix(p, "extern fn ")) {
        *kind = "fn";
        *rest = p + 10;
        return 1;
    }
    static const struct { const char *prefix, *kind; } tbl[] = {
        {"fn ", "fn"}, {"actor ", "actor"}, {"service ", "service"},
        {"struct ", "struct"}, {"type ", "type"}, {"trait ", "trait"},
        {"test ", "test"}, {NULL, NULL}
    };
    for (int i = 0; tbl[i].prefix; i++) {
        if (has_prefix(p, tbl[i].prefix)) {
            if (!strcmp(tbl[i].kind, "test") && *is_pub) return 0;
            *kind = tbl[i].kind;
            *rest = p + strlen(tbl[i].prefix);
            return 1;
        }
    }
    return 0;
}

static int paren_delta(const char *line, bool *in_str) {
    int d = 0;
    for (const char *p = line; *p; p++) {
        if (*in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') *in_str = false;
            continue;
        }
        if (*p == '/' && p[1] == '/') break;
        if (*p == '"') *in_str = true;
        else if (*p == '(') d++;
        else if (*p == ')') d--;
    }
    return d;
}

static int nest_delta(const char *line, bool *in_str) {
    int d = 0;
    for (const char *p = line; *p; p++) {
        if (*in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') *in_str = false;
            continue;
        }
        if (*p == '/' && p[1] == '/') break;
        if (*p == '"') *in_str = true;
        else if (*p == '(' || *p == '[' || *p == '{') d++;
        else if (*p == ')' || *p == ']' || *p == '}') d--;
    }
    return d;
}

static void index_one_file(struct IdxFile *f, const char *root_dir,
                           const char *abs_path, const char *rel_path) {
    memset(f, 0, sizeof *f);
    f->rel_path = xstrdup(rel_path);
    f->pkg = pkg_for_rel(root_dir, rel_path);
    f->is_test = is_test_rel_path(rel_path);
    char **lines = NULL;
    size_t n = read_file_lines(abs_path, &lines, &f->size, &f->mtime_sec, &f->mtime_nsec);
    if (n == SIZE_MAX) return;
    f->lines = (int)n;

    char doc[200] = "";
    int doc_lines = 0;
    int nested = 0;
    bool in_str = false;
    int last_code_line = 0;
    size_t open_sym = SIZE_MAX;

    for (size_t i = 0; i < n; i++) {
        int lineno = (int)(i + 1);
        const char *raw = lines[i];
        const char *p = raw;
        while (*p == ' ' || *p == '\t') p++;
        bool blank = (*p == 0);
        bool comment = (!in_str && p[0] == '/' && p[1] == '/');

        if (blank) {
            doc[0] = 0;
            doc_lines = 0;
            continue;
        }
        if (comment) {
            if (p == raw && nested == 0) {
                const char *txt = p + 2;
                while (*txt == ' ' || *txt == '\t') txt++;
                if (*txt && doc_lines < 3) {
                    if (doc[0]) append_text_cap(doc, sizeof doc, " ", 1);
                    append_text_cap(doc, sizeof doc, txt, strlen(txt));
                    doc_lines++;
                }
            }
            continue;
        }

        int indent = (int)(p - raw);
        bool is_top = (indent == 0 && nested == 0 && !in_str);
        bool skip_call_header = false;
        if (is_top && has_prefix(p, "import ")) {
            const char *imp = p + 7;
            while (*imp == ' ' || *imp == '\t') imp++;
            char target[160];
            size_t w = 0;
            while (is_qual_char(*imp) && w + 1 < sizeof target) target[w++] = *imp++;
            target[w] = 0;
            if (w > 0) add_import(f, lineno, target);
            doc[0] = 0;
            doc_lines = 0;
            last_code_line = lineno;
            continue;
        }

        bool is_pub = false;
        const char *kind = NULL, *rest = NULL;
        if (is_top && parse_decl_kind(p, &is_pub, &kind, &rest)) {
            if (open_sym != SIZE_MAX) {
                f->syms[open_sym].end_line = last_code_line >= f->syms[open_sym].line
                                             ? last_code_line : f->syms[open_sym].line;
                open_sym = SIZE_MAX;
            }
            if (is_pub) f->has_pub = true;
            char name[140];
            size_t w = 0;
            while (is_qual_char(*rest) && w + 1 < sizeof name) name[w++] = *rest++;
            name[w] = 0;
            if (w > 0) {
                char sig[220];
                collapse_sig(sig, sizeof sig, p);
                if (!strcmp(kind, "fn") || !strcmp(kind, "actor") || !strcmp(kind, "service")) {
                    bool ps = false;
                    int pdepth = paren_delta(p, &ps);
                    size_t j = i;
                    int joined = 0;
                    while (j + 1 < n && joined < 8 && strlen(sig) < 190) {
                        size_t sl = strlen(sig);
                        bool trail = (sl > 0 && (sig[sl - 1] == ',' || sig[sl - 1] == '(')) ||
                                     (sl >= 2 && !strcmp(sig + sl - 2, "->"));
                        if (pdepth <= 0 && !trail) break;
                        const char *nx = lines[++j];
                        while (*nx == ' ' || *nx == '\t') nx++;
                        if (!*nx || (nx[0] == '/' && nx[1] == '/')) continue;
                        pdepth += paren_delta(nx, &ps);
                        char part[220];
                        collapse_sig(part, sizeof part, nx);
                        if (part[0]) {
                            size_t cur = strlen(sig);
                            if (cur > 0 && sig[cur - 1] != '(' && part[0] != ')')
                                append_text_cap(sig, sizeof sig, " ", 1);
                            append_text_cap(sig, sizeof sig, part, strlen(part));
                        }
                        joined++;
                    }
                    strip_body_suffix(sig);
                } else {
                    strip_body_suffix(sig);
                }
                struct IdxSym *s = add_sym(f, kind, is_pub, lineno, lineno, name, sig, doc);
                if (s) open_sym = f->sym_n - 1;
                skip_call_header = true;
            }
            doc[0] = 0;
            doc_lines = 0;
        } else if (indent > 0) {
            doc[0] = 0;
            doc_lines = 0;
        }

        const char *enc = (open_sym != SIZE_MAX) ? f->syms[open_sym].name : "<top>";
        scan_routes_line(f, p, lineno);
        bool call_str = in_str;
        scan_calls_line(f, p, lineno, enc, skip_call_header, &call_str);
        nested += nest_delta(p, &in_str);
        if (nested < 0) nested = 0;
        last_code_line = lineno;
    }
    if (open_sym != SIZE_MAX)
        f->syms[open_sym].end_line = last_code_line >= f->syms[open_sym].line
                                     ? last_code_line : f->syms[open_sym].line;
    free_lines(lines, n);
}

static void write_escaped(FILE *fp, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '\t': fputs("\\t", fp); break;
        case '\n': fputs("\\n", fp); break;
        case '\r': fputs("\\r", fp); break;
        case '\\': fputs("\\\\", fp); break;
        default: fputc(*s, fp); break;
        }
    }
}

static char *unescape_field(const char *s) {
    size_t n = strlen(s);
    char *out = malloc(n + 1);
    if (!out) die("out of memory");
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && s[i + 1]) {
            i++;
            if (s[i] == 't') out[w++] = '\t';
            else if (s[i] == 'n') out[w++] = '\n';
            else if (s[i] == 'r') out[w++] = '\r';
            else out[w++] = s[i];
        } else {
            out[w++] = s[i];
        }
    }
    out[w] = 0;
    return out;
}

static int split_tabs(char *line, char **cols, int max_cols) {
    int n = 0;
    cols[n++] = line;
    for (char *p = line; *p && n < max_cols; p++) {
        if (*p == '\t') {
            *p = 0;
            cols[n++] = p + 1;
        }
    }
    return n;
}

static bool idx_load(struct Idx *old, const char *cache_path, const char *root_dir) {
    memset(old, 0, sizeof *old);
    FILE *fp = fopen(cache_path, "rb");
    if (!fp) return false;
    char *line = NULL;
    size_t cap = 0;
    ssize_t r = getline(&line, &cap, fp);
    if (r < 0) { free(line); fclose(fp); return false; }
    while (r > 0 && (line[r - 1] == '\n' || line[r - 1] == '\r')) line[--r] = 0;
    char *cols[12];
    int nc = split_tabs(line, cols, 12);
    if (nc != 2 || strcmp(cols[0], "INSTAR-IDX 1") != 0) {
        free(line); fclose(fp); return false;
    }
    char *cached_root = unescape_field(cols[1]);
    bool same_root = !strcmp(cached_root, root_dir);
    free(cached_root);
    if (!same_root) { free(line); fclose(fp); return false; }

    struct IdxFile *cur = NULL;
    while ((r = getline(&line, &cap, fp)) >= 0) {
        while (r > 0 && (line[r - 1] == '\n' || line[r - 1] == '\r')) line[--r] = 0;
        if (!line[0]) continue;
        nc = split_tabs(line, cols, 12);
        if (!strcmp(cols[0], "F") && nc == 9 && old->file_n < IDX_MAX_FILES) {
            if (old->file_n == old->file_cap) {
                old->file_cap = old->file_cap ? old->file_cap * 2 : 32;
                old->files = xrealloc(old->files, old->file_cap, sizeof *old->files);
            }
            cur = &old->files[old->file_n++];
            memset(cur, 0, sizeof *cur);
            cur->rel_path = unescape_field(cols[1]);
            cur->pkg = unescape_field(cols[2]);
            cur->mtime_sec = atoll(cols[3]);
            cur->mtime_nsec = atol(cols[4]);
            cur->size = atoll(cols[5]);
            cur->lines = atoi(cols[6]);
            cur->has_pub = atoi(cols[7]) != 0;
            cur->is_test = atoi(cols[8]) != 0;
        } else if (cur && !strcmp(cols[0], "I") && nc == 3) {
            char *t = unescape_field(cols[2]);
            add_import(cur, atoi(cols[1]), t);
            free(t);
        } else if (cur && !strcmp(cols[0], "S") && nc == 8) {
            char *k = unescape_field(cols[1]);
            char *nm = unescape_field(cols[5]);
            char *sg = unescape_field(cols[6]);
            char *dc = unescape_field(cols[7]);
            add_sym(cur, k, atoi(cols[2]) != 0, atoi(cols[3]), atoi(cols[4]), nm, sg, dc);
            free(k); free(nm); free(sg); free(dc);
        } else if (cur && !strcmp(cols[0], "R") && nc == 3) {
            char *lb = unescape_field(cols[2]);
            add_route(cur, atoi(cols[1]), lb);
            free(lb);
        } else if (cur && !strcmp(cols[0], "C") && nc == 4) {
            char *cl = unescape_field(cols[2]);
            char *en = unescape_field(cols[3]);
            add_call(cur, atoi(cols[1]), cl, en);
            free(cl); free(en);
        } else {
            free(line);
            fclose(fp);
            idx_free(old);
            return false;
        }
    }
    free(line);
    fclose(fp);
    return true;
}

static void idx_save(const struct Idx *idx) {
    char bin_dir[PATH_MAX], tmp_path[PATH_MAX];
    strcpy(bin_dir, idx->cache);
    char *slash = strrchr(bin_dir, '/');
    if (slash) {
        slash[slash == bin_dir] = 0;
        if (mkdir(bin_dir, 0700) && errno != EEXIST) return;
    }
    if (snprintf(tmp_path, sizeof tmp_path, "%s.XXXXXX", idx->cache) >= (int)sizeof tmp_path)
        return;
    int fd = mkstemp(tmp_path);
    if (fd < 0) return;
    FILE *fp = fdopen(fd, "wb");
    if (!fp) { close(fd); unlink(tmp_path); return; }
    fputs("INSTAR-IDX 1\t", fp);
    write_escaped(fp, idx->root);
    fputc('\n', fp);
    for (size_t i = 0; i < idx->file_n; i++) {
        const struct IdxFile *f = &idx->files[i];
        fputs("F\t", fp);
        write_escaped(fp, f->rel_path);
        fputc('\t', fp);
        write_escaped(fp, f->pkg);
        fprintf(fp, "\t%lld\t%ld\t%lld\t%d\t%d\t%d\n",
                f->mtime_sec, f->mtime_nsec, f->size, f->lines,
                f->has_pub ? 1 : 0, f->is_test ? 1 : 0);
        for (size_t j = 0; j < f->import_n; j++) {
            fprintf(fp, "I\t%d\t", f->imports[j].line);
            write_escaped(fp, f->imports[j].target);
            fputc('\n', fp);
        }
        for (size_t j = 0; j < f->sym_n; j++) {
            const struct IdxSym *s = &f->syms[j];
            fputs("S\t", fp);
            write_escaped(fp, s->kind);
            fprintf(fp, "\t%d\t%d\t%d\t", s->is_pub ? 1 : 0, s->line, s->end_line);
            write_escaped(fp, s->name);
            fputc('\t', fp);
            write_escaped(fp, s->sig);
            fputc('\t', fp);
            write_escaped(fp, s->doc);
            fputc('\n', fp);
        }
        for (size_t j = 0; j < f->route_n; j++) {
            fprintf(fp, "R\t%d\t", f->routes[j].line);
            write_escaped(fp, f->routes[j].label);
            fputc('\n', fp);
        }
        for (size_t j = 0; j < f->call_n; j++) {
            fprintf(fp, "C\t%d\t", f->calls[j].line);
            write_escaped(fp, f->calls[j].callee);
            fputc('\t', fp);
            write_escaped(fp, f->calls[j].enclosing);
            fputc('\n', fp);
        }
    }
    if (fclose(fp) || rename(tmp_path, idx->cache)) unlink(tmp_path);
}

struct Discovered {
    char **rels;
    size_t n, cap;
};

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void discover_ins(struct Discovered *d, const char *root_dir,
                         const char *rel_dir, int depth) {
    if (depth > IDX_MAX_DEPTH || d->n >= IDX_MAX_FILES) return;
    char full[PATH_MAX];
    if (*rel_dir) path(full, root_dir, rel_dir);
    else strcpy(full, root_dir);
    DIR *dir = opendir(full);
    if (!dir) return;
    struct dirent *e;
    while ((e = readdir(dir)) && d->n < IDX_MAX_FILES) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (is_skip_dir(e->d_name)) continue;
        char child_rel[PATH_MAX], child_full[PATH_MAX];
        if (*rel_dir) path(child_rel, rel_dir, e->d_name);
        else {
            if (strlen(e->d_name) >= PATH_MAX) continue;
            strcpy(child_rel, e->d_name);
        }
        path(child_full, root_dir, child_rel);
        struct stat st;
        if (lstat(child_full, &st)) continue;
        if (S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) {
            discover_ins(d, root_dir, child_rel, depth + 1);
        } else if (S_ISREG(st.st_mode) && ends(e->d_name, ".ins")) {
            if (d->n == d->cap) {
                d->cap = d->cap ? d->cap * 2 : 64;
                d->rels = xrealloc(d->rels, d->cap, sizeof *d->rels);
            }
            d->rels[d->n++] = xstrdup(child_rel);
        }
    }
    closedir(dir);
}

static int cmp_idx_file_rel(const void *a, const void *b) {
    return strcmp(((const struct IdxFile *)a)->rel_path,
                  ((const struct IdxFile *)b)->rel_path);
}

static struct IdxFile *find_old_file(struct Idx *old, const char *rel) {
    size_t lo = 0, hi = old->file_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(old->files[mid].rel_path, rel);
        if (c == 0) return &old->files[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

static void idx_refresh(struct Idx *idx, const char *compiler_root, const char *target) {
    memset(idx, 0, sizeof *idx);
    char abs[PATH_MAX];
    if (!realpath(target, abs)) ioerr(target);
    struct stat st;
    if (stat(abs, &st)) ioerr(abs);
    if (S_ISREG(st.st_mode)) {
        idx->is_single_file = true;
        strcpy(idx->root, abs);
        char *slash = strrchr(idx->root, '/');
        if (slash) slash[slash == idx->root] = 0;
        idx->files = xrealloc(NULL, 1, sizeof *idx->files);
        idx->file_cap = 1;
        idx->file_n = 1;
        index_one_file(&idx->files[0], idx->root, abs, base_name(abs));
        if (!strcmp(idx->files[0].pkg, "src") || !strcmp(idx->files[0].pkg, "tests")) {
            char parent_dir[PATH_MAX];
            strcpy(parent_dir, idx->root);
            char *ps = strrchr(parent_dir, '/');
            if (ps) {
                ps[ps == parent_dir] = 0;
                free(idx->files[0].pkg);
                idx->files[0].pkg = xstrdup(base_name(parent_dir));
            }
        }
        idx->reindexed = 1;
        idx->total_syms = idx->files[0].sym_n;
        idx->total_imports = idx->files[0].import_n;
        idx->total_routes = idx->files[0].route_n;
        idx->total_calls = idx->files[0].call_n;
        return;
    }
    if (!S_ISDIR(st.st_mode)) die("expected file or directory");
    strcpy(idx->root, abs);
    uint64_t h = fnv1a_64(abs);
    char cache_name[64];
    snprintf(cache_name, sizeof cache_name, "bin/index-%016llx.idx", (unsigned long long)h);
    path(idx->cache, compiler_root, cache_name);

    struct Idx old;
    bool had_cache = idx_load(&old, idx->cache, idx->root);
    if (had_cache && old.file_n > 1)
        qsort(old.files, old.file_n, sizeof *old.files, cmp_idx_file_rel);

    struct Discovered d = {0};
    discover_ins(&d, idx->root, "", 0);
    if (d.n > 1) qsort(d.rels, d.n, sizeof *d.rels, cmp_str_ptr);

    /* 0 = removed (free), 1 = replaced/reindexed (free), 2 = reused (ownership moved) */
    uint8_t *old_state = (had_cache && old.file_n) ? calloc(old.file_n, sizeof *old_state) : NULL;
    if (had_cache && old.file_n && !old_state) die("out of memory");
    idx->files = xrealloc(NULL, d.n ? d.n : 1, sizeof *idx->files);
    idx->file_cap = d.n ? d.n : 1;
    idx->file_n = d.n;
    for (size_t i = 0; i < d.n; i++) {
        char full[PATH_MAX];
        path(full, idx->root, d.rels[i]);
        struct stat fst;
        long long sec = 0, sz = 0;
        long nsec = 0;
        if (!stat(full, &fst)) {
            sz = (long long)fst.st_size;
#ifdef __APPLE__
            sec = (long long)fst.st_mtimespec.tv_sec;
            nsec = fst.st_mtimespec.tv_nsec;
#else
            sec = (long long)fst.st_mtim.tv_sec;
            nsec = fst.st_mtim.tv_nsec;
#endif
        }
        struct IdxFile *hit = had_cache ? find_old_file(&old, d.rels[i]) : NULL;
        if (hit && hit->mtime_sec == sec && hit->mtime_nsec == nsec && hit->size == sz) {
            idx->files[i] = *hit;
            old_state[hit - old.files] = 2;
            idx->reused++;
        } else {
            if (hit) old_state[hit - old.files] = 1;
            index_one_file(&idx->files[i], idx->root, full, d.rels[i]);
            idx->reindexed++;
        }
        idx->total_syms += idx->files[i].sym_n;
        idx->total_imports += idx->files[i].import_n;
        idx->total_routes += idx->files[i].route_n;
        idx->total_calls += idx->files[i].call_n;
        free(d.rels[i]);
    }
    free(d.rels);
    if (had_cache) {
        for (size_t i = 0; i < old.file_n; i++) {
            uint8_t st_i = old_state ? old_state[i] : 0;
            if (st_i == 0) idx->removed++;
            if (st_i != 2) idx_file_free(&old.files[i]);
        }
        free(old_state);
        free(old.files);
    }
    if (!had_cache || idx->reindexed > 0 || idx->removed > 0)
        idx_save(idx);
}

/* ---------- instar index ---------- */
int instar_driver_index(const char *root, int argc, char **argv) {
    bool as_json = false;
    const char *target = ".";
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) as_json = true;
        else if (argv[i][0] == '-') die("usage: instar index [TARGET] [--json]");
        else target = argv[i];
    }
    struct Idx idx;
    idx_refresh(&idx, root, target);
    if (as_json) {
        fputs("{\"root\":", stdout);
        lm_quote_json(stdout, idx.root);
        fputs(",\"cache\":", stdout);
        lm_quote_json(stdout, idx.is_single_file ? "" : idx.cache);
        printf(",\"files\":%zu,\"reindexed\":%zu,\"reused\":%zu,\"removed\":%zu,"
               "\"symbols\":%zu,\"imports\":%zu,\"routes\":%zu,\"calls\":%zu}\n",
               idx.file_n, idx.reindexed, idx.reused, idx.removed,
               idx.total_syms, idx.total_imports, idx.total_routes, idx.total_calls);
    } else {
        printf("indexed %s: %zu files (%zu updated, %zu cached, %zu removed), "
               "%zu symbols, %zu imports, %zu routes\n",
               target, idx.file_n, idx.reindexed, idx.reused, idx.removed,
               idx.total_syms, idx.total_imports, idx.total_routes);
    }
    idx_free(&idx);
    return 0;
}

/* ---------- instar map ---------- */
struct PkgAgg {
    char *name;
    size_t files;
    int lines;
    char **imports;
    size_t import_n, import_cap;
    size_t n_actor, n_service, n_struct, n_type, n_trait, n_fn;
    char **pub_names;
    size_t pub_n, pub_cap;
};

static int cmp_pkg_agg(const void *a, const void *b) {
    const struct PkgAgg *pa = a, *pb = b;
    bool sa = has_prefix(pa->name, "std::"), sb = has_prefix(pb->name, "std::");
    if (sa != sb) return sa ? 1 : -1;
    return strcmp(pa->name, pb->name);
}

static struct PkgAgg *get_pkg(struct PkgAgg **pkgs, size_t *n, size_t *cap, const char *name) {
    for (size_t i = 0; i < *n; i++)
        if (!strcmp((*pkgs)[i].name, name)) return &(*pkgs)[i];
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *pkgs = xrealloc(*pkgs, *cap, sizeof **pkgs);
    }
    struct PkgAgg *p = &(*pkgs)[(*n)++];
    memset(p, 0, sizeof *p);
    p->name = xstrdup(name);
    return p;
}

static void add_unique_str(char ***arr, size_t *n, size_t *cap, const char *s) {
    for (size_t i = 0; i < *n; i++)
        if (!strcmp((*arr)[i], s)) return;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *arr = xrealloc(*arr, *cap, sizeof **arr);
    }
    (*arr)[(*n)++] = xstrdup(s);
}

static void free_pkgs(struct PkgAgg *pkgs, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(pkgs[i].name);
        for (size_t j = 0; j < pkgs[i].import_n; j++) free(pkgs[i].imports[j]);
        free(pkgs[i].imports);
        for (size_t j = 0; j < pkgs[i].pub_n; j++) free(pkgs[i].pub_names[j]);
        free(pkgs[i].pub_names);
    }
    free(pkgs);
}

static void format_compact_imports(const struct PkgAgg *p, char *buf, size_t cap) {
    buf[0] = 0;
    if (p->import_n == 0) return;
    bool std_used = false;
    char std_list[160] = "";
    size_t std_n = 0;
    size_t local_n = 0;
    for (size_t i = 0; i < p->import_n; i++) {
        const char *im = p->imports[i];
        if (!strcmp(im, p->name)) continue;
        if (has_prefix(im, "std::")) {
            std_used = true;
            if (std_n < 6) {
                if (std_n) append_text_cap(std_list, sizeof std_list, ",", 1);
                append_text_cap(std_list, sizeof std_list, im + 5, strlen(im + 5));
            }
            std_n++;
        } else {
            if (local_n < 6) {
                if (buf[0]) append_text_cap(buf, cap, ", ", 2);
                append_text_cap(buf, cap, im, strlen(im));
            }
            local_n++;
        }
    }
    if (local_n > 6) {
        char more[24];
        snprintf(more, sizeof more, ", +%zu", local_n - 6);
        append_text_cap(buf, cap, more, strlen(more));
    }
    if (std_used) {
        if (buf[0]) append_text_cap(buf, cap, ", ", 2);
        if (std_n == 1) {
            append_text_cap(buf, cap, "std::", 5);
            append_text_cap(buf, cap, std_list, strlen(std_list));
        } else {
            append_text_cap(buf, cap, "std::{", 6);
            append_text_cap(buf, cap, std_list, strlen(std_list));
            if (std_n > 6) {
                char more[24];
                snprintf(more, sizeof more, ",+%zu", std_n - 6);
                append_text_cap(buf, cap, more, strlen(more));
            }
            append_text_cap(buf, cap, "}", 1);
        }
    }
}

static bool sym_matches_query(const struct IdxSym *s, const char *name) {
    if (!strcmp(s->name, name)) return true;
    const char *sh = sym_short_name(s->name);
    if (!strcmp(sh, name)) return true;
    return false;
}

static int map_symbol(const struct Idx *idx, const char *name, bool as_json) {
    size_t matches = 0;
    /* Pass 1: exact; Pass 2: suffix; Pass 3: case-insensitive exact/suffix */
    int pass_hit = 0;
    for (int pass = 1; pass <= 3 && !pass_hit; pass++) {
        for (size_t i = 0; i < idx->file_n; i++) {
            const struct IdxFile *f = &idx->files[i];
            for (size_t j = 0; j < f->sym_n; j++) {
                const struct IdxSym *s = &f->syms[j];
                bool ok = (pass == 1 && !strcmp(s->name, name)) ||
                          (pass == 2 && sym_matches_query(s, name)) ||
                          (pass == 3 && (equals_ci(s->name, name) || equals_ci(sym_short_name(s->name), name)));
                if (ok) { pass_hit = pass; break; }
            }
            if (pass_hit) break;
        }
    }
    if (as_json) {
        fputs("{\"symbol\":", stdout);
        lm_quote_json(stdout, name);
        fputs(",\"matches\":[", stdout);
    }
    if (pass_hit) {
        for (size_t i = 0; i < idx->file_n; i++) {
            const struct IdxFile *f = &idx->files[i];
            for (size_t j = 0; j < f->sym_n; j++) {
                const struct IdxSym *s = &f->syms[j];
                bool ok = (pass_hit == 1 && !strcmp(s->name, name)) ||
                          (pass_hit == 2 && sym_matches_query(s, name)) ||
                          (pass_hit == 3 && (equals_ci(s->name, name) || equals_ci(sym_short_name(s->name), name)));
                if (!ok) continue;
                char full[PATH_MAX];
                path(full, idx->root, f->rel_path);
                char **lines = NULL;
                long long sz = 0, sec = 0;
                long nsec = 0;
                size_t ln = read_file_lines(full, &lines, &sz, &sec, &nsec);
                int start = s->line < 1 ? 1 : s->line;
                int end = s->end_line < start ? start : s->end_line;
                if (ln != SIZE_MAX && end > (int)ln) end = (int)ln;
                if (as_json) {
                    if (matches) fputc(',', stdout);
                    fputs("{\"file\":", stdout);
                    lm_quote_json(stdout, f->rel_path);
                    printf(",\"line\":%d,\"end_line\":%d,\"kind\":", start, end);
                    lm_quote_json(stdout, s->kind);
                    printf(",\"pub\":%s,\"name\":", s->is_pub ? "true" : "false");
                    lm_quote_json(stdout, s->name);
                    fputs(",\"sig\":", stdout);
                    lm_quote_json(stdout, s->sig);
                    fputs(",\"source\":", stdout);
                    FILE *ms = NULL;
                    char *src = NULL;
                    size_t slen = 0;
                    ms = open_memstream(&src, &slen);
                    if (ms && ln != SIZE_MAX) {
                        int shown = 0;
                        for (int k = start; k <= end && shown < SYM_MAX_DUMP_LINES; k++, shown++) {
                            if (shown) fputc('\n', ms);
                            fputs(lines[k - 1], ms);
                        }
                        if (end - start + 1 > SYM_MAX_DUMP_LINES)
                            fprintf(ms, "\n... (+%d lines)", end - start + 1 - SYM_MAX_DUMP_LINES);
                    }
                    if (ms) fclose(ms);
                    lm_quote_json(stdout, src ? src : "");
                    free(src);
                    fputc('}', stdout);
                } else {
                    if (matches) fputc('\n', stdout);
                    printf("%s:%d-%d %s\n", f->rel_path, start, end, s->sig);
                    if (ln != SIZE_MAX) {
                        int shown = 0;
                        for (int k = start; k <= end && shown < SYM_MAX_DUMP_LINES; k++, shown++)
                            printf("%4d| %s\n", k, lines[k - 1]);
                        if (end - start + 1 > SYM_MAX_DUMP_LINES)
                            printf("     ... (+%d lines)\n", end - start + 1 - SYM_MAX_DUMP_LINES);
                    }
                }
                if (ln != SIZE_MAX) free_lines(lines, ln);
                matches++;
            }
        }
    }
    if (as_json) puts("]}");
    else if (!matches) fprintf(stderr, "instar map: symbol not found: %s\n", name);
    return matches ? 0 : 1;
}

static void print_outline_members(FILE *out, const char *abs_path, const struct IdxSym *s,
                                  bool as_json, bool *first_member) {
    if (strcmp(s->kind, "struct") && strcmp(s->kind, "type") &&
        strcmp(s->kind, "trait") && strcmp(s->kind, "service"))
        return;
    if (s->end_line <= s->line) return;
    char **lines = NULL;
    long long sz = 0, sec = 0;
    long nsec = 0;
    size_t n = read_file_lines(abs_path, &lines, &sz, &sec, &nsec);
    if (n == SIZE_MAX) return;
    int max_end = s->end_line < (int)n ? s->end_line : (int)n;
    int shown = 0;
    for (int k = s->line + 1; k <= max_end && shown < 24; k++) {
        const char *p = lines[k - 1];
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || (p[0] == '/' && p[1] == '/')) continue;
        if ((int)(p - lines[k - 1]) > 4) continue;
        if (as_json) {
            if (!*first_member) fputc(',', out);
            *first_member = false;
            lm_quote_json(out, p);
        } else {
            fprintf(out, "    L%d %s\n", k, p);
        }
        shown++;
    }
    free_lines(lines, n);
}

static int map_file_outline(const struct Idx *idx, const struct IdxFile *f, bool as_json) {
    char full[PATH_MAX];
    path(full, idx->root, f->rel_path);
    if (as_json) {
        fputs("{\"file\":", stdout);
        lm_quote_json(stdout, f->rel_path);
        fputs(",\"package\":", stdout);
        lm_quote_json(stdout, f->pkg);
        printf(",\"lines\":%d,\"imports\":[", f->lines);
        for (size_t i = 0; i < f->import_n; i++) {
            if (i) fputc(',', stdout);
            lm_quote_json(stdout, f->imports[i].target);
        }
        fputs("],\"symbols\":[", stdout);
        for (size_t i = 0; i < f->sym_n; i++) {
            const struct IdxSym *s = &f->syms[i];
            if (i) fputc(',', stdout);
            fputs("{\"kind\":", stdout);
            lm_quote_json(stdout, s->kind);
            printf(",\"pub\":%s,\"name\":", s->is_pub ? "true" : "false");
            lm_quote_json(stdout, s->name);
            printf(",\"line\":%d,\"end_line\":%d,\"sig\":", s->line, s->end_line);
            lm_quote_json(stdout, s->sig);
            fputs(",\"members\":[", stdout);
            bool first_m = true;
            print_outline_members(stdout, full, s, true, &first_m);
            fputs("]}", stdout);
        }
        puts("]}");
        return 0;
    }
    printf("%s (%s, %d lines)\n", f->rel_path, f->pkg, f->lines);
    if (f->import_n) {
        fputs("  imports:", stdout);
        for (size_t i = 0; i < f->import_n; i++)
            printf(" %s", f->imports[i].target);
        fputc('\n', stdout);
    }
    for (size_t i = 0; i < f->sym_n; i++) {
        const struct IdxSym *s = &f->syms[i];
        printf("  L%d-%d %s%s\n", s->line, s->end_line, s->is_pub ? "pub " : "", s->sig);
        bool unused = true;
        print_outline_members(stdout, full, s, false, &unused);
    }
    return 0;
}

static void add_pkg_counts(struct PkgAgg *p, const struct IdxFile *f) {
    for (size_t j = 0; j < f->sym_n; j++) {
        const struct IdxSym *s = &f->syms[j];
        if (!strcmp(s->kind, "test")) continue;
        bool exported = f->has_pub ? s->is_pub : true;
        if (!exported) continue;
        if (!strcmp(s->kind, "actor")) p->n_actor++;
        else if (!strcmp(s->kind, "service")) p->n_service++;
        else if (!strcmp(s->kind, "struct")) p->n_struct++;
        else if (!strcmp(s->kind, "type")) p->n_type++;
        else if (!strcmp(s->kind, "trait")) p->n_trait++;
        else if (!strcmp(s->kind, "fn")) p->n_fn++;
        if (!strcmp(s->kind, "actor") || !strcmp(s->kind, "service") || !strcmp(s->kind, "trait"))
            add_unique_str(&p->pub_names, &p->pub_n, &p->pub_cap, sym_short_name(s->name));
    }
    for (size_t j = 0; j < f->sym_n; j++) {
        const struct IdxSym *s = &f->syms[j];
        if (!strcmp(s->kind, "test")) continue;
        bool exported = f->has_pub ? s->is_pub : true;
        if (!exported) continue;
        if (!strcmp(s->kind, "struct") || !strcmp(s->kind, "type") || !strcmp(s->kind, "fn"))
            add_unique_str(&p->pub_names, &p->pub_n, &p->pub_cap, sym_short_name(s->name));
    }
}

static void format_counts(const struct PkgAgg *p, char *buf, size_t cap) {
    buf[0] = 0;
    struct { const char *label; size_t val; } items[] = {
        {"actor", p->n_actor}, {"service", p->n_service}, {"trait", p->n_trait},
        {"struct", p->n_struct}, {"type", p->n_type}, {"fn", p->n_fn}
    };
    for (int i = 0; i < 6; i++) {
        if (!items[i].val) continue;
        char tok[48];
        snprintf(tok, sizeof tok, "%s%s:%zu", buf[0] ? " " : "", items[i].label, items[i].val);
        append_text_cap(buf, cap, tok, strlen(tok));
    }
}

int instar_driver_map(const char *root, int argc, char **argv) {
    bool as_json = false;
    const char *symbol = NULL;
    const char *target = ".";
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) as_json = true;
        else if (!strcmp(argv[i], "--symbol")) {
            if (i + 1 >= argc) die("--symbol needs a name");
            symbol = argv[++i];
        } else if (argv[i][0] == '-') {
            die("usage: instar map [TARGET] [--json] [--symbol NAME]");
        } else {
            target = argv[i];
        }
    }
    struct Idx idx;
    idx_refresh(&idx, root, target);
    if (symbol) {
        int rc = map_symbol(&idx, symbol, as_json);
        idx_free(&idx);
        return rc;
    }
    if (idx.is_single_file && idx.file_n == 1) {
        int rc = map_file_outline(&idx, &idx.files[0], as_json);
        idx_free(&idx);
        return rc;
    }

    struct PkgAgg *pkgs = NULL;
    size_t pkg_n = 0, pkg_cap = 0;
    int total_lines = 0;
    size_t non_test_files = 0;
    for (size_t i = 0; i < idx.file_n; i++) {
        const struct IdxFile *f = &idx.files[i];
        total_lines += f->lines;
        if (f->is_test) continue;
        non_test_files++;
        struct PkgAgg *p = get_pkg(&pkgs, &pkg_n, &pkg_cap, f->pkg);
        p->files++;
        p->lines += f->lines;
        for (size_t j = 0; j < f->import_n; j++)
            add_unique_str(&p->imports, &p->import_n, &p->import_cap, f->imports[j].target);
        add_pkg_counts(p, f);
    }
    if (pkg_n > 1) qsort(pkgs, pkg_n, sizeof *pkgs, cmp_pkg_agg);

    if (as_json) {
        fputs("{\"root\":", stdout);
        lm_quote_json(stdout, idx.root);
        printf(",\"files\":%zu,\"lines\":%d,\"packages\":[", idx.file_n, total_lines);
        for (size_t i = 0; i < pkg_n; i++) {
            const struct PkgAgg *p = &pkgs[i];
            if (i) fputc(',', stdout);
            fputs("{\"name\":", stdout);
            lm_quote_json(stdout, p->name);
            printf(",\"files\":%zu,\"lines\":%d,\"imports\":[", p->files, p->lines);
            for (size_t j = 0; j < p->import_n; j++) {
                if (j) fputc(',', stdout);
                lm_quote_json(stdout, p->imports[j]);
            }
            printf("],\"counts\":{\"actor\":%zu,\"service\":%zu,\"struct\":%zu,"
                   "\"type\":%zu,\"trait\":%zu,\"fn\":%zu},\"public\":[",
                   p->n_actor, p->n_service, p->n_struct, p->n_type, p->n_trait, p->n_fn);
            for (size_t j = 0; j < p->pub_n; j++) {
                if (j) fputc(',', stdout);
                lm_quote_json(stdout, p->pub_names[j]);
            }
            fputs("]}", stdout);
        }
        fputs("],\"routes\":[", stdout);
        size_t rc = 0;
        for (size_t i = 0; i < idx.file_n; i++) {
            const struct IdxFile *f = &idx.files[i];
            for (size_t j = 0; j < f->route_n; j++) {
                if (rc++) fputc(',', stdout);
                fputs("{\"label\":", stdout);
                lm_quote_json(stdout, f->routes[j].label);
                fputs(",\"file\":", stdout);
                lm_quote_json(stdout, f->rel_path);
                printf(",\"line\":%d}", f->routes[j].line);
            }
        }
        puts("]}");
        free_pkgs(pkgs, pkg_n);
        idx_free(&idx);
        return 0;
    }

    /* Single-package directory: show compact file outline (<60 lines). */
    if (pkg_n == 1 && non_test_files <= 6) {
        int lines_out = 0;
        printf("map %s (%zu files, %d lines, pkg %s, %zu syms)\n",
               base_name(idx.root), idx.file_n, total_lines, pkgs[0].name, idx.total_syms);
        lines_out++;
        char imp[220];
        format_compact_imports(&pkgs[0], imp, sizeof imp);
        if (imp[0]) {
            printf("  -> %s\n", imp);
            lines_out++;
        }
        for (size_t i = 0; i < idx.file_n && lines_out < MAP_MAX_LINES - 1; i++) {
            const struct IdxFile *f = &idx.files[i];
            if (f->is_test) continue;
            printf("%s (%dL):\n", f->rel_path, f->lines);
            lines_out++;
            for (size_t j = 0; j < f->sym_n && lines_out < MAP_MAX_LINES - 1; j++) {
                const struct IdxSym *s = &f->syms[j];
                printf("  L%d %s%s\n", s->line, s->is_pub ? "pub " : "", s->sig);
                lines_out++;
            }
        }
        if (idx.total_routes && lines_out < MAP_MAX_LINES - 2) {
            printf("routes (%zu):\n", idx.total_routes);
            lines_out++;
            size_t shown = 0;
            for (size_t i = 0; i < idx.file_n && lines_out < MAP_MAX_LINES - 1; i++) {
                const struct IdxFile *f = &idx.files[i];
                for (size_t j = 0; j < f->route_n && lines_out < MAP_MAX_LINES - 1; j++) {
                    printf("  %s  %s:%d\n", f->routes[j].label, f->rel_path, f->routes[j].line);
                    lines_out++;
                    shown++;
                }
            }
            if (shown < idx.total_routes)
                printf("  ... +%zu more routes\n", idx.total_routes - shown);
        }
        free_pkgs(pkgs, pkg_n);
        idx_free(&idx);
        return 0;
    }

    /* Multi-package / workspace view: strictly <60 lines. */
    int lines_out = 0;
    printf("map %s (%zu files, %d lines, %zu pkgs, %zu syms)\n",
           base_name(idx.root), idx.file_n, total_lines, pkg_n, idx.total_syms);
    lines_out++;
    size_t route_budget = idx.total_routes ? (idx.total_routes < 10 ? idx.total_routes + 1 : 10) : 0;
    size_t pkg_budget = (size_t)MAP_MAX_LINES - 2 - route_budget;
    bool two_line = (pkg_n * 2 + 1 <= pkg_budget);
    size_t shown_pkgs = 0;
    for (size_t i = 0; i < pkg_n; i++) {
        size_t need = two_line ? 2 : 1;
        if ((size_t)lines_out + need > pkg_budget + 1) break;
        const struct PkgAgg *p = &pkgs[i];
        char imp[220], cnt[160];
        format_compact_imports(p, imp, sizeof imp);
        format_counts(p, cnt, sizeof cnt);
        if (two_line) {
            printf("  %s (%zuf, %dL)%s%s\n", p->name, p->files, p->lines,
                   imp[0] ? " -> " : "", imp);
            char names[180] = "";
            size_t sn = 0;
            for (size_t j = 0; j < p->pub_n && sn < 8; j++) {
                if (sn) append_text_cap(names, sizeof names, ", ", 2);
                append_text_cap(names, sizeof names, p->pub_names[j], strlen(p->pub_names[j]));
                sn++;
            }
            if (p->pub_n > sn) {
                char more[24];
                snprintf(more, sizeof more, ", +%zu", p->pub_n - sn);
                append_text_cap(names, sizeof names, more, strlen(more));
            }
            printf("    %s%s%s\n", cnt[0] ? cnt : "(empty)",
                   names[0] ? " | " : "", names);
            lines_out += 2;
        } else {
            printf("  %s (%zuf)%s%s%s%s\n", p->name, p->files,
                   imp[0] ? " -> " : "", imp,
                   cnt[0] ? " | " : "", cnt);
            lines_out++;
        }
        shown_pkgs++;
    }
    if (shown_pkgs < pkg_n) {
        printf("  ... +%zu more packages\n", pkg_n - shown_pkgs);
        lines_out++;
    }
    if (idx.total_routes && lines_out < MAP_MAX_LINES - 1) {
        printf("routes (%zu):\n", idx.total_routes);
        lines_out++;
        size_t shown = 0;
        for (size_t i = 0; i < idx.file_n && lines_out < MAP_MAX_LINES - 1; i++) {
            const struct IdxFile *f = &idx.files[i];
            for (size_t j = 0; j < f->route_n && lines_out < MAP_MAX_LINES - 1; j++) {
                printf("  %s  %s:%d\n", f->routes[j].label, f->rel_path, f->routes[j].line);
                lines_out++;
                shown++;
            }
        }
        if (shown < idx.total_routes)
            printf("  ... +%zu more routes\n", idx.total_routes - shown);
    }
    free_pkgs(pkgs, pkg_n);
    idx_free(&idx);
    return 0;
}

/* ---------- instar search ---------- */
struct Hit {
    int score;
    const char *match_type;
    const char *file;
    int line, end_line;
    const char *kind;
    bool is_pub;
    const char *name;
    const char *sig;
    const char *extra; /* enclosing fn for call */
};

static int cmp_hit(const void *a, const void *b) {
    const struct Hit *ha = a, *hb = b;
    if (ha->score != hb->score) return hb->score - ha->score;
    size_t la = strlen(ha->name), lb = strlen(hb->name);
    if (la != lb) return la < lb ? -1 : 1;
    int fc = strcmp(ha->file, hb->file);
    if (fc) return fc;
    return ha->line - hb->line;
}

static bool path_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static bool import_matches(const char *imp, const char *pkg) {
    if (!strcmp(imp, pkg)) return true;
    size_t n = strlen(pkg);
    return !strncmp(imp, pkg, n) && !strncmp(imp + n, "::", 2);
}

static bool callee_matches(const char *callee, const char *want) {
    if (!strcmp(callee, want)) return true;
    if (!strstr(want, "::") && !strcmp(sym_short_name(callee), want)) return true;
    return false;
}

int instar_driver_search(const char *root, int argc, char **argv) {
    const char *kind = NULL;
    const char *callers = NULL;
    const char *imports = NULL;
    int limit = IDX_SEARCH_DEFAULT_LIMIT;
    bool as_json = false;
    const char *pos[2] = {NULL, NULL};
    int pos_n = 0;

    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) as_json = true;
        else if (!strcmp(argv[i], "--kind") && i + 1 < argc) kind = argv[++i];
        else if (!strcmp(argv[i], "--callers") && i + 1 < argc) callers = argv[++i];
        else if (!strcmp(argv[i], "--imports") && i + 1 < argc) imports = argv[++i];
        else if (!strcmp(argv[i], "--limit") && i + 1 < argc) {
            limit = atoi(argv[++i]);
            if (limit < 0) die("--limit must be non-negative");
        } else if (argv[i][0] == '-') {
            die("usage: instar search [QUERY] [TARGET] [--kind K] [--callers NAME] [--imports PKG] [--limit N] [--json]");
        } else {
            if (pos_n == 2) die("too many positional arguments for search");
            pos[pos_n++] = argv[i];
        }
    }
    const char *query = NULL;
    const char *target = ".";
    if (callers || imports) {
        if (pos_n == 1) {
            if (path_exists(pos[0])) target = pos[0];
            else query = pos[0];
        } else if (pos_n == 2) {
            query = pos[0];
            target = pos[1];
        }
    } else {
        if (pos_n == 0) die("usage: instar search <QUERY> [TARGET] [--kind K] [--callers NAME] [--imports PKG] [--limit N] [--json]");
        query = pos[0];
        if (pos_n == 2) target = pos[1];
    }

    struct Idx idx;
    idx_refresh(&idx, root, target);

    struct Hit *hits = NULL;
    size_t hit_n = 0, hit_cap = 0;
#define PUSH_HIT(h) do { \
    if (hit_n == hit_cap) { \
        hit_cap = hit_cap ? hit_cap * 2 : 32; \
        hits = xrealloc(hits, hit_cap, sizeof *hits); \
    } \
    hits[hit_n++] = (h); \
} while (0)

    if (callers) {
        for (size_t i = 0; i < idx.file_n; i++) {
            const struct IdxFile *f = &idx.files[i];
            for (size_t j = 0; j < f->call_n; j++) {
                const struct IdxCall *c = &f->calls[j];
                if (!callee_matches(c->callee, callers)) continue;
                if (query && !contains_ci(c->enclosing, query) && !contains_ci(f->rel_path, query))
                    continue;
                int score = !strcmp(c->callee, callers) ? 200 : 150;
                struct Hit h = {
                    .score = score, .match_type = "call", .file = f->rel_path,
                    .line = c->line, .end_line = c->line, .kind = "call",
                    .is_pub = false, .name = c->callee, .sig = c->callee, .extra = c->enclosing
                };
                PUSH_HIT(h);
            }
        }
    } else if (imports) {
        for (size_t i = 0; i < idx.file_n; i++) {
            const struct IdxFile *f = &idx.files[i];
            for (size_t j = 0; j < f->import_n; j++) {
                const struct IdxImport *im = &f->imports[j];
                if (!import_matches(im->target, imports)) continue;
                if (query && !contains_ci(f->rel_path, query) && !contains_ci(im->target, query))
                    continue;
                int score = !strcmp(im->target, imports) ? 200 : 150;
                struct Hit h = {
                    .score = score, .match_type = "import", .file = f->rel_path,
                    .line = im->line, .end_line = im->line, .kind = "import",
                    .is_pub = false, .name = im->target, .sig = im->target, .extra = ""
                };
                PUSH_HIT(h);
            }
        }
    } else {
        for (size_t i = 0; i < idx.file_n; i++) {
            const struct IdxFile *f = &idx.files[i];
            for (size_t j = 0; j < f->sym_n; j++) {
                const struct IdxSym *s = &f->syms[j];
                if (kind && strcmp(s->kind, kind) != 0) continue;
                const char *sh = sym_short_name(s->name);
                int score = 0;
                const char *mt = NULL;
                if (equals_ci(s->name, query) || equals_ci(sh, query)) {
                    score = 400 + (strcmp(s->name, query) == 0 || strcmp(sh, query) == 0 ? 10 : 0);
                    mt = "exact";
                } else if (starts_ci(s->name, query) || starts_ci(sh, query)) {
                    score = 300 + (has_prefix(s->name, query) || has_prefix(sh, query) ? 10 : 0);
                    mt = "prefix";
                } else if (contains_ci(s->name, query)) {
                    score = 200;
                    mt = "substr";
                } else if (contains_ci(s->sig, query)) {
                    score = 120;
                    mt = "sig";
                } else if (s->doc[0] && contains_ci(s->doc, query)) {
                    score = 80;
                    mt = "doc";
                }
                if (score > 0) {
                    if (s->is_pub) score += 20;
                    struct Hit h = {
                        .score = score, .match_type = mt, .file = f->rel_path,
                        .line = s->line, .end_line = s->end_line, .kind = s->kind,
                        .is_pub = s->is_pub, .name = s->name, .sig = s->sig, .extra = ""
                    };
                    PUSH_HIT(h);
                }
            }
            if (!kind || !strcmp(kind, "route")) {
                for (size_t j = 0; j < f->route_n; j++) {
                    const struct IdxRoute *rt = &f->routes[j];
                    if (contains_ci(rt->label, query)) {
                        struct Hit h = {
                            .score = 60, .match_type = "route", .file = f->rel_path,
                            .line = rt->line, .end_line = rt->line, .kind = "route",
                            .is_pub = false, .name = rt->label, .sig = rt->label, .extra = ""
                        };
                        PUSH_HIT(h);
                    }
                }
            }
        }
    }
#undef PUSH_HIT

    if (hit_n > 1) qsort(hits, hit_n, sizeof *hits, cmp_hit);
    size_t shown = (limit > 0 && (size_t)limit < hit_n) ? (size_t)limit : hit_n;

    if (as_json) {
        fputs("{\"query\":", stdout);
        lm_quote_json(stdout, query ? query : "");
        printf(",\"total\":%zu,\"shown\":%zu,\"results\":[", hit_n, shown);
        for (size_t i = 0; i < shown; i++) {
            const struct Hit *h = &hits[i];
            if (i) fputc(',', stdout);
            fputs("{\"file\":", stdout);
            lm_quote_json(stdout, h->file);
            printf(",\"line\":%d,\"end_line\":%d,\"kind\":", h->line, h->end_line);
            lm_quote_json(stdout, h->kind);
            printf(",\"pub\":%s,\"name\":", h->is_pub ? "true" : "false");
            lm_quote_json(stdout, h->name);
            fputs(",\"sig\":", stdout);
            lm_quote_json(stdout, h->sig);
            fputs(",\"match\":", stdout);
            lm_quote_json(stdout, h->match_type);
            printf(",\"score\":%d", h->score);
            if (h->extra && *h->extra) {
                fputs(",\"in\":", stdout);
                lm_quote_json(stdout, h->extra);
            }
            fputc('}', stdout);
        }
        puts("]}");
    } else {
        for (size_t i = 0; i < shown; i++) {
            const struct Hit *h = &hits[i];
            if (!strcmp(h->kind, "call"))
                printf("%s:%d call %s (in %s)\n", h->file, h->line, h->name, h->extra);
            else if (!strcmp(h->kind, "import"))
                printf("%s:%d import %s\n", h->file, h->line, h->name);
            else if (!strcmp(h->kind, "route"))
                printf("%s:%d route %s\n", h->file, h->line, h->name);
            else
                printf("%s:%d %s\n", h->file, h->line, h->sig);
        }
        if (shown < hit_n)
            printf("... (+%zu more; raise --limit or narrow with --kind)\n", hit_n - shown);
    }
    free(hits);
    idx_free(&idx);
    return 0;
}

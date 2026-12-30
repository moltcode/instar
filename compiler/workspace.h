// A package has exactly one directory. Only source reached by imports is read.
#ifndef INSTAR_WORKSPACE_H
#define INSTAR_WORKSPACE_H
#include <ctype.h>

typedef struct {
    char *name;
    bool active;
} Module;
static Module *modules;
static int modules_n, modules_capacity;

static int add_module(const char *name) {
    modules = discovery_grow(modules, modules_n, &modules_capacity, sizeof *modules);
    char *copy = strdup(name);
    if (!copy) ioerr("module name");
    modules[modules_n] = (Module){.name = copy};
    return modules_n++;
}

static void reset_modules(void) {
    for (int i = 0; i < modules_n; i++) free(modules[i].name);
    modules_n = 0;
}
static char workspace[PATH_MAX], manifest_root[PATH_MAX], shared_manifest[PATH_MAX];
static bool package_mode, has_tests;

static const char *leaf(const char *path) {
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}
static void parent(char *dir) {
    char *slash = strrchr(dir, '/');
    if (slash) slash[slash == dir] = 0;
}
static bool directory(const char *p) {
    struct stat st;
    return !stat(p, &st) && S_ISDIR(st.st_mode);
}
static void workspace_of(const char *input) {
    if (!source_path_real(input, workspace)) ioerr(input);
    if (!directory(workspace)) parent(workspace);
    if (!strcmp(leaf(workspace), "src") || !strcmp(leaf(workspace), "tests")) parent(workspace);
    instar_manifest_root(workspace, manifest_root);
    shared_manifest[0] = 0;
    char ancestor[PATH_MAX];
    strcpy(ancestor, workspace);
    package_mode = false;
    while (strcmp(ancestor, "/")) {
        if (!strcmp(leaf(ancestor), "apps") || !strcmp(leaf(ancestor), "packages")) {
            parent(ancestor);
            strcpy(workspace, ancestor);
            instar_manifest_root(workspace, shared_manifest);
            package_mode = true;
            break;
        }
        parent(ancestor);
    }
}
static _Noreturn void import_error(const char *file, int line, const char *msg, const char *module) {
    char detail[512];
    snprintf(detail, sizeof detail, "%s %s", msg, module);
    lm_diagnostic(file, lm_json, "L200", detail, line, 1, 0, 0);
    exit(1);
}
static bool part_name(const char *name) {
    return (islower((unsigned char)name[0]) || name[0] == '_') && strlen(name) < NAME_CAP &&
           strspn(name, "abcdefghijklmnopqrstuvwxyz_0123456789") == strlen(name);
}

static bool qualified_query(const char *query, const char *prefix) {
    size_t n = strlen(prefix);
    return !strncmp(query, prefix, n) && !strncmp(query + n, "::", 2);
}

// API and find also accept paths, without following imports. Recover the
// package prefix from the workspace layout.
static void module_from_path(const char *input, char *key, const char *query) {
    char full[PATH_MAX], lib[PATH_MAX];
    key[0] = 0;
    if (!source_path_real(input, full)) ioerr(input);
    path(lib, root, "stdlib");
    const char *file = leaf(full);
    size_t lib_len = strlen(lib);
    if (!strncmp(full, lib, lib_len) && full[lib_len] == '/' &&
        file == full + lib_len + 1 && ends(file, ".ins")) {
        size_t n = strlen(file) - 4;
        if (n < NAME_CAP) snprintf(key, MODULE_CAP, "std::%.*s", (int)n, file);
        return;
    }
    char stem[NAME_CAP] = "";
    if (!directory(full)) {
        if (*query && ends(file, ".ins") && strlen(file) - 4 < sizeof stem)
            memcpy(stem, file, strlen(file) - 4);
        parent(full);
    }
    char pkg[PATH_MAX];
    strcpy(pkg, full);
    while (strcmp(pkg, "/")) {
        char base[PATH_MAX];
        strcpy(base, pkg);
        parent(base);
        if (!strcmp(leaf(base), "apps") || !strcmp(leaf(base), "packages")) {
            const char *name = leaf(pkg);
            if (!part_name(name)) return;
            const char *sub = full + strlen(pkg);
            if (!strncmp(sub, "/src/", 5)) sub += 4;
            if (*sub && part_name(sub + 1) && strcmp(sub, "/src") && strcmp(sub, "/tests"))
                snprintf(key, MODULE_CAP, "%.*s::%.*s", NAME_CAP - 1, name, NAME_CAP - 1, sub + 1);
            else {
                strcpy(key, name);
                if (part_name(stem) && (!*sub || !strcmp(sub, "/src"))) {
                    char candidate[MODULE_CAP];
                    snprintf(candidate, sizeof candidate, "%.*s::%.*s", NAME_CAP - 1, name, NAME_CAP - 1, stem);
                    if (qualified_query(query, candidate) || qualified_query(query, stem))
                        strcpy(key, candidate);
                }
            }
            return;
        }
        parent(pkg);
    }
}
static bool package_path(char *dest, const char *base, const char *name) {
    const char *folders[] = {"", "apps", "packages"};
    bool got = false;
    for (int i = 0; i < 3; i++) {
        char dir[PATH_MAX], candidate[PATH_MAX];
        if (i) path(dir, base, folders[i]);
        else strcpy(dir, base);
        path(candidate, dir, name);
        if (!directory(candidate)) continue;
        if (got) import_error(base, 1, "multiple directories for package", name);
        strcpy(dest, candidate);
        got = true;
    }
    return got;
}

static void source_path(char *dst, const char *name, const char *sub, const char *file, int line,
                        char *package) {
    char base[PATH_MAX], dir[PATH_MAX];
    if (!part_name(name) || (*sub && !part_name(sub)))
        import_error(file, line, "invalid import", name);
    if (!strcmp(name, "std")) {
        if (!*sub || !strcmp(sub, "prelude")) import_error(file, line, "invalid std import", sub);
        path(dir, root, "stdlib");
    } else {
        if (!package_path(base, workspace, name)) {
            // Flat sibling packages also work when called from inside a package.
            char up[PATH_MAX];
            strcpy(up, workspace);
            parent(up);
            bool resolved = instar_manifest_dependency(manifest_root, name, base);
            if (!resolved && strcmp(shared_manifest, manifest_root))
                resolved = instar_manifest_dependency(shared_manifest, name, base);
            if (!resolved) {
                if (package_mode || !package_path(base, up, name))
                    import_error(file, line, "missing package", name);
                strcpy(workspace, up);
            }
        }
        package_mode = true;
        if (package) strcpy(package, base);
        path(dir, base, "src");
        if (!directory(dir)) strcpy(dir, base);
        if (!*sub) {
            strcpy(dst, dir);
            return;
        }
    }
    char leafname[NAME_CAP + 6];
    snprintf(leafname, sizeof leafname, "%s.ins", sub);
    path(dst, dir, leafname);
    struct stat st;
    if ((!stat(dst, &st) && S_ISREG(st.st_mode)) || instar_lsp_document(dst)) return;
    path(dst, dir, sub);
    if (strcmp(name, "std") && directory(dst)) return;
    import_error(file, line, "missing module", sub);
}

// Only recognize imports at declaration boundaries. The Instar parser still
// checks their complete syntax. Skip quoted text and comments without lexing a
// second copy of the program into memory.
// `indent` becomes the column of a byte that is the first one on its line. Set it to -1 after use.
static int next_byte(FILE *in, int *line, int *indent) {
    int c;
    for (;;) {
        c = getc_unlocked(in);
        if (c == '/') {
            int d = getc_unlocked(in);
            if (d == '/') {
                while ((c = getc_unlocked(in)) != EOF && c != '\n') {}
            } else if (d != EOF) ungetc(d, in);
        }
        if (c == '\n') (*line)++;
        if (c == EOF || !isspace(c)) return c;
        if (c == '\n') *indent = 0;
        else if (*indent >= 0) ++*indent;
    }
}
// An import ends at ';' or, in indented source, at the end of its line.
static int import_end(FILE *in, int *line, int *indent) {
    int c;
    do c = getc_unlocked(in); while (c == ' ' || c == '\t' || c == '\r');
    if (c == '/') {
        int d = getc_unlocked(in);
        if (d == '/') {
            while ((c = getc_unlocked(in)) != EOF && c != '\n') {}
        } else if (d != EOF) ungetc(d, in);
    }
    if (c == '\n') {
        (*line)++;
        *indent = 0;
        return ';';
    }
    return c == EOF ? ';' : c;
}
static bool read_word(FILE *in, int c, char *word) {
    int n = 0;
    while (isalnum(c) || c == '_') {
        if (n < NAME_CAP - 1) word[n] = (char)c;
        n++;
        c = getc_unlocked(in);
    }
    if (c != EOF) ungetc(c, in);
    word[n < NAME_CAP ? n : 0] = 0;
    return n && n < NAME_CAP;
}

// A root command can traverse a shared edge once per app. Keep only the
// distinct outgoing edges a module actually has.
typedef struct {
    char name[MODULE_CAP];
    int *edges;
    int count, capacity;
} Vertex;
static Vertex *vertices;
static int vertex_count, vertex_capacity;

static int vertex(const char *name) {
    for (int i = 0; i < vertex_count; i++)
        if (!strcmp(vertices[i].name, name)) return i;
    vertices = discovery_grow(vertices, vertex_count, &vertex_capacity, sizeof *vertices);
    vertices[vertex_count] = (Vertex){0};
    strcpy(vertices[vertex_count].name, name);
    return vertex_count++;
}
static void edge(int owner, const char *key) {
    if (strcmp(lm_mode, "deps")) return;
    int from = vertex(modules[owner].name);
    int to = vertex(key);
    Vertex *v = &vertices[from];
    for (int i = 0; i < v->count; i++)
        if (v->edges[i] == to) return;
    v->edges = discovery_grow(v->edges, v->count, &v->capacity, sizeof *v->edges);
    v->edges[v->count++] = to;
    printf("%s -> %s\n", v->name, key);
}
static bool collect_native(void) {
    return !strcmp(lm_mode, "run") || !strcmp(lm_mode, "test") || !strcmp(lm_mode, "build");
}

typedef struct {
    const char *file;
    int line;
    char name[NAME_CAP], sub[NAME_CAP];
} Import;
typedef struct {
    Import *imports;
    char *package;
    int id, count, capacity, cursor;
} ModuleWalk;

static void read_imports(ModuleWalk *walk, int begin, int end) {
    modules[walk->id].active = true;
    for (int i = begin; i < end; i++) {
        const char *file = files[i].file;
        FILE *in = source_input(file);
        if (!in) ioerr(file);
        int line = 1, nested = 0, prev = ';', indent = 0, margin = 0, c;
        bool body = false;
        while ((c = next_byte(in, &line, &indent)) != EOF) {
            // An indented body has no braces, so nesting alone can't tell a declaration from
            // a statement or field inside one. The body starts when a declaration goes on in a
            // deeper line than it began, and lasts until a line is back at that column.
            bool ended = prev == ';' || prev == '}', back = indent >= 0 && indent <= margin;
            if (!nested && indent >= 0) body = !back && (body || !ended);
            bool declares = !nested && !body && (back || ended);
            if (declares && indent >= 0) margin = indent;
            indent = -1;
            prev = c;
            bool raw = false;
            if (c == 'r') {
                int next = getc_unlocked(in);
                raw = next == '"';
                if (!raw && next != EOF) ungetc(next, in);
            }
            if (c == '"' || raw) {
                while ((c = getc_unlocked(in)) != EOF && c != '"') {
                    if (!raw && c == '\\') c = getc_unlocked(in);
                    if (c == '\n') line++;
                }
            } else if (c == '{' || c == '(' || c == '[') nested++;
            else if (c == '}' || c == ')' || c == ']') nested--;
            else if (isalpha(c) || c == '_') {
                char word[NAME_CAP], name[NAME_CAP], sub[NAME_CAP] = "";
                if (!read_word(in, c, word) || !declares) continue;
                if (!walk->id && !strcmp(word, "test")) {
                    // Match the compiled suite's substring filter even for
                    // test names longer than a package identifier.
                    static char test_name[65537];
                    size_t used = 0;
                    c = next_byte(in, &line, &indent);
                    while (isalnum(c) || c == '_') {
                        if (used < sizeof test_name - 1) test_name[used++] = (char)c;
                        c = getc_unlocked(in);
                    }
                    test_name[used] = 0;
                    if (c != EOF) ungetc(c, in);
                    if (strstr(test_name, lm_query)) has_tests = true;
                }
                if (strcmp(word, "import")) continue;
                int at = line;
                if (!read_word(in, next_byte(in, &line, &indent), name))
                    import_error(file, at, "invalid package", "");
                c = import_end(in, &line, &indent);
                if (c == ':' && getc_unlocked(in) == ':') {
                    if (!read_word(in, next_byte(in, &line, &indent), sub))
                        import_error(file, at, "invalid module in", name);
                    c = import_end(in, &line, &indent);
                }
                if (c != ';') import_error(file, at, "expected a line break after import", name);
                prev = ';';
                walk->imports = discovery_grow(walk->imports, walk->count, &walk->capacity,
                                               sizeof *walk->imports);
                Import *next = &walk->imports[walk->count++];
                *next = (Import){.file = file, .line = at};
                strcpy(next->name, name);
                strcpy(next->sub, sub);
            }
        }
        if (ferror(in) || fclose(in)) ioerr(file);
    }
}
// Return a new traversal frame for an unvisited dependency.
static bool dependency(int owner, const Import *import, ModuleWalk *walk) {
    const char *file = import->file, *name = import->name, *sub = import->sub;
    int line = import->line;
    char key[MODULE_CAP];
    snprintf(key, sizeof key, "%s%s%s", name, *sub ? "::" : "", sub);
    for (int i = 0; i < modules_n; i++) {
        if (strcmp(key, modules[i].name)) continue;
        edge(owner, key);
        if (modules[i].active) import_error(file, line, "import cycle through", key);
        return false;
    }
    int id = add_module(key);
    edge(owner, key);
    *walk = (ModuleWalk){.id = id};
    char source[PATH_MAX], package[PATH_MAX] = "";
    source_path(source, name, sub, file, line, package);
    if (*package && collect_native()) {
        walk->package = strdup(package);
        if (!walk->package) ioerr(package);
    }
    int first = file_count;
    if (directory(source)) {
        if (!collect(source)) import_error(file, line, "empty package", key);
    } else {
        int i = add_file(source);
        // A package glob can already contain an explicitly imported submodule.
        // Give that file the more specific owner regardless of import order.
        bool same_package = !strcmp(files[i].module, name) ||
                            (!*files[i].module && !strcmp(modules[0].name, name));
        if (*sub && same_package) files[i].module = modules[id].name;
    }
    qsort(files + first, file_count - first, sizeof *files, by_name);
    for (int i = first; i < file_count; i++) files[i].module = modules[id].name;
    read_imports(walk, first, file_count);
    return true;
}

static void visit_modules(void) {
    int count = 1, capacity = 0;
    ModuleWalk *stack = discovery_grow(NULL, 0, &capacity, sizeof *stack);
    stack[0] = (ModuleWalk){0};
    read_imports(&stack[0], 0, file_count);
    while (count) {
        ModuleWalk *current = &stack[count - 1];
        if (current->cursor < current->count) {
            ModuleWalk child;
            if (dependency(current->id, &current->imports[current->cursor++], &child)) {
                stack = discovery_grow(stack, count, &capacity, sizeof *stack);
                stack[count++] = child;
            }
        } else {
            modules[current->id].active = false;
            if (current->package) instar_native_add(&native_packages, current->package);
            free(current->package);
            free(current->imports);
            count--;
        }
    }
    free(stack);
}
static void add_prelude_modules(void) {
    const char *const modules[] = {"std::option", "std::result"};
    char dir[PATH_MAX];
    path(dir, root, "stdlib");
    for (size_t i = 0; i < sizeof modules / sizeof *modules; i++) {
        char leafname[NAME_CAP + 6], file[PATH_MAX];
        snprintf(leafname, sizeof leafname, "%s.ins", modules[i] + strlen("std::"));
        path(file, dir, leafname);
        int at = add_file(file);
        files[at].module = modules[i];
    }
}
static void discover(const char *input) {
    workspace_of(input);
    char dir[PATH_MAX];
    if (!source_path_real(input, dir)) ioerr(input);
    if (directory(input)) {
        char src[PATH_MAX], tests[PATH_MAX];
        path(src, input, "src");
        path(tests, input, "tests");
        collect(src);
        if (!file_count) collect(input);
        if (!strcmp(lm_mode, "test") || !strcmp(lm_mode, "check")) collect(tests);
    } else {
        add_file(input);
        parent(dir);
    }
    if (!file_count) die("no .ins files in module");
    if (!strcmp(leaf(dir), "src") || !strcmp(leaf(dir), "tests")) parent(dir);
    qsort(files, file_count, sizeof *files, by_name);
    has_tests = false;
    char name[MODULE_CAP];
    snprintf(name, sizeof name, "%.*s", MODULE_CAP - 1, leaf(dir));
    add_module(name);
    if (strcmp(lm_mode, "tool") && strcmp(lm_mode, "api"))
        visit_modules();
    if (collect_native() || !strcmp(lm_mode, "check") || !strcmp(lm_mode, "emit"))
        add_prelude_modules();
    if (collect_native()) {
        instar_native_add(&native_packages, shared_manifest);
        instar_native_add(&native_packages, manifest_root);
    }
}
// A root command visits packages separately so that two apps can both own
// main(). Sort package paths before compiling to keep diagnostics reproducible.
static int cmp_path(const void *x, const void *y) {
    return strcmp(*(const char *const *)x, *(const char *const *)y);
}
static char **targets;
static int workspace_targets(const char *input, bool apps_only) {
    if (!directory(input)) return 0;
    int n = 0, capacity = 0;
    const char *roots[] = {"apps","packages"};
    for (int i = 0; i < (apps_only ? 1 : 2); i++) {
        char dir[PATH_MAX];
        path(dir, input, roots[i]);
        if (!directory(dir)) continue;
        DIR *d = opendir(dir);
        if (!d) ioerr(dir);
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char app[PATH_MAX], src[PATH_MAX];
            path(app, dir, e->d_name);
            if (!directory(app)) continue;
            path(src, app, "src");
            collect(src);
            if (!file_count) collect(app);
            if (!file_count) continue;
            cleanup();
            if (!part_name(e->d_name)) import_error(input, 1, "invalid package name", e->d_name);
            char resolved[PATH_MAX];
            package_path(resolved, input, e->d_name);
            targets = discovery_grow(targets, n, &capacity, sizeof *targets);
            targets[n] = strdup(app);
            if (!targets[n++]) ioerr(app);
        }
        closedir(d);
    }
    if (n) qsort(targets, n, sizeof *targets, cmp_path);
    return n;
}
static void free_targets(int n) {
    for (int i = 0; i < n; i++) free(targets[i]);
    free(targets);
    targets = NULL;
}
#endif

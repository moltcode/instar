// A package has exactly one directory. Only source reached by imports is read.
#ifndef INSTAR_WORKSPACE_H
#define INSTAR_WORKSPACE_H
#include <ctype.h>

typedef struct {
    char *name, *package;
    int first_import;
    bool active, visited;
} Module;
static Module *modules;
static int modules_n, modules_capacity;

static int add_module(const char *name) {
    modules = discovery_grow(modules, modules_n, &modules_capacity, sizeof *modules);
    char *copy = strdup(name);
    if (!copy) ioerr("module name");
    modules[modules_n] = (Module){.name = copy, .first_import = -1};
    return modules_n++;
}

static void reset_modules(void) {
    for (int i = 0; i < modules_n; i++) {
        free(modules[i].name);
        free(modules[i].package);
    }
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

static bool append_module(char *key, const char *part, size_t length) {
    char name[NAME_CAP];
    size_t used = strlen(key);
    if (length >= sizeof name || used + length + 2 >= MODULE_CAP) return false;
    memcpy(name, part, length);
    name[length] = 0;
    if (!part_name(name)) return false;
    if (used) strcat(key, "::");
    strcat(key, name);
    return true;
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
        strcpy(key, "std");
        append_module(key, file, strlen(file) - 4);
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
            if (!append_module(key, name, strlen(name))) return;
            const char *sub = full + strlen(pkg);
            if (!strncmp(sub, "/src/", 5)) sub += 4;
            if (!strcmp(sub, "/src") || !strcmp(sub, "/tests")) sub += strlen(sub);
            while (*sub) {
                const char *part = sub + 1;
                size_t length = strcspn(part, "/");
                if (!append_module(key, part, length)) return;
                sub = part + length;
            }
            if (part_name(stem)) {
                size_t used = strlen(key);
                if (append_module(key, stem, strlen(stem)) &&
                    !qualified_query(query, key) && !qualified_query(query, stem))
                    key[used] = 0;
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

static bool imported_package_path(char *base, const Module *owner, const char *name) {
    if (!owner->package) return false;
    if (!strcmp(owner->name, name) || qualified_query(owner->name, name)) {
        strcpy(base, owner->package);
        return true;
    }
    char manifest[PATH_MAX];
    return instar_manifest_root(owner->package, manifest) &&
           strcmp(manifest, manifest_root) && strcmp(manifest, shared_manifest) &&
           instar_manifest_dependency(manifest, name, base, true);
}

static void source_path(char *dst, const char *name, const char *sub, const char *file, int line,
                        const Module *owner, char *package) {
    char base[PATH_MAX], dir[PATH_MAX], relative[PATH_MAX];
    if (!part_name(name)) import_error(file, line, "invalid import", name);
    char *out = relative;
    for (const char *part = sub; *part;) {
        size_t length = strcspn(part, ":");
        char segment[NAME_CAP];
        if (length >= sizeof segment || (size_t)(out - relative) + length + 5 >= sizeof relative)
            import_error(file, line, "invalid import", sub);
        memcpy(segment, part, length);
        segment[length] = 0;
        if (!part_name(segment)) import_error(file, line, "invalid import", sub);
        memcpy(out, segment, length);
        out += length;
        part += length;
        if (*part) {
            if (part[1] != ':' || !part[2]) import_error(file, line, "invalid import", sub);
            *out++ = '/';
            part += 2;
        }
    }
    *out = 0;
    if (!strcmp(name, "std")) {
        if (!*sub || strchr(relative, '/') || !strcmp(sub, "prelude")) import_error(file, line, "invalid std import", sub);
        path(dir, root, "stdlib");
    } else {
        if (!imported_package_path(base, owner, name) && !package_path(base, workspace, name)) {
            // Flat sibling packages also work when called from inside a package.
            char up[PATH_MAX];
            strcpy(up, workspace);
            parent(up);
            bool resolved = instar_manifest_dependency(manifest_root, name, base, false);
            if (!resolved && strcmp(shared_manifest, manifest_root))
                resolved = instar_manifest_dependency(shared_manifest, name, base, false);
            if (!resolved) {
                if (package_mode || !package_path(base, up, name))
                    import_error(file, line, "missing package", name);
                strcpy(workspace, up);
            }
        }
        package_mode = true;
        if (package && !realpath(base, package)) ioerr(base);
        path(dir, base, "src");
        if (!directory(dir)) strcpy(dir, base);
        if (!*sub) {
            strcpy(dst, dir);
            return;
        }
    }
    strcpy(out, ".ins");
    path(dst, dir, relative);
    struct stat st;
    if ((!stat(dst, &st) && S_ISREG(st.st_mode)) || instar_lsp_document(dst)) return;
    *out = 0;
    path(dst, dir, relative);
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
    int origin, line, target, next;
    char name[NAME_CAP];
    char *sub;
} Import;
typedef struct {
    Import *imports;
    int count, capacity;
} ImportList;

static void read_imports(ImportList *list, int origin) {
    const char *file = files[origin].file;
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
            char word[NAME_CAP], name[NAME_CAP], sub[MODULE_CAP] = "";
            if (!read_word(in, c, word) || !declares) continue;
            if (!files[origin].owner && !strcmp(word, "test")) {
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
            while (c == ':' && getc_unlocked(in) == ':') {
                char part[NAME_CAP];
                if (!read_word(in, next_byte(in, &line, &indent), part) ||
                    !append_module(sub, part, strlen(part)))
                    import_error(file, at, "invalid module in", name);
                c = import_end(in, &line, &indent);
            }
            if (c != ';') import_error(file, at, "expected a line break after import", name);
            prev = ';';
            list->imports = discovery_grow(list->imports, list->count, &list->capacity,
                                           sizeof *list->imports);
            Import *next = &list->imports[list->count++];
            *next = (Import){.origin = origin, .line = at};
            strcpy(next->name, name);
            next->sub = strdup(sub);
            if (!next->sub) ioerr("module import");
        }
    }
    if (ferror(in) || fclose(in)) ioerr(file);
}
static void own_source(int origin, int owner) {
    files[origin].owner = owner;
    files[origin].module = modules[owner].name;
}

static int dependency(const Import *import) {
    const char *file = files[import->origin].file, *name = import->name, *sub = import->sub;
    int line = import->line;
    char key[MODULE_CAP];
    if (snprintf(key, sizeof key, "%s%s%s", name, *sub ? "::" : "", sub) >= (int)sizeof key)
        import_error(file, line, "module path too long for", name);
    if (!strcmp(key, modules[0].name)) return 0;
    char source[PATH_MAX], package[PATH_MAX] = "";
    source_path(source, name, sub, file, line, &modules[files[import->origin].owner], package);
    for (int i = 1; i < modules_n; i++) {
        const Module *loaded = &modules[i];
        if (loaded->package && (!strcmp(name, loaded->name) || qualified_query(loaded->name, name)) &&
            strcmp(package, loaded->package))
            import_error(file, line, "conflicting directories for package", name);
        if (!strcmp(key, loaded->name)) return i;
    }
    int id = add_module(key);
    if (*package) {
        modules[id].package = strdup(package);
        if (!modules[id].package) ioerr(package);
    }
    int first = file_count;
    if (directory(source)) {
        if (!collect(source)) import_error(file, line, "empty package", key);
    } else {
        int origin = add_file(source);
        // An explicitly imported file can also have been found in a parent
        // module's glob. Its imports belong to the most specific owner.
        const char *prior = modules[files[origin].owner].name;
        if (*sub && qualified_query(key, prior)) own_source(origin, id);
    }
    qsort(files + first, file_count - first, sizeof *files, by_name);
    for (int i = first; i < file_count; i++) own_source(i, id);
    return id;
}

typedef struct { int module, cursor; } ModuleWalk;

static void walk_import_graph(const ImportList *list) {
    int count = 0, capacity = 0;
    ModuleWalk *stack = NULL;
    for (int root = 0; root < modules_n; root++) {
        if (modules[root].visited) continue;
        stack = discovery_grow(stack, count, &capacity, sizeof *stack);
        stack[count++] = (ModuleWalk){root, modules[root].first_import};
        modules[root].active = true;
        while (count) {
            ModuleWalk *current = &stack[count - 1];
            Module *owner = &modules[current->module];
            if (current->cursor < 0) {
                owner->visited = true;
                owner->active = false;
                if (owner->package && collect_native()) instar_native_add(&native_packages, owner->package);
                count--;
                continue;
            }
            const Import *import = &list->imports[current->cursor];
            current->cursor = import->next;
            Module *target = &modules[import->target];
            edge(current->module, target->name);
            if (target->active)
                import_error(files[import->origin].file, import->line, "import cycle through", target->name);
            if (target->visited) continue;
            target->active = true;
            stack = discovery_grow(stack, count, &capacity, sizeof *stack);
            stack[count++] = (ModuleWalk){import->target, target->first_import};
        }
    }
    free(stack);
}

static void visit_modules(void) {
    ImportList list = {0};
    for (int i = 0; i < file_count; i++) {
        int first = list.count;
        read_imports(&list, i);
        for (int j = first; j < list.count; j++) list.imports[j].target = dependency(&list.imports[j]);
    }
    // Discovery can assign a file to a deeper module after reading it.
    // Derive graph edges from the final origins before traversing for cycles.
    for (int i = list.count - 1; i >= 0; i--) {
        Import *import = &list.imports[i];
        Module *owner = &modules[files[import->origin].owner];
        import->next = owner->first_import;
        owner->first_import = i;
        free(import->sub);
    }
    walk_import_graph(&list);
    free(list.imports);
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
        if (!strcmp(lm_mode, "test") || !strcmp(lm_mode, "check") || !strcmp(lm_mode, "query")) collect(tests);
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
    if (collect_native() || !strcmp(lm_mode, "check") || !strcmp(lm_mode, "emit") || !strcmp(lm_mode, "query"))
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

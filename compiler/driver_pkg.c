// Opt-in, root-scoped package dependencies. Builds only consult the lock and
// local cache. Sync is the only command that runs Git or changes the lock.
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "driver_internal.h"
#include "driver_pkg.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum { MAX_DEPS = 512, DEP_NAME = 65 };
struct Dependency {
    char name[DEP_NAME];
    char *path, *git, *rev, *ref;
};
struct Manifest {
    struct Dependency *deps;
    size_t count;
    struct NativePackage native;
};

static void free_native(struct NativePackage *native) {
    for (int section = 0; section < NATIVE_SECTIONS; section++) {
        for (int field = 0; field < NATIVE_FIELDS; field++) {
            struct NativeList *list = &native->fields[section][field];
            for (size_t i = 0; i < list->count; i++) free(list->items[i]);
            free(list->items);
        }
    }
    free(native->root);
}

void instar_native_free(struct NativePackage **packages) {
    while (*packages) {
        struct NativePackage *node = *packages;
        *packages = node->next;
        free_native(node);
        free(node);
    }
}

static void free_manifest(struct Manifest manifest) {
    for (size_t i = 0; i < manifest.count; i++) {
        struct Dependency dep = manifest.deps[i];
        free(dep.path);
        free(dep.git);
        free(dep.rev);
        free(dep.ref);
    }
    free(manifest.deps);
    free_native(&manifest.native);
}

static bool is_directory(const char *file) {
    struct stat st;
    return !stat(file, &st) && S_ISDIR(st.st_mode);
}

bool instar_manifest_root(const char *directory, char *root) {
    strcpy(root, directory);
    for (;;) {
        char file[PATH_MAX];
        struct stat st;
        path(file, root, "instar.toml");
        if (!stat(file, &st)) return true;
        if (errno != ENOENT && errno != ENOTDIR) ioerr(file);
        if (!strcmp(root, "/")) break;
        char *slash = strrchr(root, '/');
        slash[slash == root] = 0;
    }
    root[0] = 0;
    return false;
}

static _Noreturn void bad_manifest(const char *file, size_t line, const char *message) {
    fprintf(stderr, "%s:%zu: %s\n", file, line, message);
    exit(1);
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = 0;
    return s;
}

// Ignore comments outside quoted strings. The manifest accepts single-line
// basic and literal strings and inline tables for dependencies.
static void strip_comment(char *s) {
    char quote = 0;
    for (; *s; s++) {
        if (quote == '"' && *s == '\\' && s[1]) s++;
        else if (*s == quote) quote = 0;
        else if (!quote && (*s == '"' || *s == '\'')) quote = *s;
        else if (!quote && *s == '#') { *s = 0; return; }
    }
}

static char *string_value(char **cursor) {
    char *p = trim(*cursor);
    char quote = *p++;
    if (quote != '"' && quote != '\'') return NULL;
    char *value = p, *out = p;
    while (*p && *p != quote) {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && quote == '"') {
            c = (unsigned char)*p++;
            if (c != '\\' && c != '"') return NULL;
        }
        if (c < 32 || c == 127) return NULL;
        *out++ = (char)c;
    }
    if (!*p || out == value) return NULL;
    *out = 0;
    *cursor = trim(p + 1);
    char *result = strdup(value);
    if (!result) ioerr("strdup");
    return result;
}

bool instar_native_name(const char *name) {
    return *name && strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") &&
           strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.+-") == strlen(name);
}

static bool native_relative(const char *value) {
    if (*value == '/' || strchr(value, '\\')) return false;
    for (const char *p = value; p;) {
        const char *slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        if (!n || (n == 2 && !strncmp(p, "..", n))) return false;
        p = slash ? slash + 1 : NULL;
    }
    return true;
}

static char *native_path(const char *root, const char *value, bool source,
                         const char *file, size_t line) {
    char candidate[PATH_MAX], resolved[PATH_MAX];
    if (!native_relative(value)) bad_manifest(file, line, "expected a package-relative native path without ..");
    path(candidate, root, value);
    struct stat st;
    if (!realpath(candidate, resolved) || stat(resolved, &st))
        bad_manifest(file, line, "native path does not exist");
    size_t n = strlen(root);
    if (strcmp(root, "/") && (strncmp(root, resolved, n) || (resolved[n] && resolved[n] != '/')))
        bad_manifest(file, line, "native path escapes the package");
    if (source && (!S_ISREG(st.st_mode) || (!ends(value, ".c") && !ends(value, ".m")) ||
                   (ends(value, ".c") != ends(resolved, ".c")) ||
                   (ends(value, ".m") != ends(resolved, ".m"))))
        bad_manifest(file, line, "native source must be a .c or .m file");
    if (!source && !S_ISDIR(st.st_mode)) bad_manifest(file, line, "native include path must be a directory");
    char *full = strdup(resolved);
    if (!full) ioerr("strdup");
    return full;
}

static char *manifest_line(FILE *in, const char *file, char **line, size_t *cap, size_t *number) {
    ssize_t length = getline(line, cap, in);
    if (length < 0) return NULL;
    (*number)++;
    if (length > PATH_MAX * 4 || memchr(*line, 0, (size_t)length))
        bad_manifest(file, *number, "invalid manifest line");
    strip_comment(*line);
    return trim(*line);
}

static char *array_token(FILE *in, const char *file, char *cursor,
                         char **line, size_t *cap, size_t *number) {
    while (!*cursor) {
        cursor = manifest_line(in, file, line, cap, number);
        if (!cursor) bad_manifest(file, *number, "unterminated native array");
    }
    return cursor;
}

static void native_array(struct NativeList *list, enum NativeField field, int section,
                         const char *root, const char *file, char *cursor, FILE *in,
                         char **line, size_t *cap, size_t *number) {
    if (*cursor != '[') bad_manifest(file, *number, "expected a native array of strings");
    // A non-NULL array also records an explicitly empty field.
    list->items = malloc(128 * sizeof *list->items);
    if (!list->items) ioerr("malloc");
    cursor = array_token(in, file, trim(cursor + 1), line, cap, number);
    while (*cursor != ']') {
        char *text = string_value(&cursor);
        if (!text || list->count == 128) bad_manifest(file, *number, "invalid native array item or more than 128 entries");
        if (field == NATIVE_SOURCES || field == NATIVE_INCLUDES) {
            char *resolved = native_path(root, text, field == NATIVE_SOURCES, file, *number);
            if (section == NATIVE_LINUX && field == NATIVE_SOURCES && ends(resolved, ".m"))
                bad_manifest(file, *number, "Objective-C sources require Darwin");
            free(text);
            text = resolved;
        } else if (!instar_native_name(text)) bad_manifest(file, *number, "invalid native library, framework or pkg-config name");
        list->items[list->count++] = text;
        cursor = array_token(in, file, cursor, line, cap, number);
        if (*cursor == ']') break;
        if (*cursor != ',') bad_manifest(file, *number, "expected a comma in native array");
        cursor = array_token(in, file, trim(cursor + 1), line, cap, number);
    }
    if (*trim(cursor + 1)) bad_manifest(file, *number, "unexpected text after native array");
}

static bool sha(const char *s) {
    size_t n = strlen(s);
    return (n == 40 || n == 64) && strspn(s, "0123456789abcdef") == n;
}

static bool dependency_name(const char *s) {
    size_t n = strlen(s);
    return n && n < DEP_NAME && (*s == '_' || (*s >= 'a' && *s <= 'z')) &&
           strspn(s, "abcdefghijklmnopqrstuvwxyz_0123456789") == n && strcmp(s, "std");
}

static struct Dependency *find(struct Manifest manifest, const char *name) {
    for (size_t i = 0; i < manifest.count; i++)
        if (!strcmp(manifest.deps[i].name, name)) return &manifest.deps[i];
    return NULL;
}

static bool dependency_value(struct Dependency *dep, char *s, bool locked) {
    if (*s++ != '{') return false;
    for (;;) {
        char *equals = strchr(s, '=');
        if (!equals) return false;
        *equals = 0;
        char *key = trim(s);
        char **field = NULL;
        if (!strcmp(key, "path")) field = &dep->path;
        else if (!strcmp(key, "git")) field = &dep->git;
        else if (!strcmp(key, "rev")) field = &dep->rev;
        else if (locked && !strcmp(key, "ref")) field = &dep->ref;
        if (!field || *field) return false;
        s = equals + 1;
        *field = string_value(&s);
        if (!*field) return false;
        if (*s != ',') break;
        s++;
    }
    if (strcmp(s, "}")) return false;
    if (dep->path) return !dep->git && !dep->rev && !dep->ref;
    if (!dep->git || !dep->rev || dep->git[0] == '-' || dep->rev[0] == '-' ||
        strstr(dep->git, "::") || dep->rev[0] == '+' || strchr(dep->rev, ':')) return false;
    return !locked || (dep->ref && sha(dep->rev));
}

static int by_dependency(const void *left, const void *right) {
    const struct Dependency *a = left, *b = right;
    return strcmp(a->name, b->name);
}

static struct Manifest read_manifest(const char *root, bool locked) {
    char file[PATH_MAX];
    path(file, root, locked ? "instar.lock" : "instar.toml");
    FILE *in = fopen(file, "r");
    if (!in && locked && errno == ENOENT) return (struct Manifest){0};
    if (!in) ioerr(file);
    struct Manifest result = {.deps = calloc(MAX_DEPS, sizeof *result.deps)};
    if (!result.deps) ioerr("calloc");
    char *line = NULL;
    size_t capacity = 0, number = 0;
    enum { NONE, PACKAGE, DEPENDENCIES, NATIVE } section = NONE;
    bool package_seen = false, dependencies_seen = false, name_seen = false, version_seen = false;
    const char *native_tables[] = {"[native]", "[native.darwin]", "[native.linux]"};
    const char *native_keys[] = {"sources", "include_dirs", "libs", "frameworks", "pkg_config"};
    bool native_seen[NATIVE_SECTIONS] = {false};
    int native_section = 0;
    char *entry;
    while ((entry = manifest_line(in, file, &line, &capacity, &number))) {
        if (!*entry) continue;
        if (!locked && !package_seen && !strcmp(entry, "[package]")) {
            section = PACKAGE;
            package_seen = true;
            continue;
        }
        if (!dependencies_seen && !strcmp(entry, "[dependencies]")) {
            section = DEPENDENCIES;
            dependencies_seen = true;
            continue;
        }
        if (!locked && *entry == '[') {
            int i = 0;
            while (i < NATIVE_SECTIONS && strcmp(entry, native_tables[i])) i++;
            if (i == NATIVE_SECTIONS || native_seen[i])
                bad_manifest(file, number, "unknown or repeated manifest section");
            native_seen[i] = true;
            native_section = i;
            section = NATIVE;
            continue;
        }
        char *equals = strchr(entry, '=');
        if (!equals || section == NONE) bad_manifest(file, number, "expected a package or dependency entry");
        *equals = 0;
        char *key = trim(entry), *value = trim(equals + 1);
        if (section == PACKAGE) {
            bool *seen = !strcmp(key, "name") ? &name_seen : !strcmp(key, "version") ? &version_seen : NULL;
            char *text = string_value(&value);
            if (!seen || *seen || !text || *value)
                bad_manifest(file, number, "expected a unique package name or version string");
            *seen = true;
            free(text);
        } else if (section == NATIVE) {
            int i = 0;
            while (i < NATIVE_FIELDS && strcmp(key, native_keys[i])) i++;
            if (i == NATIVE_FIELDS || result.native.fields[native_section][i].items)
                bad_manifest(file, number, "unknown or repeated native field");
            if (native_section == NATIVE_LINUX && i == NATIVE_FRAMEWORKS)
                bad_manifest(file, number, "frameworks require Darwin");
            if (!result.native.root) {
                result.native.root = strdup(root);
                if (!result.native.root) ioerr("strdup");
            }
            native_array(&result.native.fields[native_section][i], i, native_section,
                         root, file, value, in, &line, &capacity, &number);
        } else {
            if (!dependency_name(key) || find(result, key) || result.count == MAX_DEPS)
                bad_manifest(file, number, "invalid or repeated dependency name");
            struct Dependency *dep = &result.deps[result.count++];
            strcpy(dep->name, key);
            if (!dependency_value(dep, value, locked))
                bad_manifest(file, number, "expected { path = \"...\" } or { git = \"...\", rev = \"...\" }");
        }
    }
    if (ferror(in) || fclose(in)) ioerr(file);
    free(line);
    qsort(result.deps, result.count, sizeof *result.deps, by_dependency);
    return result;
}

void instar_native_add(struct NativePackage **packages, const char *directory) {
    if (!*directory) return;
    char root[PATH_MAX], file[PATH_MAX];
    if (!realpath(directory, root)) ioerr(directory);
    for (struct NativePackage *p = *packages; p; p = p->next)
        if (!strcmp(p->root, root)) return;
    path(file, root, "instar.toml");
    if (access(file, F_OK)) {
        if (errno == ENOENT) return;
        ioerr(file);
    }
    struct Manifest manifest = read_manifest(root, false);
    if (manifest.native.root) {
        struct NativePackage *node = malloc(sizeof *node);
        if (!node) ioerr("malloc");
        *node = manifest.native;
        node->next = *packages;
        *packages = node;
        manifest.native = (struct NativePackage){0};
    }
    free_manifest(manifest);
}

static const char *pinned(const struct Dependency *dep, const struct Dependency *lock) {
    if (!lock || !lock->git || strcmp(dep->git, lock->git) || strcmp(dep->rev, lock->ref))
        return sha(dep->rev) ? dep->rev : NULL;
    return lock->rev;
}

static void local_path(char *out, const char *root, const char *value) {
    char candidate[PATH_MAX];
    if (*value == '/') {
        if (strlen(value) >= sizeof candidate) die("dependency path too long");
        strcpy(candidate, value);
    } else path(candidate, root, value);
    if (!realpath(candidate, out)) ioerr(candidate);
    if (!is_directory(out)) die("path dependency must be a directory");
}

static void dependency_path(char *out, const char *cache, const struct Dependency *dep, const char *rev) {
    char name[DEP_NAME + 65];
    if (dep->path) {
        // A lock continues to resolve its path links while another sync is
        // staging a different manifest. The real path is verified on lookup.
        uint64_t key = UINT64_C(14695981039346656037);
        for (const unsigned char *p = (const unsigned char *)dep->path; *p; p++)
            key = (key ^ *p) * UINT64_C(1099511628211);
        snprintf(name, sizeof name, "%s-local-%016" PRIx64, dep->name, key);
    } else {
        snprintf(name, sizeof name, "%s-%s", dep->name, rev ? rev : "unresolved");
    }
    path(out, cache, name);
}

static bool local_matches(const char *cached, const char *root, const struct Dependency *dep) {
    char expected[PATH_MAX], actual[PATH_MAX];
    local_path(expected, root, dep->path);
    return realpath(cached, actual) && !strcmp(expected, actual);
}

bool instar_manifest_dependency(const char *root, const char *name, char *result, bool transitive) {
    if (!*root) return false;
    struct Manifest manifest = read_manifest(root, false);
    struct Dependency *dep = find(manifest, name);
    if (!dep) {
        free_manifest(manifest);
        return false;
    }
    // A relative path is already pinned by the importing package's manifest.
    // This also works for checked-out dependencies without their own cache.
    if (transitive && dep->path) {
        local_path(result, root, dep->path);
        free_manifest(manifest);
        return true;
    }
    struct Manifest lock = read_manifest(root, true);
    struct Dependency *entry = find(lock, name);
    const char *rev = dep->git ? pinned(dep, entry) : NULL;
    char cache[PATH_MAX];
    path(cache, root, ".instar/deps");
    dependency_path(result, cache, dep, rev);
    bool ready = entry && (dep->git ? entry->git && rev && !strcmp(entry->rev, rev) &&
                                     !strcmp(entry->git, dep->git) && !strcmp(entry->ref, dep->rev) &&
                                     is_directory(result)
                                   : entry->path && !strcmp(entry->path, dep->path) &&
                                     local_matches(result, root, dep));
    if (!ready) {
        fprintf(stderr, "instar: dependency %s needs instar pkg sync\n", name);
        exit(1);
    }
    free_manifest(lock);
    free_manifest(manifest);
    return true;
}

static void make_directory(const char *dir) {
    if (mkdir(dir, 0700) && (errno != EEXIST || !is_directory(dir))) ioerr(dir);
}

static int git(const char *dir, char **command, FILE *output) {
    char *argv[20] = {"git", "-C", (char *)dir, "-c", "core.hooksPath=/dev/null",
                      "-c", "init.templateDir=", "-c", "protocol.ext.allow=never"};
    size_t n = 9;
    while (*command) argv[n++] = *command++;
    argv[n] = NULL;
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (!error) error = output ? posix_spawn_file_actions_adddup2(&actions, fileno(output), STDOUT_FILENO)
                              : posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
    pid_t pid;
    if (!error) error = posix_spawnp(&pid, "git", &actions, NULL, argv, environ);
    if (error) { errno = error; ioerr("git"); }
    posix_spawn_file_actions_destroy(&actions);
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) ioerr("git");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static bool git_head(const char *dir, char *revision, char *ref) {
    FILE *capture = tmpfile();
    if (!capture) ioerr("tmpfile");
    int status = git(dir, (char *[]){"rev-parse", "--verify", ref, NULL}, capture);
    rewind(capture);
    bool ok = !status && fgets(revision, 66, capture) && sha(trim(revision));
    fclose(capture);
    return ok;
}

static void remove_tree(const char *dir) {
    DIR *entries = opendir(dir);
    if (!entries) return;
    struct dirent *entry;
    while ((entry = readdir(entries))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char file[PATH_MAX];
        struct stat st;
        path(file, dir, entry->d_name);
        if (!lstat(file, &st) && S_ISDIR(st.st_mode)) remove_tree(file);
        else unlink(file);
    }
    closedir(entries);
    rmdir(dir);
}

static bool sync_git(const char *root, const char *cache, const struct Dependency *dep, const char *pin, char *commit) {
    char dest[PATH_MAX];
    if (pin) {
        dependency_path(dest, cache, dep, pin);
        if (is_directory(dest)) {
            return git_head(dest, commit, "HEAD^{commit}") && !strcmp(pin, commit);
        }
    }
    char stage[PATH_MAX];
    path(stage, cache, ".git.XXXXXX");
    if (!mkdtemp(stage)) ioerr(stage);
    char local[PATH_MAX];
    char *url = dep->git;
    if (!strncmp(url, "./", 2) || !strncmp(url, "../", 3)) {
        path(local, root, url);
        url = local;
    }
    char *ref = (char *)(pin ? pin : dep->rev);
    char *format = pin && strlen(pin) == 64 ? "--object-format=sha256" : NULL;
    bool ok = !git(stage, (char *[]){"init", "--quiet", format, NULL}, NULL) &&
              !git(stage, (char *[]){"fetch", "--quiet", "--depth=1", "--no-tags", "--", url, ref, NULL}, NULL) &&
              git_head(stage, commit, "FETCH_HEAD^{commit}") && (!pin || !strcmp(pin, commit));
    if (ok) {
        dependency_path(dest, cache, dep, commit);
        if (is_directory(dest)) {
            char existing[66];
            ok = git_head(dest, existing, "HEAD^{commit}") && !strcmp(existing, commit);
        } else {
            ok = !git(stage, (char *[]){"checkout", "--quiet", "--detach", commit, NULL}, NULL) &&
                 !rename(stage, dest);
        }
    }
    remove_tree(stage);
    return ok;
}

static bool sync_local(const char *root, const char *cache, const struct Dependency *dep) {
    char target[PATH_MAX], dest[PATH_MAX], stage[PATH_MAX], link[PATH_MAX];
    local_path(target, root, dep->path);
    dependency_path(dest, cache, dep, NULL);
    if (local_matches(dest, root, dep)) return true;
    path(stage, cache, ".path.XXXXXX");
    if (!mkdtemp(stage)) ioerr(stage);
    path(link, stage, "package");
    bool ok = !symlink(target, link) && !rename(link, dest);
    unlink(link);
    rmdir(stage);
    return ok;
}

static void quote(FILE *out, const char *text) {
    fputc('"', out);
    for (; *text; text++) {
        if (*text == '\\' || *text == '"') fputc('\\', out);
        fputc(*text, out);
    }
    fputc('"', out);
}

static bool sync_dependency(FILE *out, const char *root, const char *cache,
                            const struct Dependency *dep, struct Manifest lock) {
    fprintf(out, "%s = { ", dep->name);
    if (dep->path) {
        if (!sync_local(root, cache, dep)) return false;
        fputs("path = ", out);
        quote(out, dep->path);
    } else {
        const char *pin = pinned(dep, find(lock, dep->name));
        char commit[66];
        if (!sync_git(root, cache, dep, pin, commit)) return false;
        fputs("git = ", out);
        quote(out, dep->git);
        fputs(", ref = ", out);
        quote(out, dep->rev);
        fputs(", rev = ", out);
        quote(out, commit);
    }
    fputs(" }\n", out);
    return true;
}

int instar_driver_pkg(int argc, char **argv) {
    if (!argc || argc > 2 || strcmp(argv[0], "sync")) die("usage: instar pkg sync [DIRECTORY]");
    char cwd[PATH_MAX], root[PATH_MAX], state[PATH_MAX], cache[PATH_MAX];
    const char *input = argc == 2 ? argv[1] : ".";
    if (!realpath(input, cwd)) ioerr(input);
    if (!is_directory(cwd) || !instar_manifest_root(cwd, root)) die("no instar.toml found");
    path(state, root, ".instar");
    path(cache, state, "deps");
    make_directory(state);
    int guard = open(state, O_RDONLY | O_CLOEXEC);
    if (guard < 0 || flock(guard, LOCK_EX)) ioerr(state);
    make_directory(cache);
    struct Manifest manifest = read_manifest(root, false), lock = read_manifest(root, true);
    FILE *out = tmpfile();
    if (!out) ioerr("tmpfile");
    fputs("# Generated by instar pkg sync. Commit this file with instar.toml.\n[dependencies]\n", out);
    for (size_t i = 0; i < manifest.count; i++) {
        if (!sync_dependency(out, root, cache, &manifest.deps[i], lock)) {
            fprintf(stderr, "instar: could not sync dependency %s\n", manifest.deps[i].name);
            return 1;
        }
    }
    if (fflush(out) || fseek(out, 0, SEEK_SET)) ioerr("instar.lock");
    char stage[PATH_MAX], destination[PATH_MAX], bytes[8192];
    path(stage, root, ".instar-lock.XXXXXX");
    path(destination, root, "instar.lock");
    int fd = mkstemp(stage);
    if (fd < 0) ioerr(stage);
    FILE *file = fdopen(fd, "w");
    if (!file) ioerr(stage);
    size_t n;
    bool ok = true;
    while ((n = fread(bytes, 1, sizeof bytes, out)))
        if (fwrite(bytes, 1, n, file) != n) { ok = false; break; }
    if (fclose(file) || ferror(out) || !ok || rename(stage, destination)) {
        int saved = errno;
        unlink(stage);
        errno = saved;
        ioerr(destination);
    }
    fclose(out);
    free_manifest(manifest);
    free_manifest(lock);
    close(guard);
    return 0;
}

#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "value.h"
#include "diagnostic.h"
#include "driver_internal.h"
#include "driver_fmt.h"
#include "driver_pkg.h"
#include "driver_lsp.h"
#include "driver_map.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <setjmp.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
V L_compile(V *, V *);

static const char *which_kind = "";
void lm_found(const char *kind, const char *name, int line, int col) {
    if (*which_kind && strcmp(which_kind, kind))
        return;
    if (lm_json) {
        fputs("{\"file\":", stdout);
        lm_quote_json(stdout, lm_path);
        printf(",\"line\":%d,\"column\":%d,\"kind\":", line, col);
        lm_quote_json(stdout, kind);
        fputs(",\"name\":", stdout);
        lm_quote_json(stdout, name);
        puts("}");
    } else
        printf("%s:%d:%d: %s %s\n", lm_path, line, col, kind, name);
}

static char root[PATH_MAX], tmp[PATH_MAX], executable[PATH_MAX];
static bool release;
static int jobs;
static const char *target_spec = "";
static char link_inputs[16][PATH_MAX];
static int link_count;
static const char *output;
static char **program_args;
static int parse_jobs(const char *s) {
    if (!s || !*s || strspn(s, "0123456789") != strlen(s))
        die("--jobs expects a nonnegative integer");
    errno = 0;
    unsigned long val = strtoul(s, NULL, 10);
    if (errno || val > 64) die("--jobs must be between 0 and 64");
    return (int)val;
}
static void add_link_input(const char *file) {
    if (link_count == 16) die("at most 16 linked inputs");
    if (!ends(file, ".c") && !ends(file, ".o") && !ends(file, ".a"))
        die("--link expects a .c, .o or .a file");
    if (!realpath(file, link_inputs[link_count++])) ioerr(file);
}

static unsigned long diagnostic_count, max_errors = 32;
bool lm_collect_diagnostics;
static jmp_buf input_abort;
static bool fix_collect, check_cli;

static void compile_input(void) {
    if (!lm_collect_diagnostics) {
        L_compile(NULL, NULL);
        return;
    }
    if (setjmp(input_abort) == 0) L_compile(NULL, NULL);
}

static bool translate(const char *file, FILE *in, FILE *out) {
    lm_path = file;
    lm_input = in ? in : fopen(file, "rb");
    if (!lm_input)
        ioerr(file);
    lm_output = out;
    unsigned long before = diagnostic_count;
    compile_input();
    lm_cleanup();
    if (fclose(lm_input) || fflush(out))
        ioerr(file);
    return before == diagnostic_count;
}
#include "driver_source.inc"
#include "driver_program.inc"
#include "driver_js.inc"

static void walk(const char *file, int depth) {
    if (depth > 64)
        die("directory nesting exceeds 64");
    struct stat st;
    if (depth ? lstat(file, &st) : stat(file, &st))
        ioerr(file);
    if (S_ISREG(st.st_mode)) {
        if (depth == 0 || ends(file, ".ins")) {
            module_from_path(file, tool_module, lm_query);
            translate(file, NULL, stdout);
        }
        return;
    }
    if (!S_ISDIR(st.st_mode))
        return;
    DIR *dir = opendir(file);
    if (!dir)
        ioerr(file);
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "bin"))
            continue;
        char sub[PATH_MAX];
        path(sub, file, e->d_name);
        walk(sub, depth + 1);
    }
    closedir(dir);
}

static bool declares(const char *module, const char *name) {
    char file[PATH_MAX], line[1024];
    snprintf(line, sizeof line, "stdlib/%s.ins", module);
    path(file, root, line);
    FILE *in = fopen(file, "r");
    if (!in) return false;
    bool found = false;
    size_t n = strlen(name);
    while (!found && fgets(line, sizeof line, in)) {
        const char *head = !strncmp(line, "pub ", 4) ? line + 4 : line;
        const char *words[] = {"extern fn ", "fn ", "type ", "struct "};
        for (int i = 0; i < 4 && !found; i++) {
            size_t w = strlen(words[i]);
            if (strncmp(head, words[i], w) || strncmp(head + w, name, n)) continue;
            unsigned char next = (unsigned char)head[w + n];
            found = !isalnum(next) && next != '_' && next != ':';
        }
    }
    fclose(in);
    return found;
}
// The std module that declares a type, or a function such as text::split. "" if there is none.
// Only errors ask, so that they can name the import that is missing.
const char *lm_library_home(const char *name) {
    static char module[NAME_CAP];
    const char *sep = strstr(name, "::");
    if (sep) {
        snprintf(module, sizeof module, "%.*s", (int)(sep - name), name);
        return part_name(module) && strcmp(module, "prelude") && declares(module, name) ? module : "";
    }
    char dir[PATH_MAX];
    path(dir, root, "stdlib");
    DIR *in = opendir(dir);
    if (!in) return "";
    char found[NAME_CAP] = "";
    struct dirent *e;
    while ((e = readdir(in))) {
        if (!ends(e->d_name, ".ins") || !strcmp(e->d_name, "prelude.ins")) continue;
        snprintf(module, sizeof module, "%.*s", (int)strlen(e->d_name) - 4, e->d_name);
        if (!declares(module, name)) continue;
        if (*found) { closedir(in); return ""; }
        strcpy(found, module);
    }
    closedir(in);
    strcpy(module, found);
    return module;
}

static void check_one(const char *target, FILE *out) {
    discover(target);
    if (package_mode && !lm_json && !fix_collect && !fix_overlay) program(target);
    else translate(target, snapshot(target, NULL), out);
    cleanup();
}
static void check_inputs(int argc, char **argv) {
    FILE *out = fopen("/dev/null", "w");
    if (!out) ioerr("/dev/null");
    for (int i = 0; i < (argc ? argc : 1); i++) {
        const char *input = argc ? argv[i] : ".";
        int n = workspace_targets(input, false);
        if (!n) check_one(input, out);
        for (int k = 0; k < n; k++) check_one(targets[k], out);
        free_targets(n);
    }
    fclose(out);
}

#include "driver_apply.inc"
#include "driver_query.inc"

// Workers isolate compiler errors and allocator cleanup from the LSP session.
void instar_lsp_worker(enum LspJob job, const char *file, const char *query) {
    char target[PATH_MAX], dir[PATH_MAX], base[PATH_MAX];
    strcpy(target, file);
    strcpy(dir, file);
    parent(dir);
    strcpy(base, dir);
    parent(base);
    if (!strcmp(leaf(dir), "src") || !strcmp(leaf(dir), "tests")) strcpy(target, base);
    else if (!strcmp(leaf(base), "apps") || !strcmp(leaf(base), "packages") ||
             !strcmp(leaf(base), "src")) strcpy(target, dir);
    lm_json = 1;
    lm_collect_diagnostics = true;
    if (job == LSP_CHECK) {
        lm_mode = "check";
        discover(target);
        FILE *out = fopen("/dev/null", "w");
        if (!out) ioerr("/dev/null");
        translate(target, snapshot(target, NULL), out);
        fclose(out);
    } else {
        lm_mode = "find";
        lm_query = query;
        // Search the editing buffer even if one of its imports is still being typed.
        module_from_path(file, tool_module, lm_query);
        translate(file, source_input(file), stdout);
        discover(target);
        int count = file_count;
        // Search one file at a time with its import graph's module name. Original
        // positions then stay relative to the file rather than the snapshot.
        file_count = 0;
        for (int i = 0; i < count; i++) {
            if (!strcmp(files[i].file, file)) continue;
            if (*files[i].module) strcpy(tool_module, files[i].module);
            else module_from_path(files[i].file, tool_module, lm_query);
            translate(files[i].file, source_input(files[i].file), stdout);
        }
        file_count = count;
    }
    cleanup();
}
static void workspace_test(int n) {
    char *compiler = executable;
    int ran = 0;
    for (int i = 0; i < n; i++) {
        discover(targets[i]);
        cleanup();
        if (!has_tests) continue;
        char *args[45];
        int j = 0;
        args[j++] = compiler;
        args[j++] = "test";
        if (lm_json) args[j++] = "--json";
        args[j++] = targets[i];
        if (release) args[j++] = "--release";
        char jobs_buf[16];
        if (jobs > 0) {
            snprintf(jobs_buf, sizeof jobs_buf, "%d", jobs);
            args[j++] = "--jobs";
            args[j++] = jobs_buf;
        }
        args[j++] = "--filter";
        args[j++] = (char *)lm_query;
        for (int k = 0; k < link_count; k++) {
            args[j++] = "--link";
            args[j++] = link_inputs[k];
        }
        args[j] = NULL;
        int status;
        pid_t pid;
        int rc = posix_spawn(&pid, compiler, NULL, NULL, args, environ);
        if (rc) { errno = rc; ioerr(compiler); }
        while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) ioerr(compiler);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) exit(1);
        ran++;
    }
    if (!ran) {
        lm_diagnostic(".", lm_json, "L003", "no matching tests", 1, 1, 0, 0);
        exit(1);
    }
}
static void list_modules(void) {
    char dir[PATH_MAX];
    path(dir, root, "stdlib");
    collect(dir);
    qsort(files, file_count, sizeof *files, by_name);
    for (int i = 0; i < file_count; i++) {
        const char *name = leaf(files[i].file);
        if (strcmp(name, "prelude.ins")) printf("std::%.*s\n", (int)strlen(name) - 4, name);
    }
}
static void usage(void) {
    puts("instar fmt [--canonical] [--check | -w | --write] [--stdin | FILE|DIRECTORY...]\n"
         "instar lsp\n"
         "instar pkg sync [DIRECTORY]\n"
         "instar check [--json] [--fix [--dry-run]] [--max-errors N] [INPUT...]\n"
         "instar query <outline|defs|refs|callers|callees|types|effects|impact> [SYMBOL] [--input INPUT] [--json]\n"
         "instar query context INPUT --symbol FUNCTION --dense\n"
         "instar index [TARGET] [--json]\n"
         "instar map [TARGET] [--json] [--symbol NAME]\n"
         "instar search [QUERY] [TARGET] [--kind K] [--callers NAME] [--imports PKG] [--limit N] [--json]\n"
         "instar ui shot <APP> [--out frame.png] [--layout out.json] [--width W] [--height H] [--dark] [--click id] [--input id=text]\n"
         "instar find [--json] [--kind KIND] QUERY [FILE|DIRECTORY...]\n"
         "instar deps [INPUT]\ninstar api [PACKAGE|std::MODULE]\n"
         "instar emit INPUT [--target js]\ninstar build INPUT [-o OUTPUT] [--release] [--jobs N] [--target TARGET] [--link FILE] [--max-errors N]\n"
         "instar run INPUT [--release] [--jobs N] [--link FILE] [-- ARG...]\n"
         "instar test [INPUT] [--filter TEXT] [--release] [--jobs N] [--link FILE]\ninstar selfhost\n"
         "INPUT can be a file, a directory of .ins files or a project with src/ and tests/.");
}
int main(int argc, char **argv) {
    if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "--help")) {
        usage();
        return 0;
    }
    if (!strcmp(argv[1], "fmt")) return instar_driver_fmt(argc - 2, argv + 2);
    if (!strcmp(argv[1], "pkg")) return instar_driver_pkg(argc - 2, argv + 2);
    lm_configure_compiler_heap();
    lm_mode = argv[1];
    bool tool = !strcmp(lm_mode, "tool");
    bool emit = !strcmp(lm_mode, "emit") || tool;
    bool build = !strcmp(lm_mode, "build");
    bool check = !strcmp(lm_mode, "check");
    bool find = !strcmp(lm_mode, "find");
    bool deps = !strcmp(lm_mode, "deps");
    bool api = !strcmp(lm_mode, "api");
    bool test = !strcmp(lm_mode, "test");
    bool lsp = !strcmp(lm_mode, "lsp");
    bool idx_cmd = !strcmp(lm_mode, "index");
    bool map_cmd = !strcmp(lm_mode, "map");
    bool search_cmd = !strcmp(lm_mode, "search");
    bool query_cmd = !strcmp(lm_mode, "query");
    bool ui_cmd = !strcmp(lm_mode, "ui");
    if (!lsp && !api && !deps && !emit && !check && !find && !test && !build &&
        !query_cmd && !idx_cmd && !map_cmd && !search_cmd && !ui_cmd && strcmp(lm_mode, "run"))
        die("unknown command");
    if (!realpath(argv[0], executable))
        ioerr(argv[0]);
    const char *env_home = getenv("INSTAR_HOME");
    if (env_home && *env_home) {
        if (!realpath(env_home, root))
            ioerr(env_home);
    } else {
        strcpy(root, executable);
        for (int i = 0; i < 2; i++) {
            char *p = strrchr(root, '/');
            if (!p)
                die("invalid compiler directory");
            *p = 0;
        }
    }
    umask(077);
    if (idx_cmd) return instar_driver_index(root, argc - 2, argv + 2);
    if (map_cmd) return instar_driver_map(root, argc - 2, argv + 2);
    if (search_cmd) return instar_driver_search(root, argc - 2, argv + 2);
    if (ui_cmd) return instar_driver_ui(root, executable, argc - 2, argv + 2);
    atexit(cleanup);
    if (query_cmd) return driver_query(argc - 2, argv + 2);
    if (lsp) {
        if (argc != 2) die("usage: instar lsp");
        return instar_driver_lsp();
    }
    bool fix_requested = false, dry_run = false;
    if (check || build) {
        int next = 2;
        for (int arg = 2; arg < argc; arg++) {
            if (check && !strcmp(argv[arg], "--fix")) {fix_requested = true; continue;}
            if (check && !strcmp(argv[arg], "--dry-run")) {dry_run = true; continue;}
            if (check && !strcmp(argv[arg], "--json")) {lm_json = 1; continue;}
            if (strcmp(argv[arg], "--max-errors")) {
                argv[next++] = argv[arg];
                continue;
            }
            if (++arg == argc || !*argv[arg] ||
                strspn(argv[arg], "0123456789") != strlen(argv[arg]))
                die("--max-errors expects a nonnegative integer");
            errno = 0;
            max_errors = strtoul(argv[arg], NULL, 10);
            if (errno) die("--max-errors is out of range");
            lm_collect_diagnostics = true;
        }
        argc = next;
        argv[argc] = NULL;
    }
    if (dry_run && !fix_requested) die("--dry-run requires --fix");
    int i = 2;
    while (i < argc) {
        if (!strcmp(argv[i], "--json")) {
            lm_json = 1;
            i++;
        } else if (!strcmp(argv[i], "--kind")) {
            if (i + 1 == argc)
                die("--kind needs a value");
            which_kind = argv[i + 1];
            i += 2;
        } else
            break;
    }
    bool suite = (test || deps) && (i == argc || argv[i][0] == '-');
    if (api && (i == argc || !strcmp(argv[i], "std"))) {
        list_modules();
        return 0;
    }
    if (i >= argc && !suite && !check)
        die("missing input");
    if (api) {
        if (i + 1 != argc) die("expected one API target");
        char *arg = argv[i];
        if (!strncmp(arg, "std::", 5)) lm_query = arg + 5;
        char target[PATH_MAX];
        if (!access(arg, F_OK)) {
            if (!realpath(arg, target)) ioerr(arg);
            module_from_path(target, tool_module, "");
            if (!*tool_module && part_name(arg) && directory(target))
                strcpy(tool_module, arg);
        } else {
            workspace_of(".");
            char *sub = strstr(arg, "::");
            if (sub) { *sub = 0; sub += 2; }
            source_path(target, arg, sub ? sub : "", ".", 1, &(Module){0}, NULL);
            if (snprintf(tool_module, sizeof tool_module, "%s%s%s", arg, sub ? "::" : "", sub ? sub : "") >=
                (int)sizeof tool_module) die("module path too long");
        }
        discover(target);
        for (int k = 0; k < file_count; k++) files[k].module = tool_module;
        translate(target, snapshot(target, NULL), stdout);
        return 0;
    }
    if (find) {
        lm_query = argv[i++];
        if (i == argc)
            walk(".", 0);
        for (; i < argc; i++)
            walk(argv[i], 0);
        return 0;
    }
    if (check) {
        check_cli = true;
        lm_collect_diagnostics = lm_collect_diagnostics || lm_json;
        if (fix_requested) return fix_inputs(argc - i, argv + i, dry_run);
        check_inputs(argc - i, argv + i);
        finish_warnings();
        return diagnostic_count != 0;
    }
    const char *file = NULL;
    if (build || (emit && !tool)) {
        while (i < argc) {
            const char *arg = argv[i++];
            if (!strcmp(arg, "--target") && i < argc) {
                const char *target = argv[i++];
                if (emit && strcmp(target, "js")) die("emit supports --target js");
                target_spec = instar_driver_canonical_target(target);
            } else if (build && !strcmp(arg, "-o") && i < argc) {
                output = argv[i++];
            } else if (build && !strcmp(arg, "--release")) {
                release = true;
            } else if (build && (!strcmp(arg, "--jobs") || !strcmp(arg, "-j")) && i < argc) {
                jobs = parse_jobs(argv[i++]);
            } else if (build && !strcmp(arg, "--link") && i < argc) {
                add_link_input(argv[i++]);
            } else if (!file && arg[0] != '-') {
                file = arg;
            } else {
                die("invalid option");
            }
        }
        if (!file) die("missing input");
    } else {
        file = suite ? "." : argv[i++];
    }
    int targets_n = workspace_targets(file, !deps && !test);
    if (deps) {
        for (int j = 0; j < (targets_n ? targets_n : 1); j++) {
            discover(targets_n ? targets[j] : file);
            if (modules_n == 1) puts(modules[0].name);
            cleanup();
        }
        free_targets(targets_n);
        return 0;
    }
    if (targets_n && !test) {
        if (targets_n != 1) die("select an app directory to run, emit or build");
        file = targets[0];
    }
    if (!strcmp(target_spec, "js")) {
        if (link_count) die("--link requires a native target");
        discover(file);
        if (native_packages) die("native manifest entries require a native target");
        lm_mode = "js";
        javascript(file, build);
        free_targets(targets_n);
        return diagnostic_count != 0;
    }
    if (emit) {
        discover(file);
        translate(file, snapshot(file, NULL), stdout);
        free_targets(targets_n);
        return 0;
    }
    while (i < argc) {
        const char *flag = argv[i++];
        if (!strcmp(flag, "--release"))
            release = true;
        else if ((!strcmp(flag, "--jobs") || !strcmp(flag, "-j")) && i < argc)
            jobs = parse_jobs(argv[i++]);
        else if (!strcmp(flag, "--link") && i < argc) {
            add_link_input(argv[i++]);
        } else if (!strcmp(flag, "--filter") && i < argc && test)
            lm_query = argv[i++];
        else if (!strcmp(flag, "--") && !strcmp(lm_mode, "run"))
            break;
        else
            die("invalid option");
    }
    if (!output) output = "a.out";
    program_args = argv + i - 1;
    if (targets_n && test) workspace_test(targets_n);
    else {
        discover(file);
        program(file);
    }
    free_targets(targets_n);
    return diagnostic_count != 0;
}

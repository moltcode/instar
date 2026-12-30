// Native package flags are argv entries. Keep ownership separate so the same
// strings can be passed to the preprocessor, compiler and linker.
struct NativeArgs {
    char **items;
    size_t count, cap;
};

static void push_arg(struct NativeArgs *args, const char *text) {
    if (args->count + 1 >= args->cap) {
        args->cap = args->cap ? 2 * args->cap : 32;
        args->items = realloc(args->items, args->cap * sizeof *args->items);
        if (!args->items) ioerr("realloc");
    }
    char *copy = strdup(text);
    if (!copy) ioerr("strdup");
    args->items[args->count++] = copy;
    args->items[args->count] = NULL;
}

static void append_args(struct NativeArgs *to, const struct NativeArgs *from) {
    for (size_t i = 0; i < from->count; i++) push_arg(to, from->items[i]);
}

static void free_args(struct NativeArgs *args) {
    for (size_t i = 0; i < args->count; i++) free(args->items[i]);
    free(args->items);
    *args = (struct NativeArgs){0};
}

static void prefixed_arg(struct NativeArgs *args, const char *prefix, const char *name) {
    char flag[PATH_MAX + 4];
    if (snprintf(flag, sizeof flag, "%s%s", prefix, name) >= (int)sizeof flag)
        die("native compiler argument too long");
    push_arg(args, flag);
}

static FILE *pkg_config(const struct NativeList *names, const char *mode) {
    FILE *out = tmpfile();
    if (!out) ioerr("pkg-config output");
    char *override = getenv("PKG_CONFIG");
    struct NativeArgs args = {0};
    push_arg(&args, override && *override ? override : "pkg-config");
    push_arg(&args, mode);
    for (size_t i = 0; i < names->count; i++) push_arg(&args, names->items[i]);
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (!rc) rc = posix_spawn_file_actions_adddup2(&actions, fileno(out), STDOUT_FILENO);
    pid_t pid;
    if (!rc) rc = posix_spawnp(&pid, args.items[0], &actions, NULL, args.items, environ);
    if (rc) { errno = rc; ioerr(args.items[0]); }
    posix_spawn_file_actions_destroy(&actions);
    free_args(&args);
    wait_cmd(pid);
    if (fseek(out, 0, SEEK_SET)) ioerr("pkg-config output");
    return out;
}

// pkg-config escapes whitespace and may quote individual arguments. Parse
// its output without shell expansion, then admit only known flag forms.
static bool pkg_word(FILE *in, char *word) {
    int c;
    do c = getc(in); while (c != EOF && isspace(c));
    if (c == EOF) return false;
    size_t n = 0;
    int quote = 0;
    do {
        if (c == '\\' && quote != '\'') c = getc(in);
        else if (c == quote) { quote = 0; continue; }
        else if (!quote && (c == '"' || c == '\'')) { quote = c; continue; }
        if (c < 32 || c == 127 || n == PATH_MAX - 1)
            die("invalid pkg-config argument");
        word[n++] = (char)c;
    } while ((c = getc(in)) != EOF && (quote || !isspace(c)));
    if (quote || !n) die("invalid pkg-config argument");
    word[n] = 0;
    return true;
}

static void pkg_flags(struct NativeArgs *args, const struct NativeList *names, bool link, bool darwin) {
    if (!names->count) return;
    FILE *in = pkg_config(names, link ? "--libs" : "--cflags");
    char flag[PATH_MAX], operand[PATH_MAX];
    while (pkg_word(in, flag)) {
        const char *joined = link ? "Ll" : "IDU";
        if (flag[0] == '-' && flag[1] && (strchr(joined, flag[1]) || (darwin && flag[1] == 'F'))) {
            char prefix[] = {'-', flag[1], 0};
            const char *value = flag + 2;
            if (!*value && pkg_word(in, operand)) value = operand;
            bool valid = strchr("ILF", flag[1]) ? *value == '/' :
                         flag[1] == 'l' ? instar_native_name(value) : *value && *value != '-' && *value != '@';
            if (!valid) die("invalid pkg-config flag operand");
            prefixed_arg(args, prefix, value);
        } else if ((!link && !strcmp(flag, "-isystem")) ||
                   (link && darwin && !strcmp(flag, "-framework"))) {
            bool framework = link;
            if (!pkg_word(in, operand) || (framework ? !instar_native_name(operand) : operand[0] != '/'))
                die("invalid pkg-config flag operand");
            push_arg(args, flag);
            push_arg(args, operand);
        } else if (!strcmp(flag, "-pthread")) {
            push_arg(args, flag);
        } else {
            fprintf(stderr, "instar: unsupported pkg-config flag: %s\n", flag);
            exit(2);
        }
        if (args->count > 4096) die("too many pkg-config flags");
    }
    if (ferror(in) || fclose(in)) ioerr("pkg-config output");
}

static bool same_file(const char *left, const char *right) {
    FILE *a = fopen(left, "rb");
    if (!a) ioerr(left);
    FILE *b = fopen(right, "rb");
    bool same = b != NULL;
    while (same) {
        char x[8192], y[8192];
        size_t n = fread(x, 1, sizeof x, a), m = fread(y, 1, sizeof y, b);
        same = n == m && !memcmp(x, y, n) && !ferror(a) && !ferror(b);
        if (n < sizeof x) break;
    }
    fclose(a);
    if (b) fclose(b);
    return same;
}

static void hash_arg(uint64_t *hash, const char *arg) {
    const unsigned char *p = (const unsigned char *)arg;
    do *hash = (*hash ^ *p) * UINT64_C(1099511628211);
    while (*p++);
}

static void native_object(const char *root, const char *cache, const struct NativeArgs *cc,
                          size_t compile_count, const char *source, struct NativeArgs *objects) {
    bool objc = ends(source, ".m");
    uint64_t key = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < cc->count; i++) hash_arg(&key, cc->items[i]);
    hash_arg(&key, source);
    char name[64], obj[PATH_MAX], saved[PATH_MAX], saved_args[PATH_MAX];
    snprintf(name, sizeof name, "%016" PRIx64 ".o", key);
    path(obj, cache, name);
    snprintf(name, sizeof name, "%016" PRIx64 ".input", key);
    path(saved, cache, name);
    snprintf(name, sizeof name, "%016" PRIx64 ".args", key);
    path(saved_args, cache, name);
    // A single cache lock covers these scratch files and the eventual linker.
    char input[PATH_MAX], new_obj[PATH_MAX], new_args[PATH_MAX];
    path(input, cache, "incoming.i");
    path(new_obj, cache, "incoming.o");
    path(new_args, cache, "incoming.args");

    FILE *flags = fopen(new_args, "wb");
    if (!flags) ioerr(new_args);
    for (size_t i = 0; i < cc->count; i++)
        if (fwrite(cc->items[i], 1, strlen(cc->items[i]) + 1, flags) != strlen(cc->items[i]) + 1)
            ioerr(new_args);
    if (fputs(source, flags) == EOF || fclose(flags)) ioerr(new_args);

    struct NativeArgs cmd = {0};
    append_args(&cmd, cc);
    push_arg(&cmd, "-E");
    push_arg(&cmd, source);
    push_arg(&cmd, "-o");
    push_arg(&cmd, input);
    run_cmd(root, cmd.items);
    free_args(&cmd);
    if (access(obj, R_OK) || !same_file(new_args, saved_args) || !same_file(input, saved)) {
        for (size_t i = 0; i < cc->count; i++)
            if (i < compile_count || !strcmp(cc->items[i], "-pthread")) push_arg(&cmd, cc->items[i]);
        push_arg(&cmd, "-x");
        push_arg(&cmd, objc ? "objective-c-cpp-output" : "cpp-output");
        push_arg(&cmd, "-c");
        push_arg(&cmd, input);
        push_arg(&cmd, "-o");
        push_arg(&cmd, new_obj);
        run_cmd(root, cmd.items);
        free_args(&cmd);
        // Publish the object last so interruption cannot validate an old object
        // against a new input snapshot.
        if (unlink(obj) && errno != ENOENT) ioerr(obj);
        if (rename(new_args, saved_args) || rename(input, saved) || rename(new_obj, obj)) ioerr(obj);
    } else {
        if (unlink(new_args) || unlink(input)) ioerr(cache);
    }
    for (size_t i = 0; i < objects->count; i++)
        if (!strcmp(objects->items[i], obj)) return;
    push_arg(objects, obj);
}

static void package_section(const struct NativeList *fields, bool darwin,
                            struct NativeArgs *cc, struct NativeArgs *libs) {
    const struct NativeList *includes = &fields[NATIVE_INCLUDES];
    for (size_t i = 0; i < includes->count; i++) prefixed_arg(cc, "-I", includes->items[i]);
    pkg_flags(cc, &fields[NATIVE_PKG_CONFIG], false, darwin);
    const struct NativeList *libraries = &fields[NATIVE_LIBS];
    for (size_t i = 0; i < libraries->count; i++) prefixed_arg(libs, "-l", libraries->items[i]);
    const struct NativeList *frameworks = &fields[NATIVE_FRAMEWORKS];
    if (!darwin && frameworks->count) die("native frameworks require a Darwin target");
    for (size_t i = 0; i < frameworks->count; i++) {
        push_arg(libs, "-framework");
        push_arg(libs, frameworks->items[i]);
    }
    pkg_flags(libs, &fields[NATIVE_PKG_CONFIG], true, darwin);
}

static int native_objects(const struct NativeBuild *build, bool darwin, bool host,
                          char **cc_prefix, int prefix_count,
                          struct NativeArgs *objects, struct NativeArgs *libs) {
    if (!build->packages) return -1;
    char cache[PATH_MAX], includes[PATH_MAX];
    path(cache, build->root, "bin/native");
    path(includes, build->root, "include");
    if (mkdir(cache, 0700) && errno != EEXIST) ioerr(cache);
    int lock = open(cache, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (lock < 0 || flock(lock, LOCK_EX)) ioerr(cache);

    int platform = darwin ? NATIVE_DARWIN : NATIVE_LINUX;
    const char *target_pkg_config = getenv("PKG_CONFIG");
    for (const struct NativePackage *p = build->packages; p; p = p->next) {
        if (!host && (p->fields[NATIVE_COMMON][NATIVE_PKG_CONFIG].count ||
                      p->fields[platform][NATIVE_PKG_CONFIG].count) && (!target_pkg_config || !*target_pkg_config))
            die("set PKG_CONFIG to the target's pkg-config executable for cross builds");
        struct NativeArgs cc = {0};
        for (int i = 0; i < prefix_count; i++) push_arg(&cc, cc_prefix[i]);
        push_arg(&cc, "-std=c11");
        push_arg(&cc, build->release ? "-O2" : "-O0");
        size_t compile_count = cc.count;
        prefixed_arg(&cc, "-I", includes);
        package_section(p->fields[NATIVE_COMMON], darwin, &cc, libs);
        package_section(p->fields[platform], darwin, &cc, libs);
        const struct NativeList *sources[] = {
            &p->fields[NATIVE_COMMON][NATIVE_SOURCES], &p->fields[platform][NATIVE_SOURCES]
        };
        for (size_t section = 0; section < sizeof sources / sizeof *sources; section++) {
            for (size_t i = 0; i < sources[section]->count; i++) {
                const char *source = sources[section]->items[i];
                if (!darwin && ends(source, ".m")) die("Objective-C sources require a Darwin target");
                native_object(build->root, cache, &cc, compile_count, source, objects);
            }
        }
        free_args(&cc);
    }
    return lock;
}

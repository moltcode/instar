// Cache two native programs, one for run and one for test. Compare exact
// input bytes in 32 KiB chunks. Never use a source-provided executable path.
static bool same(FILE *src, const char *prior) {
    FILE *old = fopen(prior, "rb");
    if (!old)
        return false;
    unsigned char a[32768], b[32768];
    bool ok = true;
    for (;;) {
        size_t n = fread(a, 1, sizeof a, src), m = fread(b, 1, sizeof b, old);
        if (n != m || memcmp(a, b, n) || ferror(src) || ferror(old)) {
            ok = false;
            break;
        }
        if (!n)
            break;
    }
    fclose(old);
    rewind(src);
    return ok;
}

// The same bytes can be loaded under different module names or boundaries.
static bool cache_origins(FILE *flags, bool write) {
    const char *previous = "";
    for (int i = 0; i < file_count; i++) {
        const struct Origin *origin = &files[i];
        if (!strcmp(previous, origin->module)) continue;
        char entry[MODULE_CAP + 16], saved[sizeof entry];
        int len = snprintf(entry, sizeof entry, "%d:%s\n", origin->line, origin->module);
        if (write) {
            if (fwrite(entry, 1, len, flags) != (size_t)len) return false;
        } else if (fread(saved, 1, len, flags) != (size_t)len || memcmp(saved, entry, len)) {
            return false;
        }
        previous = origin->module;
    }
    return write || (getc(flags) == EOF && !ferror(flags));
}

// The program unlocks the cache itself, once it has started. macOS checks the file while
// it starts the program and kills it if another run has replaced that file.
static _Noreturn void run(char *binary, const char *file, int lock) {
    char fd[16];
    snprintf(fd, sizeof fd, "%d", lock);
    if (fcntl(lock, F_SETFD, 0) || setenv("INSTAR_CACHE_LOCK", fd, 1)) ioerr(binary);
    if (!strcmp(lm_mode, "test")) {
        char *args[] = {binary, (char *)lm_query, (char *)file, lm_json ? "--json" : NULL, NULL};
        execv(binary, args);
    } else {
        program_args[0] = binary;
        execv(binary, program_args);
    }
    ioerr(binary);
}
// Only workspace commands use the extra slots. Eight direct-mapped entries
// per operation, no in-memory source index. Always compare the actual bytes.
static void cache_dir(char *dir, const char *file) {
    const char *kind = !strcmp(lm_mode, "test") ? "test" :
                       !strcmp(lm_mode, "check") ? "check" : "run";
    char suffix[64];
    if (package_mode) {
        uint32_t hash = 2166136261U;
        char full[PATH_MAX];
        if (!realpath(file, full)) ioerr(file);
        for (const char *c = full; *c; c++) hash = (hash ^ (unsigned char)*c) * 16777619U;
        snprintf(suffix, sizeof suffix, "bin/cache-ws-%s-%u", kind, hash % 8);
    } else snprintf(suffix, sizeof suffix, "bin/cache-%s", kind);
    path(dir, root, suffix);
}
static void copy_build(const char *exe) {
    char dest[PATH_MAX];
    if (snprintf(dest, sizeof dest, "%s.XXXXXX", output) >= (int)sizeof dest) die("output path too long");
    int fd = mkstemp(dest);
    if (fd < 0) ioerr(output);
    strcpy(tmp, dest);
    FILE *in = fopen(exe, "rb"), *out = fdopen(fd, "wb");
    if (!in || !out) ioerr(output);
    char buf[32768];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)))
        if (fwrite(buf, 1, n, out) != n) ioerr(output);
    if (ferror(in) || fclose(in) || fchmod(fd, 0700) || fclose(out) || rename(tmp, output))
        ioerr(output);
    tmp[0] = 0;
}

static void protect_native_output(const struct stat *prior) {
    for (const struct NativePackage *p = native_packages; p; p = p->next) {
        struct stat input;
        char manifest[PATH_MAX];
        path(manifest, p->root, "instar.toml");
        if (stat(manifest, &input)) ioerr(manifest);
        if (input.st_dev == prior->st_dev && input.st_ino == prior->st_ino)
            die("refusing to replace native manifest");
        for (int section = 0; section < NATIVE_SECTIONS; section++) {
            const struct NativeList *sources = &p->fields[section][NATIVE_SOURCES];
            for (size_t i = 0; i < sources->count; i++) {
                const char *source = sources->items[i];
                if (stat(source, &input)) ioerr(source);
                if (input.st_dev == prior->st_dev && input.st_ino == prior->st_ino)
                    die("refusing to replace native source");
            }
        }
    }
}

static void protect_output(const char *dest, int links) {
    struct stat input, prior;
    if (stat(dest, &prior)) return;
    protect_native_output(&prior);
    for (int i = 0; i < file_count + links; i++) {
        const char *source = i < file_count ? files[i].file : link_inputs[i - file_count];
        if (stat(source, &input)) ioerr(source);
        if (input.st_dev == prior.st_dev && input.st_ino == prior.st_ino)
            die("refusing to replace source");
    }
}

static void program(const char *file) {
    char dir[PATH_MAX], exe[PATH_MAX], src[PATH_MAX], flags[PATH_MAX];
    bool build = !strcmp(lm_mode, "build");
    bool check = !strcmp(lm_mode, "check");
    // Native objects have their own header-aware cache. Relink each time to
    // pick up changes to external libraries and pkg-config metadata.
    bool cacheable = !link_count && !native_packages;
    bool cached_build = build && package_mode && cacheable && !*target_spec;
    bool need_sql = uses_sql(file);
    cache_dir(dir, file);
    if (mkdir(dir, 0700) && errno != EEXIST)
        ioerr(dir);
    int lock = open(dir, O_RDONLY | O_CLOEXEC);
    if (lock < 0 || flock(lock, LOCK_EX))
        ioerr(dir);
    path(exe, dir, "program");
    path(src, dir, "source");
    path(flags, dir, "flags");
    char key[4096];
    // Test selection happens in the compiled suite. Changing the filter is a cache hit.
    int n = snprintf(key, sizeof key, "%d:%s:%s", release, getenv("CC") ? getenv("CC") : "cc", target_spec);
    if (n < 0 || n >= (int)sizeof key)
        die("flags too long");
    const char *deps[] = {"entry.h",
                          "compiler/diagnostic.h",
                          "value.o",
                          "runtime/libinstarrt.a",
                          executable};
    for (size_t i = 0; i < sizeof deps / sizeof *deps; i++) {
        char p[PATH_MAX];
        struct stat st;
        if (deps[i] == executable) strcpy(p, executable);
        else path(p, root, deps[i]);
        if (stat(p, &st))
            ioerr(p);
#ifdef __APPLE__
        struct timespec ts = st.st_mtimespec;
#else
        struct timespec ts = st.st_mtim;
#endif
        n += snprintf(key + n, sizeof(key) - n, "|%lld.%ld/%lld", (long long)ts.tv_sec, ts.tv_nsec,
                      (long long)st.st_size);
        if (n >= (int)sizeof key)
            die("flags too long");
    }
    key[n++] = '\n';
    if (build) protect_output(output, link_count);
    FILE *input_stream;
    if (!build || cached_build) {
        path(tmp, dir, "incoming");
        input_stream = snapshot(file, tmp);
        FILE *f = fopen(flags, "rb");
        if (f) {
            char buf[4096];
            bool matches = fread(buf, 1, n, f) == (size_t)n && !memcmp(key, buf, n) &&
                           cache_origins(f, false);
            fclose(f);
            if (cacheable && matches &&
                (check || !access(exe, X_OK)) && same(input_stream, src)) {
                fclose(input_stream);
                cleanup();
                if (!build && !check) run(exe, file, lock);
                if (build) copy_build(exe);
                close(lock);
                return;
            }
        }
        if (unlink(flags) && errno != ENOENT) ioerr(flags);
        if (rename(tmp, src)) ioerr(src);
        tmp[0] = 0;
    } else input_stream = snapshot(file, NULL);
    path(tmp, dir, "program.c");
    FILE *out = fopen(tmp, check ? "w" : "w+");
    if (!out)
        ioerr(tmp);
    if (!translate(file, input_stream, out)) {
        fclose(out);
        cleanup();
        close(lock);
        return;
    }
    bool need_crypto = false, need_tls = false, need_zlib = false, need_pg = false;
    if (!check) native_dependencies(out, &need_crypto, &need_tls, &need_zlib, &need_pg);
    if (fclose(out))
        ioerr(tmp);
    if (!check) {
        if ((!build || cached_build) && unlink(exe) && errno != ENOENT) ioerr(exe);
        const struct NativeBuild native = {
            .root = root,
            .target = target_spec,
            .release = release,
            .jobs = jobs,
            .packages = native_packages,
            .link_count = link_count,
            .link_inputs = link_inputs,
        };
        instar_driver_native(&native, tmp, build && !cached_build ? output : exe, need_sql, need_crypto, need_tls, need_zlib, need_pg);
    }
    if (cacheable && (!build || cached_build)) {
        FILE *f = fopen(flags, "wb");
        if (!f || fwrite(key, 1, n, f) != (size_t)n || !cache_origins(f, true) || fclose(f))
            ioerr(flags);
    }
    cleanup();
    if (build && !cached_build) {
        close(lock);
        return;
    }
    if (!build && !check) run(exe, file, lock);
    if (build) copy_build(exe);
    close(lock);
}

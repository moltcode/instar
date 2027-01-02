static int fix_order(const void *a, const void *b) {
    const struct LmFix *x = a, *y = b;
    if (x->start != y->start) return x->start - y->start;
    if (x->end != y->end) return x->end - y->end;
    return strcmp(x->replacement, y->replacement);
}

static bool build_edit(struct FixFile *file) {
    qsort(file->edits, file->count, sizeof *file->edits, fix_order);
    size_t length = file->length, cursor = 0;
    for (int i = 0; i < file->count; i++) {
        const struct LmFix *edit = &file->edits[i];
        if ((size_t)edit->start < cursor || (size_t)edit->end > file->length) return false;
        if ((edit->start && ((unsigned char)file->before[edit->start] & 0xc0) == 0x80) ||
            ((size_t)edit->end < file->length && ((unsigned char)file->before[edit->end] & 0xc0) == 0x80))
            return false;
        cursor = edit->end;
        length = length - (size_t)(edit->end - edit->start) + strlen(edit->replacement);
        if (length > MAX_SOURCE_BYTES) return false;
    }
    char *out = file->after = malloc(length + 1);
    if (!out) ioerr(file->path);
    cursor = 0;
    for (int i = 0; i < file->count; i++) {
        const struct LmFix *edit = &file->edits[i];
        size_t prefix = (size_t)edit->start - cursor, replacement = strlen(edit->replacement);
        memcpy(out, file->before + cursor, prefix);
        out += prefix;
        memcpy(out, edit->replacement, replacement);
        out += replacement;
        cursor = edit->end;
    }
    memcpy(out, file->before + cursor, file->length - cursor);
    file->edited_length = length;
    return true;
}

static bool unchanged(const struct FixFile *file) {
    struct stat st;
    if (lstat(file->path, &st) || st.st_dev != file->original.st_dev ||
        st.st_ino != file->original.st_ino || st.st_size != (off_t)file->length) return false;
    char data[32768];
    for (size_t at = 0; at < file->length;) {
        size_t n = file->length - at;
        if (n > sizeof data) n = sizeof data;
        if (pread(file->lock, data, n, (off_t)at) != (ssize_t)n || memcmp(data, file->before + at, n))
            return false;
        at += n;
    }
    return true;
}

static int fix_file_order(const void *a, const void *b) {
    return strcmp(((const struct FixFile *)a)->path, ((const struct FixFile *)b)->path);
}

static bool stage_edit(struct FixFile *file, char **name, const char *bytes, size_t length) {
    if (asprintf(name, "%s.instar-fix.XXXXXX", file->path) < 0) return false;
    int fd = mkstemp(*name);
    if (fd < 0) return false;
    FILE *out = fdopen(fd, "wb");
    if (!out) { close(fd); return false; }
    bool ok = fwrite(bytes, 1, length, out) == length && !fflush(out) &&
              !fchmod(fd, file->original.st_mode & 0777) && !fsync(fd);
    return !fclose(out) && ok;
}

static void clear_fix_staging(void) {
    for (int i = 0; i < fix_count; i++) {
        struct FixFile *f = &fix_files[i];
        if (f->staged) unlink(f->staged);
        if (f->backup) unlink(f->backup);
    }
}

static const char *publish_fixes(void) {
    for (int i = 0; i < fix_count; i++) {
        struct FixFile *f = &fix_files[i];
        f->lock = open(f->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (f->lock < 0 || flock(f->lock, LOCK_EX | LOCK_NB) || !unchanged(f))
            return "source_changed";
    }
    for (int i = 0; i < fix_count; i++) {
        struct FixFile *f = &fix_files[i];
        if (!stage_edit(f, &f->staged, f->after, f->edited_length) ||
            !stage_edit(f, &f->backup, f->before, f->length)) return "staging_failed";
    }
    for (int i = 0; i < fix_count; i++)
        if (!unchanged(&fix_files[i])) return "source_changed";
    int i = 0;
    for (; i < fix_count; i++) {
        struct FixFile *f = &fix_files[i];
        if (!unchanged(f) || rename(f->staged, f->path)) break;
    }
    if (i == fix_count) return "applied";
    bool restored = true;
    while (i > 0) {
        struct FixFile *f = &fix_files[--i];
        if (rename(f->backup, f->path)) {
            fprintf(stderr, "instar: original source saved in %s\n", f->backup);
            f->backup = NULL;
            restored = false;
        }
    }
    return restored ? "write_failed" : "rollback_failed";
}

static bool verify_fixes(int argc, char **argv) {
    if (fflush(NULL)) ioerr("fix validation");
    pid_t child = fork();
    if (child < 0) ioerr("fix validation");
    if (!child) {
        diagnostic_count = 0;
        max_errors = 1;
        fix_overlay = true;
        if (!freopen("/dev/null", "w", stderr)) _exit(1);
        check_inputs(argc, argv);
        _exit(diagnostic_count != 0);
    }
    int status;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) ioerr("fix validation");
    return WIFEXITED(status) && !WEXITSTATUS(status);
}

static void drop_provisional_warnings(void) {
    int kept = 0;
    for (int i = 0; i < fix_count; i++) {
        struct FixFile *file = &fix_files[i];
        int edits = 0;
        for (int j = 0; j < file->count; j++) {
            struct LmFix edit = file->edits[j];
            if (strcmp(edit.description, discard_title)) file->edits[edits++] = edit;
            else {
                free((char *)edit.description);
                free((char *)edit.replacement);
            }
        }
        file->count = edits;
        if (edits) fix_files[kept++] = *file;
        else {
            free(file->path);
            free(file->before);
            free(file->edits);
        }
    }
    fix_count = kept;
}

static int fix_inputs(int argc, char **argv, bool dry_run) {
    lm_collect_diagnostics = fix_collect = true;
    check_inputs(argc, argv);
    fix_collect = false;
    finish_warnings();
    if (diagnostic_count) drop_provisional_warnings();
    if (fix_count) qsort(fix_files, fix_count, sizeof *fix_files, fix_file_order);
    bool ready = true;
    for (int i = 0; i < fix_count; i++) ready = build_edit(&fix_files[i]) && ready;
    const char *status = !fix_count ? (diagnostic_count ? "no_safe_edits" : "clean") :
                         !ready ? "conflicting_edits" :
                         !verify_fixes(argc, argv) ? "validation_failed" :
                         dry_run ? "verified" : publish_fixes();
    clear_fix_staging();
    if (lm_json) {
        printf("{\"status\":\"%s\",\"dry_run\":%s,\"fix_its\":[", status, dry_run ? "true" : "false");
        bool first = true;
        for (int i = 0; i < fix_count; i++) {
            struct FixFile *f = &fix_files[i];
            for (int j = 0; j < f->count; j++) {
                if (!first) putchar(',');
                lm_json_edit(stdout, f->path, &f->edits[j], true);
                first = false;
            }
        }
        puts("]}");
    } else printf("instar fix: %s (%d files)\n", status, fix_count);
    return strcmp(status, "clean") && strcmp(status, "applied") && strcmp(status, "verified");
}

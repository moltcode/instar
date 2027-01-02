// A fix plan owns the exact bytes the compiler checked. The verifier opens
// edited sources through source_input(), including when resolving new imports.
struct FixFile {
    char *path, *before, *after;
    size_t length, edited_length;
    struct stat original;
    struct LmFix *edits;
    int count, capacity, lock;
    char *staged, *backup;
};
static struct FixFile *fix_files;
static int fix_count, fix_capacity;
static bool fix_overlay;

static struct FixFile *fix_file(const char *path) {
    for (int i = 0; i < fix_count; i++)
        if (!strcmp(fix_files[i].path, path)) return &fix_files[i];
    return NULL;
}

static void remember_fix(const char *file, int offset, int length, const struct LmFix *edit) {
    char full[PATH_MAX];
    if (!realpath(file, full)) return;
    struct FixFile *plan = fix_file(full);
    if (!plan) {
        struct stat st;
        if (stat(full, &st) || st.st_nlink != 1 || st.st_size != length) return;
        fix_files = discovery_grow(fix_files, fix_count, &fix_capacity, sizeof *fix_files);
        plan = &fix_files[fix_count++];
        *plan = (struct FixFile){.path = strdup(full), .before = malloc((size_t)length + 1),
                                 .length = length, .original = st, .lock = -1};
        if (!plan->path || !plan->before) ioerr(file);
        if (pread(fileno(lm_input), plan->before, length, offset) != length) ioerr(file);
        plan->before[length] = 0;
    }
    for (int i = 0; i < plan->count; i++) {
        struct LmFix *other = &plan->edits[i];
        if (edit->start == other->start && edit->end == other->end &&
            !strcmp(edit->replacement, other->replacement)) return;
    }
    plan->edits = discovery_grow(plan->edits, plan->count, &plan->capacity, sizeof *plan->edits);
    struct LmFix copy = *edit;
    copy.replacement = strdup(edit->replacement);
    copy.description = strdup(edit->description);
    if (!copy.replacement || !copy.description) ioerr(file);
    plan->edits[plan->count++] = copy;
}

static FILE *edited_input(const char *file) {
    char full[PATH_MAX];
    if (!fix_overlay || !realpath(file, full)) return NULL;
    struct FixFile *plan = fix_file(full);
    if (!plan) return NULL;
    FILE *input = plan->edited_length ? fmemopen(plan->after, plan->edited_length, "r") : tmpfile();
    if (!input) ioerr(file);
    return input;
}

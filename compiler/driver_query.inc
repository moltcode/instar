// Cache only compiler-resolved records. The header describes every source in
// the resolved import graph, so edits to an imported file invalidate the graph.
static FILE *semantic_output;

void lm_semantic(const char *kind, const char *name, const char *owner, const char *type,
                 int line, int col, int start, int end) {
    if (!semantic_output || !*kind || !*name) return;
    const struct Origin *origin = source_origin(line);
    if (!origin || start < origin->offset || end > origin->offset + origin->length) return;
    fprintf(semantic_output, "%td\t%d\t%d\t%d\t%d\t%s\t%s\t%s\t%s\n",
            origin - files, line - origin->line, col, start - origin->offset, end - origin->offset,
            kind, name, owner, type);
}

static char *semantic_key(size_t *length) {
    char *key = NULL;
    FILE *out = open_memstream(&key, length);
    if (!out) ioerr("query");
    for (int i = -1; i < file_count; i++) {
        struct stat st;
        const char *file = i < 0 ? executable : files[i].file;
        if (stat(file, &st)) ioerr(file);
#ifdef __APPLE__
        struct timespec modified = st.st_mtimespec, changed = st.st_ctimespec;
#else
        struct timespec modified = st.st_mtim, changed = st.st_ctim;
#endif
        fprintf(out, "%zu:%s %s %d %ju %ju %jd %jd.%ld %jd.%ld\n", strlen(file), file,
                i < 0 ? "" : files[i].module, i < 0 ? 0 : files[i].owner, (uintmax_t)st.st_dev,
                (uintmax_t)st.st_ino, (intmax_t)st.st_size, (intmax_t)modified.tv_sec, modified.tv_nsec,
                (intmax_t)changed.tv_sec, changed.tv_nsec);
    }
    fputc('\n', out);
    if (fclose(out)) ioerr("query");
    return key;
}

static FILE *semantic_graph(const char *input) {
    char absolute[PATH_MAX], suffix[64], cache[PATH_MAX];
    if (!realpath(input, absolute)) ioerr(input);
    uint32_t hash = 2166136261U;
    for (const unsigned char *p = (const unsigned char *)absolute; *p; p++)
        hash = (hash ^ *p) * 16777619U;
    snprintf(suffix, sizeof suffix, "bin/query-%u", hash % 32);
    path(cache, root, suffix);
    size_t length;
    char *key = semantic_key(&length);
    FILE *graph = fopen(cache, "rb");
    if (graph) {
        char *actual = malloc(length);
        if (!actual) ioerr("query");
        bool hit = fread(actual, 1, length, graph) == length && !memcmp(actual, key, length);
        free(actual);
        if (hit) { free(key); return graph; }
        fclose(graph);
    }
    if (snprintf(tmp, sizeof tmp, "%s.XXXXXX", cache) >= (int)sizeof tmp) die("query cache path too long");
    int fd = mkstemp(tmp);
    graph = fd < 0 ? NULL : fdopen(fd, "w+b");
    if (!graph || fwrite(key, 1, length, graph) != length) ioerr("query cache");
    semantic_output = graph;
    FILE *out = fopen("/dev/null", "w");
    if (!out) ioerr("/dev/null");
    lm_collect_diagnostics = true;
    bool clean = translate(input, snapshot(input, NULL), out);
    fclose(out);
    semantic_output = NULL;
    if (!clean) exit(1);
    size_t after_length;
    char *after = semantic_key(&after_length);
    if (length != after_length || memcmp(key, after, length))
        die("source changed during query");
    free(after);
    free(key);
    if (fflush(graph) || fseek(graph, (long)length, SEEK_SET) || rename(tmp, cache)) ioerr("query cache");
    tmp[0] = 0;
    return graph;
}

struct SemanticRow {
    int file, line, col, start, end;
    char *record, *kind, *name, *owner, *type;
    bool selected;
};
static bool semantic_row(char *line, struct SemanticRow *row) {
    int n = 0;
    if (sscanf(line, "%d\t%d\t%d\t%d\t%d%n", &row->file, &row->line, &row->col, &row->start, &row->end, &n) != 5 ||
        line[n] != '\t' || row->file < 0 || row->file >= file_count) return false;
    row->record = line;
    char *s = line + n + 1;
    char **parts[] = {&row->kind, &row->name, &row->owner, &row->type};
    for (size_t i = 0; i < sizeof parts / sizeof *parts; i++) {
        *parts[i] = s;
        char *next = strchr(s, i == 3 ? '\n' : '\t');
        if (!next) return false;
        *next = 0;
        s = next + 1;
    }
    return true;
}

static const char *semantic_display(const char *name) {
    return !strncmp(name, "0::", 3) ? name + 3 : name;
}

static bool matches_symbol(const char *name, const char *target) {
    name = semantic_display(name);
    if (!*target || !strcmp(name, target)) return true;
    size_t n = strlen(name), t = strlen(target);
    return n > t + 2 && !strncmp(name + n - t - 2, "::", 2) && !strcmp(name + n - t, target);
}

static int semantic_order(const void *a, const void *b) {
    const struct SemanticRow *x = a, *y = b;
    if (x->file != y->file) return x->file - y->file;
    if (x->start != y->start) return x->start - y->start;
    int order = strcmp(x->kind, y->kind);
    if (!order) order = strcmp(x->name, y->name);
    if (!order) order = strcmp(x->owner, y->owner);
    if (!order) order = strcmp(x->type, y->type);
    return order;
}

enum QueryKind { Q_OUTLINE, Q_DEFS, Q_REFS, Q_CALLERS, Q_CALLEES, Q_TYPES, Q_EFFECTS, Q_IMPACT };
static bool semantic_use(const struct SemanticRow *row) {
    return !strcmp(row->kind, "call") || !strcmp(row->kind, "ref");
}

struct SemanticEdge {
    struct SemanticRow *row;
    const char *from, *to;
    bool expanded;
};

static int by_edge_origin(const void *a, const void *b) {
    return strcmp(((const struct SemanticEdge *)a)->from, ((const struct SemanticEdge *)b)->from);
}

static int first_edge(const struct SemanticEdge *edges, int count, const char *symbol) {
    int lo = 0, hi = count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (strcmp(edges[mid].from, symbol) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void semantic_walk(struct SemanticRow *rows, int count, enum QueryKind kind, const char *target) {
    if (!count) return;
    bool forward = kind == Q_EFFECTS;
    struct SemanticEdge *edges = calloc((size_t)count, sizeof *edges);
    const char **pending = calloc((size_t)count, sizeof *pending);
    if (!edges || !pending) ioerr("query");
    int edge_count = 0, pending_count = 0;
    for (int i = 0; i < count; i++) {
        struct SemanticRow *row = &rows[i];
        bool use = semantic_use(row);
        if (use || (forward && !strcmp(row->kind, "effect"))) {
            edges[edge_count++] = (struct SemanticEdge){row, forward ? row->owner : row->name,
                use ? (forward ? row->name : row->owner) : "", false};
        }
    }
    qsort(edges, edge_count, sizeof *edges, by_edge_origin);
    for (int i = 0; i < edge_count; i++)
        if ((!i || strcmp(edges[i - 1].from, edges[i].from)) && matches_symbol(edges[i].from, target))
            pending[pending_count++] = edges[i].from;
    // The visited flag belongs to the first entry for a symbol in the index.
    // Deduplicate at enqueue time so the worklist fits in the edge count.
    for (int i = 0; i < pending_count; i++) edges[first_edge(edges, edge_count, pending[i])].expanded = true;
    for (int i = 0; i < pending_count; i++) {
        const char *name = pending[i];
        for (int j = first_edge(edges, edge_count, name); j < edge_count && !strcmp(edges[j].from, name); j++) {
            struct SemanticEdge *edge = &edges[j];
            edge->row->selected = true;
            if (!*edge->to) continue;
            int next = first_edge(edges, edge_count, edge->to);
            if (next == edge_count || strcmp(edges[next].from, edge->to) || edges[next].expanded) continue;
            edges[next].expanded = true;
            pending[pending_count++] = edge->to;
        }
    }
    free(edges);
    free(pending);
}

static bool show_semantic(const struct SemanticRow *row, enum QueryKind kind, const char *target) {
    bool effect = !strcmp(row->kind, "effect"), call = !strcmp(row->kind, "call");
    bool use = semantic_use(row);
    bool symbol = matches_symbol(row->name, target);
    switch (kind) {
    case Q_OUTLINE:
        return !effect && !use && !files[row->file].owner &&
               strncmp(files[row->file].module, "std::", 5) && symbol;
    case Q_DEFS: return !effect && !use && symbol;
    case Q_REFS: return use && symbol;
    case Q_CALLERS: return call && symbol;
    case Q_CALLEES: return call && matches_symbol(row->owner, target);
    case Q_TYPES: return *row->type && !effect && !use && symbol;
    case Q_EFFECTS: return row->selected && effect;
    case Q_IMPACT: return row->selected && use;
    }
    return false;
}

static void print_semantic(const struct SemanticRow *row) {
    const struct Origin *origin = &files[row->file];
    if (!lm_json) {
        printf("%s:%d:%d: %s %s\n", origin->file, row->line, row->col, row->kind, semantic_display(row->name));
        return;
    }
    printf("{\"line\":%d,\"col\":%d,\"start_byte\":%d,\"end_byte\":%d",
           row->line, row->col, row->start, row->end);
    lm_json_optional(stdout, "file", origin->file);
    lm_json_optional(stdout, "module", origin->module);
    lm_json_optional(stdout, "kind", row->kind);
    lm_json_optional(stdout, "name", semantic_display(row->name));
    lm_json_optional(stdout, "owner", semantic_display(row->owner));
    lm_json_optional(stdout, "type", row->type);
    putchar('}');
}

static int driver_query(int argc, char **argv) {
    static const char *const kinds[] = {"outline", "defs", "refs", "callers", "callees", "types", "effects", "impact"};
    if (!argc) die("query requires a kind");
    int kind = 0;
    while (kind < (int)(sizeof kinds / sizeof *kinds) && strcmp(kinds[kind], argv[0])) kind++;
    if (kind == (int)(sizeof kinds / sizeof *kinds)) die("unknown query kind");
    const char *input = NULL, *target = NULL;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--json")) lm_json = 1;
        else if (!strcmp(arg, "--input") && i + 1 < argc && !input) input = argv[++i];
        else if (arg[0] != '-' && !input && !access(arg, F_OK)) input = arg;
        else if (arg[0] != '-' && !target) target = arg;
        else die("invalid query option");
    }
    if (!input) input = ".";
    if (!target) target = "";
    discover(input);
    FILE *graph = semantic_graph(input);
    struct SemanticRow *rows = NULL;
    int count = 0, capacity = 0;
    for (;;) {
        char *line = NULL;
        size_t space = 0;
        if (getline(&line, &space, graph) < 0) { free(line); break; }
        struct SemanticRow row = {0};
        if (!semantic_row(line, &row)) die("invalid query cache record");
        rows = discovery_grow(rows, count, &capacity, sizeof *rows);
        rows[count++] = row;
    }
    if (ferror(graph) || fclose(graph)) ioerr("query cache");
    if (count) qsort(rows, count, sizeof *rows, semantic_order);
    if (kind == Q_EFFECTS || kind == Q_IMPACT) semantic_walk(rows, count, kind, target);
    if (lm_json) putchar('[');
    bool first = true;
    for (int i = 0; i < count; i++) {
        if (i && !semantic_order(&rows[i - 1], &rows[i])) continue;
        if (!show_semantic(&rows[i], kind, target)) continue;
        if (!first && lm_json) putchar(',');
        print_semantic(&rows[i]);
        first = false;
    }
    if (lm_json) puts("]");
    for (int i = 0; i < count; i++) free(rows[i].record);
    free(rows);
    return 0;
}

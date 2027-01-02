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

enum QueryKind { Q_OUTLINE, Q_DEFS, Q_REFS, Q_CALLERS, Q_CALLEES, Q_TYPES, Q_EFFECTS, Q_IMPACT, Q_CONTEXT };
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
    if (!strncmp(row->kind, "ctx-", 4)) return false;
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
    case Q_CONTEXT: return false;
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

struct ContextIndex {
    struct SemanticEdge *edges;
    struct SemanticRow **signatures;
    const char **effects;
    int *pending;
    int edge_count, signature_count;
};

static int by_signature(const void *a, const void *b) {
    const struct SemanticRow *x = *(struct SemanticRow *const *)a, *y = *(struct SemanticRow *const *)b;
    int order = strcmp(x->name, y->name);
    return order ? order : semantic_order(x, y);
}

static struct ContextIndex context_index(struct SemanticRow *rows, int count) {
    struct ContextIndex index = {
        .edges = calloc((size_t)count, sizeof *index.edges),
        .signatures = calloc((size_t)count, sizeof *index.signatures),
        .effects = calloc((size_t)count, sizeof *index.effects),
        .pending = calloc((size_t)count, sizeof *index.pending),
    };
    if (!index.edges || !index.signatures || !index.effects || !index.pending) ioerr("query context");
    for (int i = 0; i < count; i++) {
        struct SemanticRow *row = &rows[i];
        if (!strcmp(row->kind, "ctx-signature")) {
            index.signatures[index.signature_count++] = row;
        } else if (semantic_use(row) || !strcmp(row->kind, "effect") || !strcmp(row->kind, "ctx-use")) {
            index.edges[index.edge_count++] = (struct SemanticEdge){
                .row = row, .from = row->owner, .to = semantic_use(row) ? row->name : "",
            };
        }
    }
    qsort(index.signatures, index.signature_count, sizeof *index.signatures, by_signature);
    qsort(index.edges, index.edge_count, sizeof *index.edges, by_edge_origin);
    return index;
}

static struct SemanticRow *context_find(const struct ContextIndex *index, const char *name, size_t length) {
    int lo = 0, hi = index->signature_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (strncmp(index->signatures[mid]->name, name, length) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo == index->signature_count) return NULL;
    struct SemanticRow *row = index->signatures[lo];
    return strlen(row->name) == length && !strncmp(row->name, name, length) ? row : NULL;
}

static void context_select(const struct ContextIndex *index, const char *name, size_t length) {
    struct SemanticRow *row = context_find(index, name, length);
    if (row) row->selected = true;
}

static bool context_is_callable(const struct SemanticRow *row) {
    return !strcmp(row->owner, "fn") || !strcmp(row->owner, "extern") || !strcmp(row->owner, "actor");
}

// Type identifiers are part of compiler-resolved signatures. A single colon
// separates names and types, while :: belongs to the qualified identifier.
static void context_types(const struct ContextIndex *index, const char *text) {
    static const char ident[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789'";
    while (*text) {
        size_t length = strspn(text, ident);
        if (!length) { text++; continue; }
        while (!strncmp(text + length, "::", 2) && strspn(text + length + 2, ident))
            length += 2 + strspn(text + length + 2, ident);
        struct SemanticRow *row = context_find(index, text, length);
        if (row && !context_is_callable(row)) row->selected = true;
        text += length;
    }
}

static int context_name_order(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool context_effects(struct ContextIndex *index, const char *symbol, bool native, const char *prefix) {
    int effects = 0, count = 0;
    if (native) index->effects[effects++] = "native call";
    int first = first_edge(index->edges, index->edge_count, symbol);
    if (first < index->edge_count && !strcmp(index->edges[first].from, symbol)) {
        index->edges[first].expanded = true;
        index->pending[count++] = first;
    }
    for (int i = 0; i < count; i++) {
        int at = index->pending[i];
        const char *name = index->edges[at].from;
        for (int j = at; j < index->edge_count && !strcmp(index->edges[j].from, name); j++) {
            const struct SemanticEdge *edge = &index->edges[j];
            if (!strcmp(edge->row->kind, "effect")) index->effects[effects++] = edge->row->name;
            if (!*edge->to) continue;
            int next = first_edge(index->edges, index->edge_count, edge->to);
            if (next == index->edge_count || strcmp(index->edges[next].from, edge->to) ||
                index->edges[next].expanded) continue;
            index->edges[next].expanded = true;
            index->pending[count++] = next;
        }
    }
    for (int i = 0; i < count; i++) index->edges[index->pending[i]].expanded = false;
    qsort(index->effects, effects, sizeof *index->effects, context_name_order);
    bool printed = false;
    for (int i = 0; i < effects; i++) {
        if (i && !strcmp(index->effects[i - 1], index->effects[i])) continue;
        printf("%s%s", printed ? "," : prefix, index->effects[i]);
        printed = true;
    }
    return printed;
}

static const struct SemanticRow *context_target(const struct SemanticRow *rows, int count,
                                                const char *target, const char *input) {
    struct stat st;
    if (stat(input, &st)) ioerr(input);
    bool exact = false, ambiguous = false;
    const struct SemanticRow *body = NULL;
    for (int i = 0; i < count; i++) {
        const struct SemanticRow *row = &rows[i];
        const struct Origin *origin = &files[row->file];
        if (S_ISREG(st.st_mode) && (origin->device != st.st_dev || origin->inode != st.st_ino)) continue;
        const char *name = *row->owner ? row->owner : row->name;
        if (strcmp(row->kind, "ctx-body") || !matches_symbol(name, target)) continue;
        bool precise = !strcmp(semantic_display(name), target);
        if (exact && !precise) continue;
        if (!body || (precise && !exact)) {
            body = row;
            exact = precise;
            ambiguous = false;
        } else if (semantic_order(body, row)) {
            ambiguous = true;
        }
    }
    if (ambiguous) die("ambiguous context function, use a qualified --symbol");
    if (!body) die("context function not found");
    return body;
}

static void print_context_signature(const char *signature) {
    for (const char *p = signature; *p; p++) {
        if (!strncmp(p, "0::", 3)) p += 2;
        else putchar(*p);
    }
}

static void print_context(struct SemanticRow *rows, int count, const char *target, const char *input,
                          const char *before, size_t before_length) {
    const struct SemanticRow *body = context_target(rows, count, target, input);
    const char *path = files[body->file].file;
    if (body->start < 0 || body->end <= body->start || body->end > MAX_SOURCE_BYTES)
        die("invalid context source span");
    FILE *in = source_input(path);
    if (!in || fseek(in, body->start, SEEK_SET)) ioerr(path);
    size_t length = (size_t)(body->end - body->start);
    char *source = malloc(length);
    if (!source) ioerr("query context");
    if (fread(source, 1, length, in) != length || fclose(in)) ioerr(path);
    size_t after_length;
    char *after = semantic_key(&after_length);
    if (after_length != before_length || memcmp(before, after, after_length))
        die("source changed during query");
    free(after);

    struct ContextIndex index = context_index(rows, count);
    struct SemanticRow *signature = context_find(&index, body->name, strlen(body->name));
    if (signature) context_types(&index, signature->type);
    for (int i = first_edge(index.edges, index.edge_count, body->name);
         i < index.edge_count && !strcmp(index.edges[i].from, body->name); i++) {
        const struct SemanticRow *row = index.edges[i].row;
        if (!strcmp(row->kind, "effect")) continue;
        context_select(&index, row->name, strcspn(row->name, "."));
        context_types(&index, row->type);
    }
    for (int i = 0; i < index.signature_count; i++)
        if (index.signatures[i]->selected && context_is_callable(index.signatures[i]))
            context_types(&index, index.signatures[i]->type);

    if (fwrite(source, 1, length, stdout) != length) ioerr("query context");
    free(source);
    putchar('\n');
    if (context_effects(&index, body->name, false, "! ")) putchar('\n');
    for (int i = 0; i < index.signature_count; i++) {
        const struct SemanticRow *row = index.signatures[i];
        if (!row->selected || !strcmp(row->name, body->name)) continue;
        print_context_signature(row->type);
        if (context_is_callable(row)) context_effects(&index, row->name, !strcmp(row->owner, "extern"), " ! ");
        putchar('\n');
    }
    free(index.edges);
    free(index.signatures);
    free(index.effects);
    free(index.pending);
}

static const char *context_scope(const char *input, char *scope) {
    if (directory(input)) return input;
    if (!realpath(input, scope)) ioerr(input);
    parent(scope);
    if (!strcmp(leaf(scope), "src")) return scope;
    if (!strcmp(leaf(scope), "tests")) {
        parent(scope);
        char source[PATH_MAX];
        path(source, scope, "src");
        if (directory(source)) return scope;
    }
    return input;
}

static int driver_query(int argc, char **argv) {
    static const char *const kinds[] = {"outline", "defs", "refs", "callers", "callees", "types", "effects", "impact", "context"};
    if (!argc) die("query requires a kind");
    int kind = 0;
    while (kind < (int)(sizeof kinds / sizeof *kinds) && strcmp(kinds[kind], argv[0])) kind++;
    if (kind == (int)(sizeof kinds / sizeof *kinds)) die("unknown query kind");
    const char *input = NULL, *target = NULL;
    bool dense = false;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--json")) lm_json = 1;
        else if (kind == Q_CONTEXT && !strcmp(arg, "--dense")) dense = true;
        else if (kind == Q_CONTEXT && !strcmp(arg, "--symbol") && i + 1 < argc && !target) target = argv[++i];
        else if (!strcmp(arg, "--input") && i + 1 < argc && !input) input = argv[++i];
        else if (arg[0] != '-' && !input && !access(arg, F_OK)) input = arg;
        else if (kind != Q_CONTEXT && arg[0] != '-' && !target) target = arg;
        else die("invalid query option");
    }
    if (!input) input = ".";
    if (!target) target = "";
    if (kind == Q_CONTEXT && (!dense || !*target || *target == '-' || lm_json))
        die("use query context INPUT --symbol FUNCTION --dense");
    char scope[PATH_MAX];
    const char *graph_input = kind == Q_CONTEXT ? context_scope(input, scope) : input;
    discover(graph_input);
    size_t before_length = 0;
    char *before = kind == Q_CONTEXT ? semantic_key(&before_length) : NULL;
    FILE *graph = semantic_graph(graph_input);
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
    if (kind == Q_CONTEXT) {
        print_context(rows, count, target, input, before, before_length);
    } else {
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
    }
    free(before);
    for (int i = 0; i < count; i++) free(rows[i].record);
    free(rows);
    return 0;
}

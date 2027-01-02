// Each runtime section names the functions it supplies and the sections it uses.
// Select sections after the shared compiler has discarded unreachable functions.
struct JsSection {
    char *names;
    char *needs;
    char *body;
    bool live;
};

static bool js_ident(int ch) {
    return isalnum((unsigned char)ch) || ch == '_' || ch == '$';
}

static void js_reference(struct JsSection *sections, int count, const char *name, size_t len) {
    for (int i = 0; i < count; i++) {
        const char *word = sections[i].names;
        while (*word) {
            size_t n = strcspn(word, " ");
            if (n == len && !memcmp(word, name, n)) {
                sections[i].live = true;
                return;
            }
            word += n;
            if (*word) word++;
        }
    }
    if (len >= 2 && (name[0] == 'B' || name[0] == 'X') && name[1] == '_') {
        fprintf(stderr, "instar: --target js does not support %.*s\n", (int)(len - 2), name + 2);
        exit(2);
    }
}

static void js_references(struct JsSection *sections, int count, const char *code) {
    while (*code) {
        // The emitter uses double-quoted literals, also for record keys.
        if (*code == '"') {
            while (*++code && *code != '"') {
                if (*code == '\\' && code[1]) code++;
            }
            if (*code) code++;
        } else if (js_ident(*code)) {
            const char *start = code++;
            while (js_ident(*code)) code++;
            js_reference(sections, count, start, (size_t)(code - start));
        } else code++;
    }
}

static bool js_layout_space(char left, char right) {
    const char *punctuation = "(){}[],:;";
    const char *operators = "=+-*%<>!?&|";
    return strchr(punctuation, left) || strchr(punctuation, right) ||
           (js_ident(left) && strchr(operators, right)) ||
           (js_ident(right) && strchr(operators, left));
}

static void js_write_section(FILE *out, const char *body) {
    while (*body) {
        body += strspn(body, " \t");
        const char *end = body + strcspn(body, "\n");
        // Regex, templates and comments keep their interior whitespace.
        bool raw = memchr(body, '/', (size_t)(end - body)) ||
                   memchr(body, '`', (size_t)(end - body));
        char quote = 0;
        for (const char *p = body; p < end; p++) {
            if (!raw && !quote && (*p == ' ' || *p == '\t')) {
                const char *next = p + strspn(p, " \t");
                if (next == end || js_layout_space(p[-1], *next)) {
                    p = next - 1;
                    continue;
                }
            }
            if (fputc(*p, out) == EOF) ioerr("generated JS");
            if (raw) continue;
            if (quote && *p == '\\' && p + 1 < end) {
                if (fputc(*++p, out) == EOF) ioerr("generated JS");
            } else if (*p == quote) {
                quote = 0;
            } else if (!quote && (*p == '"' || *p == '\'')) {
                quote = *p;
            }
        }
        if (end != body && fputc('\n', out) == EOF) ioerr("generated JS");
        body = *end ? end + 1 : end;
    }
}

static void js_runtime(FILE *code, FILE *out) {
    char file[PATH_MAX];
    path(file, root, "compiler/js_runtime.mjs");
    FILE *in = fopen(file, "rb");
    if (!in) ioerr(file);
    char *source = NULL;
    size_t size = 0;
    if (getdelim(&source, &size, 0, in) < 0 || fclose(in)) ioerr(file);
    struct JsSection *sections = NULL;
    int count = 0, capacity = 0;
    char *section = strstr(source, "// @ ");
    while (section) {
        char *names = section + 5;
        char *body = strchr(names, '\n');
        if (!body) die("invalid JS runtime section");
        sections = discovery_grow(sections, count, &capacity, sizeof *sections);
        *body++ = 0;
        char *needs = strstr(names, " : ");
        if (needs) {
            *needs = 0;
            needs += 3;
        }
        section = strstr(body, "\n// @ ");
        if (section) *section++ = 0;
        sections[count++] = (struct JsSection){names, needs, body, false};
    }
    if (!count) die("missing JS runtime sections");

    rewind(code);
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, code) >= 0) js_references(sections, count, line);
    if (ferror(code)) ioerr("generated JS");

    bool changed;
    do {
        changed = false;
        for (int i = 0; i < count; i++) {
            if (!sections[i].live || !sections[i].needs) continue;
            js_references(sections, count, sections[i].needs);
            sections[i].needs = NULL;
            changed = true;
        }
    } while (changed);

    fputs("// Instar ES2022 runtime\n", out);
    for (int i = 0; i < count; i++) {
        if (sections[i].live) js_write_section(out, sections[i].body);
    }
    fputs("// Instar program\n", out);
    rewind(code);
    while (getline(&line, &cap, code) >= 0) {
        if (fputs(line, out) == EOF) ioerr("generated JS");
    }
    if (ferror(code) || fflush(out)) ioerr("generated JS");
    free(sections);
    free(source);
    free(line);
}

static void javascript(const char *file, bool build) {
    FILE *code = tmpfile();
    if (!code) ioerr("generated JS");
    if (!translate(file, snapshot(file, NULL), code)) {
        fclose(code);
        return;
    }
    FILE *out = stdout;
    if (build) {
        const char *dest = output ? output : "a.mjs";
        protect_output(dest, 0);
        char name[PATH_MAX];
        if (snprintf(name, sizeof name, "%s.XXXXXX", dest) >= (int)sizeof name) die("output path too long");
        int fd = mkstemp(name);
        if (fd < 0) ioerr(dest);
        strcpy(tmp, name);
        out = fdopen(fd, "wb");
        if (!out) ioerr(dest);
        js_runtime(code, out);
        if (fclose(out) || rename(tmp, dest)) ioerr(dest);
        tmp[0] = 0;
    } else js_runtime(code, out);
    if (fclose(code)) ioerr("generated JS");
}

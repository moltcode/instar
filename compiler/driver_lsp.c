#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "driver_lsp.h"
#include "driver_fmt.h"
#include "driver_internal.h"
#include "diagnostic.h"
#include "value.h"
#include <ctype.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

// The shared JSON decoder accepts bodies up to 4 MiB.
enum { MAX_BODY = 4 << 20, MAX_HEADER = 8192 };
static struct LspDocument *documents;

const struct LspDocument *instar_lsp_documents(void) {
    return documents;
}

static struct LspDocument *by_path(const char *file) {
    for (struct LspDocument *doc = documents; doc; doc = doc->next)
        if (!strcmp(doc->path, file)) return doc;
    return NULL;
}

const struct LspDocument *instar_lsp_document(const char *file) {
    if (!documents) return NULL;
    struct LspDocument *doc = by_path(file);
    if (doc) return doc;
    char full[PATH_MAX];
    return realpath(file, full) ? by_path(full) : NULL;
}

static char *copy(const char *text) {
    char *result = strdup(text);
    if (!result) ioerr("strdup");
    return result;
}

static const char *string(V value) {
    if (!is_tag(value, "Text")) return NULL;
    V text = at(value, 0);
    const char *s = str(text);
    return strlen(s) == (size_t)size(text) ? s : NULL;
}

static const char *prop(V object, const char *key) {
    return string(lm_json_member(object, key));
}

static long long number(V value) {
    return is_tag(value, "Integer") ? (long long)at(value, 0).i : -1;
}

static V decode(const char *body, size_t length) {
    V result = lm_json_decode(literal(body, length));
    return is_tag(result, "Ok") ? at(result, 0) : VUNIT;
}

static char *read_message(size_t *length) {
    char header[MAX_HEADER];
    size_t consumed = 0, bytes = 0;
    bool have_length = false, complete = false;
    while (fgets(header, sizeof header, stdin)) {
        size_t n = strlen(header);
        consumed += n;
        if (!n || header[n - 1] != '\n' || consumed > MAX_HEADER) return NULL;
        if (!strcmp(header, "\r\n") || !strcmp(header, "\n")) {
            complete = true;
            break;
        }
        static const char key[] = "Content-Length:";
        if (strncasecmp(header, key, sizeof key - 1)) continue;
        const char *p = header + sizeof key - 1;
        while (*p == ' ' || *p == '\t') p++;
        if (have_length || !isdigit((unsigned char)*p)) return NULL;
        char *end;
        errno = 0;
        unsigned long count = strtoul(p, &end, 10);
        if (errno || count > MAX_BODY) return NULL;
        while (isspace((unsigned char)*end)) end++;
        if (*end) return NULL;
        bytes = count;
        have_length = true;
    }
    if (!complete || !have_length) return NULL;
    char *body = malloc(bytes + 1);
    if (!body) ioerr("malloc");
    if (fread(body, 1, bytes, stdin) != bytes) {
        free(body);
        return NULL;
    }
    body[bytes] = 0;
    *length = bytes;
    return body;
}

struct Message {
    FILE *out;
    char *body;
    size_t length;
};

static void message_open(struct Message *msg) {
    msg->out = open_memstream(&msg->body, &msg->length);
    if (!msg->out) ioerr("open_memstream");
    fputs("{\"jsonrpc\":\"2.0\",", msg->out);
}

static void message_send(struct Message *msg) {
    fputc('}', msg->out);
    if (fclose(msg->out)) ioerr("open_memstream");
    printf("Content-Length: %zu\r\n\r\n", msg->length);
    if (fwrite(msg->body, 1, msg->length, stdout) != msg->length || fflush(stdout))
        ioerr("stdout");
    free(msg->body);
}

static void response_open(struct Message *msg, V id) {
    message_open(msg);
    fputs("\"id\":", msg->out);
    if (is_tag(id, "Integer")) fprintf(msg->out, "%lld", number(id));
    else if (string(id)) lm_quote_json(msg->out, string(id));
    else fputs("null", msg->out);
}

static void result(V id, const char *json) {
    struct Message msg;
    response_open(&msg, id);
    fprintf(msg.out, ",\"result\":%s", json);
    message_send(&msg);
}

static void rpc_error(V id, int code, const char *text) {
    struct Message msg;
    response_open(&msg, id);
    fprintf(msg.out, ",\"error\":{\"code\":%d,\"message\":", code);
    lm_quote_json(msg.out, text);
    fputc('}', msg.out);
    message_send(&msg);
}

static int hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (unsigned char)tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool resolve_uri(const char *uri, char *full, bool source) {
    if (!uri || strncmp(uri, "file://", 7)) return false;
    const char *p = uri + 7;
    if (!strncmp(p, "localhost/", 10)) p += 9;
    if (*p != '/') return false;
    char decoded[PATH_MAX];
    size_t n = 0;
    while (*p) {
        unsigned char c = (unsigned char)*p++;
        if (c == '?' || c == '#') return false;
        if (c == '%') {
            if (!p[0] || !p[1]) return false;
            int a = hex((unsigned char)p[0]), b = hex((unsigned char)p[1]);
            if (a < 0 || b < 0) return false;
            c = (unsigned char)(16 * a + b);
            p += 2;
        }
        if (!c || n == sizeof decoded - 1) return false;
        decoded[n++] = (char)c;
    }
    decoded[n] = 0;
    if (source && !ends(decoded, ".ins")) return false;
    if (realpath(decoded, full)) return true;
    if (!source) return false;
    char *slash = strrchr(decoded, '/');
    char folder[PATH_MAX], base[PATH_MAX];
    memcpy(folder, decoded, (size_t)(slash - decoded) + 1);
    folder[slash - decoded + 1] = 0;
    if (!realpath(folder, base)) return false;
    return snprintf(full, PATH_MAX, "%s%s%s", base, !strcmp(base, "/") ? "" : "/", slash + 1) < PATH_MAX;
}

static bool file_uri(const char *uri, char *full) {
    return resolve_uri(uri, full, true);
}

static void write_uri(FILE *out, const char *file) {
    const struct LspDocument *doc = instar_lsp_document(file);
    if (doc) {
        lm_quote_json(out, doc->uri);
        return;
    }
    char full[PATH_MAX];
    if (realpath(file, full)) file = full;
    fputs("\"file://", out);
    for (const unsigned char *p = (const unsigned char *)file; *p; p++)
        if ((*p < 128 && isalnum(*p)) || strchr("/-_.~", *p)) fputc(*p, out);
        else fprintf(out, "%%%02X", *p);
    fputc('"', out);
}

struct Position { size_t line, character; };

static size_t utf16_width(unsigned char byte) {
    if ((byte & 192) == 128) return 0;
    return byte >= 240 ? 2 : 1;
}

static struct Position position(const char *text, size_t offset) {
    struct Position p = {0};
    for (size_t i = 0; i < offset; i++) {
        if (text[i] == '\n') { p.line++; p.character = 0; }
        else if (text[i] != '\r') p.character += utf16_width((unsigned char)text[i]);
    }
    return p;
}

static size_t line_start(const char *text, size_t length, size_t line) {
    size_t i = 0;
    while (line && i < length)
        if (text[i++] == '\n') line--;
    return i;
}

static size_t line_end(const char *text, size_t length, size_t from) {
    size_t end = from;
    while (end < length && text[end] != '\n' && text[end] != '\r') end++;
    return end;
}

static size_t offset(const struct LspDocument *doc, V pos) {
    long long line = number(lm_json_member(pos, "line"));
    long long character = number(lm_json_member(pos, "character"));
    if (line < 0 || character < 0) return doc->length;
    size_t i = line_start(doc->text, doc->length, (size_t)line);
    size_t end = line_end(doc->text, doc->length, i);
    while (i < end && character > 0) {
        character -= (long long)utf16_width((unsigned char)doc->text[i++]);
        while (i < end && !utf16_width((unsigned char)doc->text[i])) i++;
    }
    return i;
}

static void range(FILE *out, const char *text, size_t start, size_t end) {
    struct Position a = position(text, start), b = position(text, end);
    fprintf(out, "{\"start\":{\"line\":%zu,\"character\":%zu},"
                 "\"end\":{\"line\":%zu,\"character\":%zu}}",
            a.line, a.character, b.line, b.character);
}

static FILE *worker(enum LspJob job, const char *file, const char *query) {
    FILE *out = tmpfile();
    if (!out) ioerr("tmpfile");
    pid_t pid = fork();
    if (pid < 0) ioerr("fork");
    if (!pid) {
        int fd = fileno(out);
        if (dup2(fd, job == LSP_CHECK ? STDERR_FILENO : STDOUT_FILENO) < 0) _exit(2);
        instar_lsp_worker(job, file, query);
        fflush(NULL);
        _exit(0);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) ioerr("waitpid");
    rewind(out);
    return out;
}

static bool row_range(V row, const struct LspDocument *doc, size_t *start, size_t *end) {
    long long a = number(lm_json_member(row, "start")), b = number(lm_json_member(row, "end"));
    if (a < 0 || b < a || (unsigned long long)b > doc->length) return false;
    *start = (size_t)a;
    *end = (size_t)b;
    return true;
}

static void diagnostic(FILE *out, V row, const struct LspDocument *doc, size_t start, size_t end) {
    fputs("{\"severity\":1,\"source\":\"instar\",\"range\":", out);
    range(out, doc->text, start, end);
    fputs(",\"code\":", out);
    lm_quote_json(out, prop(row, "code"));
    fputs(",\"message\":", out);
    lm_quote_json(out, prop(row, "message"));
    fputc('}', out);
}

static void quick_fix(FILE *out, V row, const struct LspDocument *doc,
                      size_t start, size_t end, size_t edit_start, size_t edit_end) {
    V fix = lm_json_member(row, "fix");
    fputs("{\"kind\":\"quickfix\",\"title\":", out);
    lm_quote_json(out, prop(fix, "description"));
    fputs(",\"diagnostics\":[", out);
    diagnostic(out, row, doc, start, end);
    fputs("],\"edit\":{\"changes\":{", out);
    lm_quote_json(out, doc->uri);
    fputs(":[{\"range\":", out);
    range(out, doc->text, edit_start, edit_end);
    fputs(",\"newText\":", out);
    lm_quote_json(out, prop(fix, "replacement"));
    fputs("}]}}}", out);
}

static void diagnostic_rows(FILE *out, const struct LspDocument *doc, bool actions,
                            size_t low, size_t high) {
    FILE *rows = worker(LSP_CHECK, doc->path, NULL);
    char *line = NULL;
    size_t capacity = 0;
    ssize_t length;
    bool first = true;
    while ((length = getline(&line, &capacity, rows)) >= 0) {
        lm_poll();
        V row = decode(line, (size_t)length);
        const char *file = prop(row, "file");
        if (!file || instar_lsp_document(file) != doc || !prop(row, "code") ||
            !prop(row, "message")) continue;
        size_t start, end, edit_start, edit_end;
        if (!strcmp(prop(row, "code"), "L200") || !row_range(row, doc, &start, &end)) {
            long long line_number = number(lm_json_member(row, "line"));
            if (line_number < 1) continue;
            start = end = line_start(doc->text, doc->length, (size_t)(line_number - 1));
        }
        V fix = lm_json_member(row, "fix");
        if (actions && (start > high || end < low || !prop(fix, "description") ||
                        !prop(fix, "replacement") || !row_range(fix, doc, &edit_start, &edit_end)))
            continue;
        if (!first) fputc(',', out);
        if (actions) quick_fix(out, row, doc, start, end, edit_start, edit_end);
        else diagnostic(out, row, doc, start, end);
        first = false;
    }
    free(line);
    fclose(rows);
}

static void publish(const struct LspDocument *doc, bool closing) {
    struct Message msg;
    message_open(&msg);
    fprintf(msg.out, "\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"version\":%lld,\"uri\":",
            doc->version);
    lm_quote_json(msg.out, doc->uri);
    fputs(",\"diagnostics\":[", msg.out);
    if (!closing) diagnostic_rows(msg.out, doc, false, 0, 0);
    fputs("]}", msg.out);
    message_send(&msg);
}

static void forget(struct LspDocument *doc) {
    struct LspDocument **next = &documents;
    while (*next != doc) next = &(*next)->next;
    *next = doc->next;
    free(doc->path);
    free(doc->uri);
    free(doc->text);
    free(doc);
}

static const char *change_text(V params) {
    V changes = lm_json_member(params, "contentChanges");
    if (!is_tag(changes, "Array")) return NULL;
    V entries = at(changes, 0);
    if (size(entries) != 1) return NULL;
    V change = at(entries, 0);
    return lm_json_member(change, "range").kind ? NULL : prop(change, "text");
}

static void update_document(const char *method, V params) {
    V item = lm_json_member(params, "textDocument");
    const char *uri = prop(item, "uri");
    char path[PATH_MAX];
    if (!file_uri(uri, path)) return;
    struct LspDocument *doc = by_path(path);
    if (!strcmp(method, "textDocument/didClose")) {
        if (!doc) return;
        publish(doc, true);
        forget(doc);
    } else {
        bool opening = !strcmp(method, "textDocument/didOpen");
        const char *text = opening ? prop(item, "text") : change_text(params);
        V version = lm_json_member(item, "version");
        if (!text || !is_tag(version, "Integer") || (!doc && !opening)) return;
        if (!doc) {
            doc = calloc(1, sizeof *doc);
            if (!doc) ioerr("calloc");
            doc->path = copy(path);
            doc->uri = copy(uri);
            doc->next = documents;
            documents = doc;
        } else if (!opening && number(version) <= doc->version) return;
        free(doc->text);
        doc->text = copy(text);
        doc->length = strlen(text);
        doc->version = number(version);
    }
    // An unsaved edit in a dependency can change diagnostics in another tab.
    for (doc = documents; doc; doc = doc->next) publish(doc, false);
}

static void formatting(V id, const struct LspDocument *doc) {
    size_t size;
    char *formatted = instar_format_source(doc->text, &size);
    if (!formatted) { rpc_error(id, -32602, "Cannot format an unterminated string"); return; }
    if (size == doc->length && !memcmp(formatted, doc->text, size)) result(id, "[]");
    else {
        struct Message msg;
        response_open(&msg, id);
        fputs(",\"result\":[{\"range\":", msg.out);
        range(msg.out, doc->text, 0, doc->length);
        fputs(",\"newText\":", msg.out);
        lm_quote_json(msg.out, formatted);
        fputs("}]", msg.out);
        message_send(&msg);
    }
    free(formatted);
}

static bool identifier_byte(unsigned char c) {
    return isalnum(c) || c == '_';
}

static char *symbol_query(const struct LspDocument *doc, size_t cursor) {
    const char *text = doc->text;
    size_t start = cursor, end = cursor;
    while (start && identifier_byte((unsigned char)text[start - 1])) start--;
    while (end < doc->length && identifier_byte((unsigned char)text[end])) end++;
    if (start == end) return NULL;
    while (start >= 3 && text[start - 1] == ':' && text[start - 2] == ':' &&
           identifier_byte((unsigned char)text[start - 3])) {
        start -= 3;
        while (start && identifier_byte((unsigned char)text[start - 1])) start--;
    }
    while (doc->length - end >= 3 && text[end] == ':' && text[end + 1] == ':' &&
           identifier_byte((unsigned char)text[end + 2])) {
        end += 3;
        while (end < doc->length && identifier_byte((unsigned char)text[end])) end++;
    }
    char *query = strndup(text + start, end - start);
    if (!query) ioerr("strndup");
    return query;
}

struct Symbol {
    char *file, *name;
    size_t line, column;
    int score;
};

static struct Symbol lookup_symbol(const struct LspDocument *doc, const char *query, size_t cursor) {
    struct Symbol best = {0};
    FILE *rows = worker(LSP_FIND, doc->path, query);
    char *line = NULL;
    size_t capacity = 0;
    ssize_t length;
    size_t use_line = position(doc->text, cursor).line + 1;
    while ((length = getline(&line, &capacity, rows)) >= 0) {
        lm_poll();
        V row = decode(line, (size_t)length);
        const char *name = prop(row, "name"), *kind = prop(row, "kind"), *file = prop(row, "file");
        if (!name || !kind || !file || strcmp(name, query)) continue;
        long long line_number = number(lm_json_member(row, "line")), column = number(lm_json_member(row, "column"));
        if (line_number < 1 || column < 1) continue;
        bool same = instar_lsp_document(file) == doc;
        bool local = !strcmp(kind, "let") || !strcmp(kind, "var");
        bool declaration = !strcmp(kind, "fn") || !strcmp(kind, "actor") || !strcmp(kind, "type") ||
                           !strcmp(kind, "struct") || !strcmp(kind, "service") || !strcmp(kind, "variant");
        int score = same ? 2 : 1;
        if (local) {
            if (!same || (size_t)line_number > use_line) continue;
            score = 3;
        } else if (!declaration) continue;
        if (score < best.score || (score == best.score && (!local || (size_t)line_number < best.line))) continue;
        free(best.file);
        free(best.name);
        best = (struct Symbol){copy(file), copy(name), (size_t)line_number, (size_t)column, score};
    }
    free(line);
    fclose(rows);
    return best;
}

static char *read_source(const char *file) {
    const struct LspDocument *doc = instar_lsp_document(file);
    if (doc) return copy(doc->text);
    FILE *in = fopen(file, "rb");
    if (!in) return NULL;
    long length;
    char *text = NULL;
    if (!fseek(in, 0, SEEK_END) && (length = ftell(in)) >= 0 && length <= (256L << 20) &&
        !fseek(in, 0, SEEK_SET)) {
        text = malloc((size_t)length + 1);
        if (!text) ioerr("malloc");
        if (fread(text, 1, (size_t)length, in) != (size_t)length) { free(text); text = NULL; }
        else text[length] = 0;
    }
    fclose(in);
    return text;
}

static void symbol_result(V id, const struct LspDocument *doc, V params, bool hover) {
    size_t cursor = offset(doc, lm_json_member(params, "position"));
    char *query = symbol_query(doc, cursor);
    if (!query) { result(id, "null"); return; }
    struct Symbol symbol = lookup_symbol(doc, query, cursor);
    char *source = symbol.file ? read_source(symbol.file) : NULL;
    if (!source) result(id, "null");
    else {
        size_t length = strlen(source), start = line_start(source, length, symbol.line - 1);
        size_t end = line_end(source, length, start);
        struct Message msg;
        response_open(&msg, id);
        if (hover) {
            source[end] = 0;
            while (isspace((unsigned char)source[start])) start++;
            fputs(",\"result\":{\"contents\":{\"kind\":\"plaintext\",\"value\":", msg.out);
            lm_quote_json(msg.out, source + start);
            fputs("}}", msg.out);
        } else {
            fputs(",\"result\":{\"uri\":", msg.out);
            write_uri(msg.out, symbol.file);
            fputs(",\"range\":", msg.out);
            start += symbol.column - 1 > end - start ? end - start : symbol.column - 1;
            size_t stop = start;
            while (stop < end) {
                if (identifier_byte((unsigned char)source[stop])) stop++;
                else if (end - stop >= 3 && source[stop] == ':' && source[stop + 1] == ':' &&
                         identifier_byte((unsigned char)source[stop + 2])) stop += 2;
                else break;
            }
            range(msg.out, source, start, stop);
            fputc('}', msg.out);
        }
        message_send(&msg);
    }
    free(source);
    free(symbol.file);
    free(symbol.name);
    free(query);
}

/*
 * The compiler's find index supplies declaration locations to hover/definition.
 * Editor queries also need lexical scopes, unfinished calls, and individual
 * identifier spans. Keep an overlay of those details over the workspace files.
 */
enum { COMPLETION_LIMIT = 100, NAME_LIMIT = 512 };
static char **workspace_roots;
static size_t workspace_count;
static char stdlib_dir[PATH_MAX];

enum NameKind { LOCAL, FUNCTION, TYPE, FIELD, METHOD, VARIANT };
struct Token {
    size_t start, end, line, indent, parent, close;
    bool word, first;
};
struct Source {
    char *file, *text;
    char module[NAME_LIMIT];
    bool explicit_exports, standard;
    struct Token *tokens;
    size_t count, capacity;
    struct Source *next;
};
struct Name {
    const struct Source *source;
    size_t token, begin, end, params, result;
    enum NameKind kind;
    bool exported;
    char *name, *owner, *type;
};
struct Index {
    struct Source *sources;
    struct Name *names;
    size_t count, capacity;
};

static void *grow(void *items, size_t *capacity, size_t width) {
    *capacity = *capacity ? *capacity * 2 : 64;
    void *next = realloc(items, *capacity * width);
    if (!next) ioerr("realloc");
    return next;
}

static char *slice(const char *text, size_t length) {
    char *s = strndup(text, length);
    if (!s) ioerr("strndup");
    return s;
}

static bool token_is(const struct Source *s, size_t i, const char *value) {
    if (i >= s->count) return false;
    struct Token t = s->tokens[i];
    return t.end - t.start == strlen(value) && !memcmp(s->text + t.start, value, t.end - t.start);
}

static bool word(const struct Source *s, size_t i) {
    return i < s->count && s->tokens[i].word;
}

static char *token_text(const struct Source *s, size_t first, size_t last) {
    return slice(s->text + s->tokens[first].start, s->tokens[last].end - s->tokens[first].start);
}

static void lex_source(struct Source *s) {
    const char *text = s->text;
    size_t parent = SIZE_MAX, interpolation = SIZE_MAX, line = 0, column = 0, indent = 0;
    bool resume_string = false;
    bool first = true;
    for (size_t i = 0; text[i];) {
        unsigned char c = (unsigned char)text[i];
        if (!resume_string && c == '\n') { line++; column = 0; first = true; i++; continue; }
        if (!resume_string && isspace(c)) { column++; i++; continue; }
        if (!resume_string && c == '/' && text[i + 1] == '/') {
            while (text[i] && text[i] != '\n') i++;
            continue;
        }
        size_t start = i++, token_line = line;
        if (first) indent = column;
        bool identifier = !resume_string && (isalpha(c) || c == '_');
        bool enters_interpolation = false;
        if (resume_string || (c == '"' && interpolation == SIZE_MAX)) {
            if (resume_string) i = start;
            c = '"';
            resume_string = false;
            while (text[i] && text[i] != '"') {
                if (text[i] == '{' && text[i + 1] != '{') {
                    enters_interpolation = true;
                    break;
                }
                if (text[i + 1] && (text[i] == '\\' || (text[i] == '{' && text[i + 1] == '{'))) i++;
                if (text[i++] == '\n') line++;
            }
            if (text[i] == '"') i++;
        } else if (identifier || isdigit(c)) {
            while (identifier_byte((unsigned char)text[i])) i++;
        } else if (interpolation != SIZE_MAX && c == '\\' && text[i] == '"') {
            i++;
            while (text[i] && (text[i] != '\\' || text[i + 1] != '"')) i++;
            if (text[i]) i += 2;
        } else if (c == ':' && text[i] == ':') i++;
        else if (c == '-' && text[i] == '>') i++;
        else if (c == '=' && text[i] == '>') i++;
        else if ((c == '<' || c == '>' || c == '=' || c == '!') && text[i] == '=') i++;
        if (enters_interpolation && i == start) {
            c = '{';
            i++;
        }
        if (s->count == s->capacity)
            s->tokens = grow(s->tokens, &s->capacity, sizeof *s->tokens);
        size_t index = s->count++;
        s->tokens[index] = (struct Token){start, i, token_line, indent, parent, SIZE_MAX, identifier, first};
        if (strchr("({[", c)) parent = index;
        else if (parent != SIZE_MAX) {
            char open = text[s->tokens[parent].start];
            if ((open == '(' && c == ')') || (open == '{' && c == '}') || (open == '[' && c == ']')) {
                s->tokens[parent].close = index;
                if (parent == interpolation) {
                    interpolation = SIZE_MAX;
                    resume_string = true;
                }
                parent = s->tokens[parent].parent;
            }
        }
        if (enters_interpolation) {
            if (c == '{') interpolation = index;
            else {
                if (s->count == s->capacity)
                    s->tokens = grow(s->tokens, &s->capacity, sizeof *s->tokens);
                interpolation = s->count++;
                s->tokens[interpolation] =
                    (struct Token){i, i + 1, line, indent, parent, SIZE_MAX, false, false};
                parent = interpolation;
                i++;
            }
        }
        first = false;
        column += i - start;
    }
}

static size_t qualified_end(const struct Source *s, size_t i) {
    while (token_is(s, i + 1, "::") && word(s, i + 2)) i += 2;
    return i;
}

static size_t qualified_start(const struct Source *s, size_t i) {
    while (i >= 2 && token_is(s, i - 1, "::") && word(s, i - 2)) i -= 2;
    return i;
}

static size_t after_angles(const struct Source *s, size_t i) {
    if (!token_is(s, i, "<")) return i;
    size_t depth = 1;
    for (size_t j = i + 1; j < s->count; j++) {
        if (token_is(s, j, "<")) depth++;
        else if (token_is(s, j, ">") && --depth == 0) return j + 1;
        else if (token_is(s, j, ";") || token_is(s, j, "{")) break;
    }
    return i;
}

static size_t layout_end(const struct Source *s, size_t i, size_t limit) {
    size_t end = i + 1;
    while (end < limit) {
        struct Token t = s->tokens[end];
        if (t.first && t.indent <= s->tokens[i].indent && t.parent == s->tokens[i].parent) break;
        end++;
    }
    return end;
}

static size_t block_end(const struct Source *s, size_t i, size_t limit) {
    size_t end = layout_end(s, i, limit);
    size_t parent = s->tokens[i].parent;
    for (size_t j = i + 1; j < end; j++) {
        if (s->tokens[j].parent == parent && token_is(s, j, "{")) {
            size_t close = s->tokens[j].close;
            return close < end ? close + 1 : end;
        }
    }
    return end;
}

static const char *bare_name(const char *name) {
    const char *colon = strrchr(name, ':');
    return colon ? colon + 1 : name;
}

static void source_module(struct Source *s) {
    size_t std_length = strlen(stdlib_dir);
    if (std_length && !strncmp(s->file, stdlib_dir, std_length) && s->file[std_length] == '/') {
        const char *filename = s->file + std_length + 1;
        snprintf(s->module, sizeof s->module, "std::%.*s", (int)strlen(filename) - 4, filename);
        s->standard = true;
        return;
    }
    const char *part = s->file;
    const char *slash;
    while ((slash = strchr(part, '/'))) {
        size_t n = (size_t)(slash - part);
        if (!((n == 4 && !memcmp(part, "apps", n)) || (n == 8 && !memcmp(part, "packages", n)))) {
            part = slash + 1;
            continue;
        }
        part = slash + 1;
        slash = strchr(part, '/');
        if (!slash) return;
        n = (size_t)(slash - part);
        if (n >= sizeof s->module) return;
        memcpy(s->module, part, n);
        const char *sub = slash + 1;
        if (!strncmp(sub, "src/", 4)) sub += 4;
        const char *end = strchr(sub, '/');
        if (end && !strchr(end + 1, '/') && strncmp(sub, "tests/", 6))
            snprintf(s->module + n, sizeof s->module - n, "::%.*s", (int)(end - sub), sub);
        return;
    }
}

static struct Source *add_source(struct Index *idx, const char *file) {
    for (struct Source *s = idx->sources; s; s = s->next)
        if (!strcmp(s->file, file)) return s;
    char *text = read_source(file);
    if (!text) return NULL;
    struct Source *s = calloc(1, sizeof *s);
    if (!s) ioerr("calloc");
    s->file = copy(file);
    s->text = text;
    source_module(s);
    lex_source(s);
    s->next = idx->sources;
    idx->sources = s;
    return s;
}

static void collect_sources(struct Index *idx, const char *dir) {
    DIR *in = opendir(dir);
    if (!in) return;
    struct dirent *entry;
    while ((entry = readdir(in))) {
        if (entry->d_name[0] == '.' || !strcmp(entry->d_name, "node_modules")) continue;
        char file[PATH_MAX];
        int n = snprintf(file, sizeof file, "%s/%s", !strcmp(dir, "/") ? "" : dir, entry->d_name);
        if (n < 0 || n >= PATH_MAX) continue;
        struct stat st;
        if (lstat(file, &st)) continue;
        if (S_ISDIR(st.st_mode)) collect_sources(idx, file);
        else if (S_ISREG(st.st_mode) && ends(file, ".ins")) add_source(idx, file);
    }
    closedir(in);
}

static void add_stdlib(struct Index *idx, const char *module) {
    if (!*stdlib_dir || !*module || strlen(module) >= NAME_LIMIT) return;
    for (const unsigned char *p = (const unsigned char *)module; *p; p++)
        if (!identifier_byte(*p)) return;
    char file[PATH_MAX];
    int n = snprintf(file, sizeof file, "%s/%s.ins", stdlib_dir, module);
    if (n > 0 && n < PATH_MAX) add_source(idx, file);
}

static void import_stdlib(struct Index *idx, const struct Source *s) {
    for (size_t i = 0; i < s->count; i++) {
        if (!token_is(s, i, "std") || !token_is(s, i + 1, "::") || !word(s, i + 2)) continue;
        char *module = token_text(s, i + 2, i + 2);
        add_stdlib(idx, module);
        free(module);
    }
}

static struct Name *add_name(struct Index *idx, const struct Source *s, size_t i,
                             enum NameKind kind, size_t begin, size_t end) {
    if (idx->count == idx->capacity)
        idx->names = grow(idx->names, &idx->capacity, sizeof *idx->names);
    struct Name *n = &idx->names[idx->count++];
    *n = (struct Name){.source = s, .token = i, .begin = begin, .end = end, .kind = kind,
        .name = token_text(s, i, i), .params = SIZE_MAX, .result = SIZE_MAX};
    return n;
}

static char *type_at(const struct Source *s, size_t i) {
    return word(s, i) ? token_text(s, i, qualified_end(s, i)) : NULL;
}

static void parameters(struct Index *idx, const struct Source *s, size_t open, size_t end,
                       const char *receiver) {
    size_t close = s->tokens[open].close;
    if (close > s->count) close = s->count;
    for (size_t i = open + 1; i < close; i++) {
        if (!word(s, i) || s->tokens[i].parent != open) continue;
        if (!token_is(s, i - 1, ",") && i != open + 1) continue;
        if (!token_is(s, i + 1, ":") && !token_is(s, i, "self")) continue;
        struct Name *arg = add_name(idx, s, i, LOCAL, open, end);
        arg->type = token_is(s, i, "self") && receiver ? copy(receiver) : type_at(s, i + 2);
    }
}

static void top_level_names(struct Index *idx, struct Source *s) {
    for (size_t i = 0; i < s->count; i++) {
        struct Token t = s->tokens[i];
        if (t.parent != SIZE_MAX || t.indent || !t.first) continue;
        if (token_is(s, i, "pub")) s->explicit_exports = true;
    }
    for (size_t i = 0; i < s->count; i++) {
        struct Token t = s->tokens[i];
        if (t.parent != SIZE_MAX || t.indent || (!t.first && !token_is(s, i - 1, ";"))) continue;
        size_t head = i;
        bool pub = token_is(s, head, "pub");
        if (pub) head++;
        if (token_is(s, head, "extern")) head++;
        bool structure = token_is(s, head, "struct"), variant_type = token_is(s, head, "type");
        bool callable = token_is(s, head, "fn") || token_is(s, head, "actor") || token_is(s, head, "service");
        if (!(structure || variant_type || callable) || !word(s, head + 1)) continue;
        size_t name = qualified_end(s, head + 1);
        size_t open = after_angles(s, name + 1);
        bool method = name > head + 1 && callable && token_is(s, open, "(") && token_is(s, open + 1, "self");
        size_t end = layout_end(s, i, s->count);
        struct Name *n = add_name(idx, s, name, method ? METHOD : callable ? FUNCTION : TYPE, 0, s->count);
        n->exported = pub || !s->explicit_exports;
        if (name > head + 1) n->owner = token_text(s, head + 1, name - 2);
        if (callable && token_is(s, open, "(")) {
            n->params = open;
            size_t close = s->tokens[open].close;
            if (close != SIZE_MAX && token_is(s, close + 1, "->")) {
                n->result = close + 2;
                n->type = type_at(s, n->result);
            }
            const char *receiver = method ? n->owner : NULL;
            parameters(idx, s, open, end, receiver);
        } else if (structure || variant_type) {
            // Record fields and union variants inherit the type's visibility.
            bool exported = n->exported;
            size_t parent = token_is(s, open, "{") ? open : SIZE_MAX;
            for (size_t j = open; j < end; j++) {
                if (!word(s, j) || s->tokens[j].parent != parent) continue;
                if (structure && !token_is(s, j + 1, ":")) continue;
                if (variant_type && !isupper((unsigned char)s->text[s->tokens[j].start])) continue;
                struct Name *member = add_name(idx, s, j, structure ? FIELD : VARIANT, 0, s->count);
                member->owner = token_text(s, name, name);
                member->exported = exported;
                if (structure) member->type = type_at(s, j + 2);
                else if (token_is(s, j + 1, "(")) member->params = j + 1;
            }
        }
    }
}

static size_t binding_boundary(const struct Source *s, size_t begin, size_t end, size_t parent) {
    for (size_t j = begin; j < end; j++) {
        if (s->tokens[j].parent != parent) continue;
        if (token_is(s, j, ";")) return j + 1;
        if (j > begin && s->tokens[j].first) return j;
    }
    return end;
}

static void local_names(struct Index *idx, const struct Source *s) {
    for (size_t i = 0; i < s->count; i++) {
        bool loop = token_is(s, i, "for");
        if (!(loop || token_is(s, i, "let") || token_is(s, i, "var")) ||
            token_is(s, i - 1, ".")) continue;
        bool conditional = token_is(s, i - 1, "if");
        size_t parent = s->tokens[i].parent;
        size_t end = parent == SIZE_MAX ? s->count : s->tokens[parent].close;
        if (end == SIZE_MAX) end = s->count;
        if (conditional || loop) end = block_end(s, i, end);
        else if (parent == SIZE_MAX) {
            for (size_t j = i + 1; j < end; j++) {
                if (s->tokens[j].first && s->tokens[j].parent == parent &&
                    s->tokens[j].indent < s->tokens[i].indent) { end = j; break; }
            }
        }
        size_t separator = i + 1;
        while (separator < end && s->tokens[separator].line == s->tokens[i].line &&
               !token_is(s, separator, loop ? "in" : "=")) separator++;
        if (separator == end || !token_is(s, separator, loop ? "in" : "=")) continue;
        if (conditional || loop || !word(s, i + 1)) {
            size_t body = separator + 1;
            if (conditional || loop) {
                while (body < end && !(s->tokens[body].parent == parent &&
                       (token_is(s, body, "{") || s->tokens[body].first))) body++;
            } else body = binding_boundary(s, body, end, parent);
            for (size_t j = i + 1; j < separator; j++) {
                unsigned char c = (unsigned char)s->text[s->tokens[j].start];
                if (word(s, j) && (islower(c) || c == '_') && !token_is(s, j, "_") &&
                    !token_is(s, j + 1, "::") && !token_is(s, j + 1, ":"))
                    add_name(idx, s, j, LOCAL, body, end);
            }
            continue;
        }
        if (token_is(s, i + 1, "_")) continue;
        size_t begin = binding_boundary(s, separator + 1, end, parent);
        struct Name *n = add_name(idx, s, i + 1, LOCAL, begin, end);
        if (token_is(s, i + 2, ":")) n->type = type_at(s, i + 3);
        if (n->type || separator + 1 >= s->count) continue;
        size_t value = separator + 1, last = qualified_end(s, value);
        size_t next = after_angles(s, last + 1);
        unsigned char c = (unsigned char)s->text[s->tokens[value].start];
        if (c == '"') n->type = copy("String");
        else if (c == '[') n->type = copy("List");
        else if (word(s, value) && isupper((unsigned char)s->text[s->tokens[last].start]) &&
                 (token_is(s, next, "{") || token_is(s, next, "(")))
            n->type = type_at(s, value);
        else n->result = value;
    }
}

static struct Source *build_index(struct Index *idx, const struct LspDocument *doc) {
    for (const struct LspDocument *d = documents; d; d = d->next) add_source(idx, d->path);
    for (size_t i = 0; i < workspace_count; i++) collect_sources(idx, workspace_roots[i]);
    if (!workspace_count) {
        char directory[PATH_MAX];
        strcpy(directory, doc->path);
        *strrchr(directory, '/') = 0;
        collect_sources(idx, *directory ? directory : "/");
    }
    add_stdlib(idx, "prelude");
    for (struct Source *s = idx->sources; s; s = s->next) import_stdlib(idx, s);
    for (struct Source *s = idx->sources; s; s = s->next) {
        top_level_names(idx, s);
        local_names(idx, s);
    }
    return add_source(idx, doc->path);
}

static void free_index(struct Index *idx) {
    for (size_t i = 0; i < idx->count; i++) {
        free(idx->names[i].name);
        free(idx->names[i].owner);
        free(idx->names[i].type);
    }
    free(idx->names);
    while (idx->sources) {
        struct Source *s = idx->sources;
        idx->sources = s->next;
        free(s->tokens);
        free(s->text);
        free(s->file);
        free(s);
    }
}

static bool same_module(const struct Source *a, const struct Source *b) {
    if (*a->module || *b->module) return !strcmp(a->module, b->module);
    const char *ae = strrchr(a->file, '/'), *be = strrchr(b->file, '/');
    return ae - a->file == be - b->file && !memcmp(a->file, b->file, (size_t)(ae - a->file));
}

static bool module_alias(const char *prefix, const char *module) {
    return *module && (!strcmp(prefix, module) || !strcmp(prefix, bare_name(module)));
}

static bool imported(const struct Source *s, const char *module) {
    for (size_t i = 0; i + 1 < s->count; i++) {
        if (!s->tokens[i].first || !token_is(s, i, "import")) continue;
        size_t first = i + 1, last = qualified_end(s, first);
        size_t length = s->tokens[last].end - s->tokens[first].start;
        if (strlen(module) == length && !memcmp(s->text + s->tokens[first].start, module, length))
            return true;
    }
    return false;
}

static int visible_name(const struct Name *n, const struct Source *s, size_t i, const char *prefix) {
    if (n->kind == LOCAL)
        return !*prefix && s == n->source && i >= n->begin && i < n->end ? 5 : 0;
    if (n->kind == FIELD || n->kind == METHOD) return 0;
    bool same = same_module(s, n->source);
    if (!same && !n->exported) return 0;
    const char *module = n->source->module;
    bool prelude = !strcmp(module, "std::prelude");
    if (!*prefix) {
        if (n->owner && !(n->kind == VARIANT || module_alias(n->owner, module))) return 0;
        if (same) return 4;
        if (prelude || (n->source->standard && imported(s, module) && n->kind == TYPE)) return 1;
        return 0;
    }
    bool module_visible = same || imported(s, module) || !strncmp(prefix, "std::", 5);
    if (n->owner && !strcmp(prefix, n->owner) && module_visible) return 4;
    if (module_alias(prefix, module) && module_visible &&
        (!n->owner || n->kind == VARIANT || module_alias(n->owner, module))) return 3;
    if (n->owner && module_visible) {
        const char *qualifier = bare_name(prefix);
        size_t base = (size_t)(qualifier - prefix);
        if (base >= 2 && !strcmp(qualifier, n->owner)) {
            size_t root = base - 2;
            const char *short_module = bare_name(module);
            if ((strlen(module) == root && !memcmp(prefix, module, root)) ||
                (strlen(short_module) == root && !memcmp(prefix, short_module, root))) return 3;
        }
    }
    return 0;
}

static const struct Name *named(const struct Index *idx, const struct Source *s, size_t i,
                                const char *name, const char *prefix) {
    int score = 0;
    const struct Name *best = NULL;
    bool ambiguous = false;
    for (size_t j = 0; j < idx->count; j++) {
        const struct Name *n = &idx->names[j];
        if (strcmp(n->name, name)) continue;
        int rank = visible_name(n, s, i, prefix);
        if (!rank || rank < score) continue;
        if (rank == score) {
            if (n->kind != LOCAL) { ambiguous = true; continue; }
            if (n->token < best->token) continue;
        }
        score = rank;
        best = n;
        ambiguous = false;
    }
    return ambiguous ? NULL : best;
}

static const struct Name *resolve(const struct Index *, const struct Source *, size_t, unsigned);

static const char *value_type(const struct Index *idx, const struct Source *s, size_t i, unsigned depth) {
    if (depth > 12 || i >= s->count) return NULL;
    if (s->text[s->tokens[i].start] == '"') return "String";
    if (token_is(s, i, "]")) return "List";
    if (token_is(s, i, ")")) {
        size_t open = i;
        while (open && s->tokens[open].close != i) open--;
        if (s->tokens[open].close != i || !open) return NULL;
        i = open - 1;
    }
    const struct Name *n = resolve(idx, s, i, depth + 1);
    if (!n) return NULL;
    if (n->kind == TYPE) return n->name;
    if (n->type) return n->type;
    if (n->kind == LOCAL && n->result != SIZE_MAX)
        return value_type(idx, n->source, qualified_end(n->source, n->result), depth + 1);
    return NULL;
}

static bool member_of(const struct Name *n, const char *type) {
    if (!type || !n->owner) return false;
    if (n->kind == FIELD || n->kind == METHOD) return !strcmp(bare_name(n->owner), bare_name(type));
    return n->kind == FUNCTION && n->params != SIZE_MAX && n->type &&
           (!strcmp(n->owner, bare_name(type)) ||
            // Legacy stdlib methods use the module name and a typed first parameter.
            (n->source->standard && word(n->source, n->params + 3) &&
             token_is(n->source, n->params + 2, ":") &&
             token_is(n->source, n->params + 3, bare_name(type))));
}

static const struct Name *resolve(const struct Index *idx, const struct Source *s, size_t i, unsigned depth) {
    if (!word(s, i)) return NULL;
    for (size_t j = 0; j < idx->count; j++) {
        const struct Name *n = &idx->names[j];
        if (n->source == s && n->token == i) return n;
    }
    bool field_label = token_is(s, i + 1, ":");
    bool dot = i >= 2 && token_is(s, i - 1, ".");
    size_t parent = s->tokens[i].parent;
    char *name = token_text(s, i, i);
    const struct Name *found = NULL;
    if (dot || field_label) {
        const char *type = NULL;
        if (dot) type = value_type(idx, s, i - 2, depth);
        else if (parent != SIZE_MAX && parent && token_is(s, parent, "{"))
            type = value_type(idx, s, parent - 1, depth);
        for (size_t j = 0; type && j < idx->count; j++) {
            const struct Name *n = &idx->names[j];
            if (!strcmp(n->name, name) && member_of(n, type) &&
                (n->exported || same_module(s, n->source))) { found = n; break; }
        }
    } else {
        size_t first = qualified_start(s, i);
        char *prefix = first == i ? copy("") : token_text(s, first, i - 2);
        found = named(idx, s, i, name, prefix);
        free(prefix);
    }
    free(name);
    return found;
}

static size_t token_at_cursor(const struct Source *s, size_t cursor) {
    size_t lo = 0, hi = s->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (s->tokens[mid].start < cursor) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

struct Completions {
    FILE *out;
    const char *prefix;
    char labels[COMPLETION_LIMIT][NAME_LIMIT];
    size_t count;
    bool incomplete;
};

static void complete(struct Completions *c, const char *name, int kind) {
    if (strlen(name) >= NAME_LIMIT || strncmp(name, c->prefix, strlen(c->prefix))) return;
    for (size_t i = 0; i < c->count; i++) if (!strcmp(c->labels[i], name)) return;
    if (c->count == COMPLETION_LIMIT) { c->incomplete = true; return; }
    if (c->count) fputc(',', c->out);
    strcpy(c->labels[c->count++], name);
    fputs("{\"label\":", c->out);
    lm_quote_json(c->out, name);
    fprintf(c->out, ",\"kind\":%d}", kind);
}

static void complete_std_modules(struct Completions *c) {
    DIR *in = opendir(stdlib_dir);
    if (!in) return;
    struct dirent *entry;
    while ((entry = readdir(in))) {
        size_t n = strlen(entry->d_name);
        if (n <= 4 || n >= NAME_LIMIT || !ends(entry->d_name, ".ins") ||
            !strcmp(entry->d_name, "prelude.ins")) continue;
        char *module = slice(entry->d_name, n - 4);
        complete(c, module, 9);
        free(module);
    }
    closedir(in);
}

static void complete_index_exports(struct Completions *c, const struct Index *idx,
                                   const struct LspDocument *doc, const char *qualifier) {
    // Match the compiler's canonical and short export names, including
    // workspace dependency files reached via manifests outside the editor root.
    if (!*qualifier || c->count >= COMPLETION_LIMIT) return;
    char query[NAME_LIMIT];
    int n = snprintf(query, sizeof query, "%s::%s", qualifier, c->prefix);
    if (n < 0 || n >= NAME_LIMIT) return;
    FILE *rows = worker(LSP_FIND, doc->path, query);
    char *line = NULL;
    size_t capacity = 0, prefix = strlen(qualifier) + 2;
    ssize_t length;
    while ((length = getline(&line, &capacity, rows)) >= 0) {
        lm_poll();
        V row = decode(line, (size_t)length);
        const char *kind = prop(row, "kind"), *name = prop(row, "name"), *file = prop(row, "file");
        if (!name || strncmp(name, query, (size_t)n) || !kind || !file || strchr(name + prefix, ':')) continue;
        const struct Source *indexed = idx->sources;
        while (indexed && strcmp(indexed->file, file)) indexed = indexed->next;
        if (indexed) continue;
        if (!strcmp(kind, "fn")) complete(c, name + prefix, 3);
        else if (!strcmp(kind, "struct") || !strcmp(kind, "type")) complete(c, name + prefix, 7);
    }
    free(line);
    fclose(rows);
}

static void completion(V id, const struct LspDocument *doc, const struct Index *idx,
                       const struct Source *s, size_t cursor) {
    size_t start = cursor;
    while (start && identifier_byte((unsigned char)s->text[start - 1])) start--;
    size_t at = token_at_cursor(s, start);
    if (at && s->tokens[at - 1].end > start) { result(id, "[]"); return; }
    char *prefix = slice(s->text + start, cursor - start), *qualifier = NULL;
    bool dot = at >= 2 && token_is(s, at - 1, ".");
    if (at >= 2 && token_is(s, at - 1, "::"))
        qualifier = token_text(s, qualified_start(s, at - 2), at - 2);
    struct Message msg;
    response_open(&msg, id);
    fputs(",\"result\":{\"items\":[", msg.out);
    struct Completions c = {.out = msg.out, .prefix = prefix};
    if (qualifier && !strcmp(qualifier, "std")) complete_std_modules(&c);
    else {
        const char *type = dot ? value_type(idx, s, at - 2, 0) : NULL;
        for (size_t j = idx->count; j > 0; j--) {
            const struct Name *n = &idx->names[j - 1];
            bool visible = dot ? member_of(n, type) && (n->exported || same_module(s, n->source)) :
                                 visible_name(n, s, at, qualifier ? qualifier : "") > 0;
            if (!visible) continue;
            static const int kinds[] = {6, 3, 7, 5, 2, 20};
            complete(&c, n->name, dot && n->kind == FUNCTION ? 2 : kinds[n->kind]);
        }
        if (qualifier) complete_index_exports(&c, idx, doc, qualifier);
    }
    fprintf(msg.out, "],\"isIncomplete\":%s}", c.incomplete ? "true" : "false");
    message_send(&msg);
    free(qualifier);
    free(prefix);
}

static void references(V id, V params, const struct Index *idx, const struct Source *s, size_t cursor) {
    size_t token = token_at_cursor(s, cursor);
    if (token && word(s, token - 1) && s->tokens[token - 1].end >= cursor &&
        (!word(s, token) || s->tokens[token].start != cursor)) token--;
    const struct Name *target = token < s->count && s->tokens[token].start <= cursor ?
                                resolve(idx, s, token, 0) : NULL;
    V include = lm_json_member(lm_json_member(params, "context"), "includeDeclaration");
    bool include_decl = is_tag(include, "Boolean") && at(include, 0).i;
    struct Message msg;
    response_open(&msg, id);
    fputs(",\"result\":[", msg.out);
    bool first = true;
    if (target) for (const struct Source *file = idx->sources; file; file = file->next) {
        if (target->kind == LOCAL && file != target->source) continue;
        for (size_t i = 0; i < file->count; i++) {
            if (!token_is(file, i, target->name) || resolve(idx, file, i, 0) != target) continue;
            if (!include_decl && file == target->source && i == target->token) continue;
            if (!first) fputc(',', msg.out);
            first = false;
            fputs("{\"uri\":", msg.out);
            write_uri(msg.out, file->file);
            fputs(",\"range\":", msg.out);
            range(msg.out, file->text, file->tokens[i].start, file->tokens[i].end);
            fputc('}', msg.out);
        }
    }
    fputc(']', msg.out);
    message_send(&msg);
}

static size_t callee(const struct Source *s, size_t open) {
    if (!open) return SIZE_MAX;
    size_t at = open - 1;
    if (token_is(s, at, ">")) {
        size_t depth = 1;
        while (at) {
            at--;
            if (token_is(s, at, ">")) depth++;
            else if (token_is(s, at, "<") && --depth == 0) return at ? at - 1 : SIZE_MAX;
        }
        return SIZE_MAX;
    }
    return at;
}

// Count only commas at the call's argument level. A '<' can also be a
// comparison, so only skip a balanced generic list followed by a call.
static size_t next_parameter(const struct Source *s, size_t start, size_t end, bool types) {
    for (size_t i = start; i < end; i++) {
        size_t close = s->tokens[i].close;
        if (close < end) i = close;
        else if (token_is(s, i, "(") || token_is(s, i, "[") || token_is(s, i, "{")) return end;
        else if (token_is(s, i, ",")) return i;
        else if (token_is(s, i, "<")) {
            size_t next = after_angles(s, i);
            if (next > i && next <= end && (types || token_is(s, next, "("))) i = next - 1;
        }
    }
    return end;
}

static size_t return_type_end(const struct Source *s, size_t start, unsigned depth) {
    if (depth == 32 || start >= s->count) return start;
    if (token_is(s, start, "(") && s->tokens[start].close != SIZE_MAX)
        return s->tokens[start].close + 1;
    if (!word(s, start)) return start;
    size_t end = qualified_end(s, start) + 1;
    if (token_is(s, start, "fn") && token_is(s, end, "(") && s->tokens[end].close != SIZE_MAX) {
        end = s->tokens[end].close + 1;
        if (token_is(s, end, "->")) end = return_type_end(s, end + 1, depth + 1);
    }
    return after_angles(s, end);
}

static void signature_help(V id, const struct Index *idx, const struct Source *s, size_t cursor) {
    size_t before = token_at_cursor(s, cursor), open = before;
    const struct Name *n = NULL;
    bool dot = false;
    while (open) {
        open--;
        if (!token_is(s, open, "(") || s->tokens[open].close < before) continue;
        size_t function = callee(s, open);
        n = resolve(idx, s, function, 0);
        if (n && n->params != SIZE_MAX && !(n->source == s && n->params == open)) {
            dot = function >= 2 && token_is(s, function - 1, ".");
            break;
        }
        n = NULL;
    }
    if (!n) { result(id, "null"); return; }
    const struct Source *decl = n->source;
    size_t close = decl->tokens[n->params].close;
    if (close == SIZE_MAX) { result(id, "null"); return; }
    size_t active = 0;
    for (size_t i = open + 1; i < before;) {
        size_t comma = next_parameter(s, i, before, false);
        if (comma == before) break;
        active++;
        i = comma + 1;
    }
    size_t start = n->params + 1;
    if (dot) {
        start = next_parameter(decl, start, close, true);
        if (start < close) start++;
    }
    size_t name = dot ? n->token : qualified_start(decl, n->token);
    size_t label_end = n->result != SIZE_MAX ? return_type_end(decl, n->result, 0) : close + 1;
    if (label_end < close + 1) label_end = close + 1;
    char *head = token_text(decl, name, n->params);
    char *args = start < close ? token_text(decl, start, close - 1) : copy("");
    char *tail = token_text(decl, close, label_end - 1);
    char *label;
    if (asprintf(&label, "%s%s%s", head, args, tail) < 0) ioerr("asprintf");
    struct Message msg;
    response_open(&msg, id);
    fputs(",\"result\":{\"signatures\":[{\"label\":", msg.out);
    lm_quote_json(msg.out, label);
    fputs(",\"parameters\":[", msg.out);
    size_t count = 0;
    while (start < close) {
        size_t comma = next_parameter(decl, start, close, true);
        if (comma > start) {
            if (count++) fputc(',', msg.out);
            char *param = token_text(decl, start, comma - 1);
            fputs("{\"label\":", msg.out);
            lm_quote_json(msg.out, param);
            fputc('}', msg.out);
            free(param);
        }
        start = comma + 1;
    }
    fputs("]}],\"activeSignature\":0", msg.out);
    if (count) fprintf(msg.out, ",\"activeParameter\":%zu", active < count ? active : count - 1);
    fputc('}', msg.out);
    message_send(&msg);
    free(label);
    free(head);
    free(args);
    free(tail);
}

static void add_workspace_uri(const char *uri) {
    char dir[PATH_MAX];
    struct stat st;
    if (!resolve_uri(uri, dir, false) || stat(dir, &st) || !S_ISDIR(st.st_mode)) return;
    for (size_t i = 0; i < workspace_count; i++)
        if (!strcmp(workspace_roots[i], dir)) return;
    char **next = realloc(workspace_roots, (workspace_count + 1) * sizeof *workspace_roots);
    if (!next) ioerr("realloc");
    workspace_roots = next;
    workspace_roots[workspace_count++] = copy(dir);
}

static void initialize_index(V params) {
    V folders = lm_json_member(params, "workspaceFolders");
    if (is_tag(folders, "Array")) {
        V entries = at(folders, 0);
        for (int i = 0; i < size(entries); i++) add_workspace_uri(prop(at(entries, i), "uri"));
    }
    if (!workspace_count) add_workspace_uri(prop(params, "rootUri"));
    if (!workspace_count) {
        const char *root_path = prop(params, "rootPath");
        char dir[PATH_MAX];
        struct stat st;
        if (root_path && realpath(root_path, dir) && !stat(dir, &st) && S_ISDIR(st.st_mode)) {
            workspace_roots = malloc(sizeof *workspace_roots);
            if (!workspace_roots) ioerr("malloc");
            workspace_roots[workspace_count++] = copy(dir);
        }
    }
    const char *home = getenv("INSTAR_HOME");
    char executable[PATH_MAX];
    if (!home || !*home) {
#ifdef __APPLE__
        uint32_t size = sizeof executable;
        if (_NSGetExecutablePath(executable, &size)) return;
#else
        ssize_t length = readlink("/proc/self/exe", executable, sizeof executable - 1);
        if (length <= 0 || length >= (ssize_t)sizeof executable - 1) return;
        executable[length] = 0;
#endif
        char *slash = strrchr(executable, '/');
        if (!slash) return;
        *slash = 0;
        slash = strrchr(executable, '/');
        if (!slash) return;
        *slash = 0;
        home = executable;
    }
    char resolved[PATH_MAX];
    if (realpath(home, resolved) && strlen(resolved) + sizeof "/stdlib" <= sizeof stdlib_dir)
        path(stdlib_dir, resolved, "stdlib");
}

static void document_request(V id, const char *method, V params) {
    bool format = !strcmp(method, "textDocument/formatting");
    bool actions = !strcmp(method, "textDocument/codeAction");
    bool hover = !strcmp(method, "textDocument/hover");
    bool complete = !strcmp(method, "textDocument/completion");
    bool refs = !strcmp(method, "textDocument/references");
    bool signature = !strcmp(method, "textDocument/signatureHelp");
    if (!format && !actions && !hover && !complete && !refs && !signature &&
        strcmp(method, "textDocument/definition")) {
        rpc_error(id, -32601, "Method not found");
        return;
    }
    char file[PATH_MAX];
    const char *uri = prop(lm_json_member(params, "textDocument"), "uri");
    struct LspDocument *doc = file_uri(uri, file) ? by_path(file) : NULL;
    if (!doc) { result(id, format || actions || refs || complete ? "[]" : "null"); return; }
    if (format) formatting(id, doc);
    else if (actions) {
        V requested = lm_json_member(params, "range");
        size_t low = requested.kind ? offset(doc, lm_json_member(requested, "start")) : 0;
        size_t high = requested.kind ? offset(doc, lm_json_member(requested, "end")) : doc->length;
        struct Message msg;
        response_open(&msg, id);
        fputs(",\"result\":[", msg.out);
        diagnostic_rows(msg.out, doc, true, low, high);
        fputc(']', msg.out);
        message_send(&msg);
    } else if (complete || refs || signature) {
        struct Index idx = {0};
        struct Source *s = build_index(&idx, doc);
        size_t cursor = offset(doc, lm_json_member(params, "position"));
        if (complete) completion(id, doc, &idx, s, cursor);
        else if (refs) references(id, params, &idx, s, cursor);
        else signature_help(id, &idx, s, cursor);
        free_index(&idx);
    } else symbol_result(id, doc, params, hover);
}

int instar_driver_lsp(void) {
    enum { START, ACTIVE, SHUTDOWN } state = START;
    int status = 1;
    size_t length;
    char *body;
    while ((body = read_message(&length))) {
        V request = decode(body, length);
        LmFrame frame = {lm_top, &request, 1};
        lm_top = &frame;
        free(body);
        const char *version = prop(request, "jsonrpc"), *method = prop(request, "method");
        V id = lm_json_member(request, "id"), params = lm_json_member(request, "params");
        if (!request.kind) rpc_error(VUNIT, -32700, "Parse error");
        else if (!version || strcmp(version, "2.0") || !method ||
                 (id.kind && !is_tag(id, "Integer") && !is_tag(id, "Null") && !string(id)))
            rpc_error(VUNIT, -32600, "Invalid request");
        else if (!id.kind && !strcmp(method, "exit")) {
            status = state == SHUTDOWN ? 0 : 1;
            break;
        } else if (id.kind && !strcmp(method, "initialize") && state == START) {
            state = ACTIVE;
            initialize_index(params);
            result(id, "{\"capabilities\":{\"positionEncoding\":\"utf-16\","
                       "\"textDocumentSync\":{\"openClose\":true,\"change\":1},"
                       "\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\"]},"
                       "\"documentFormattingProvider\":true,\"definitionProvider\":true,\"hoverProvider\":true,"
                       "\"completionProvider\":{\"triggerCharacters\":[\".\",\":\"]},\"referencesProvider\":true,"
                       "\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]}},"
                       "\"serverInfo\":{\"name\":\"Instar\"}}");
        } else if (id.kind && state == START) rpc_error(id, -32002, "Server not initialized");
        else if (id.kind && (state == SHUTDOWN || !strcmp(method, "initialize")))
            rpc_error(id, -32600, "Invalid request");
        else if (state == ACTIVE) {
            if (id.kind && !strcmp(method, "shutdown")) { state = SHUTDOWN; result(id, "null"); }
            else if (id.kind) document_request(id, method, params);
            else if (!strcmp(method, "textDocument/didOpen") || !strcmp(method, "textDocument/didChange") ||
                     !strcmp(method, "textDocument/didClose")) update_document(method, params);
        }
        lm_cleanup();
    }
    while (documents) forget(documents);
    for (size_t i = 0; i < workspace_count; i++) free(workspace_roots[i]);
    free(workspace_roots);
    lm_cleanup();
    return status;
}

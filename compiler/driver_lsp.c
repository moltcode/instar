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

static bool file_uri(const char *uri, char *full) {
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
    if (!ends(decoded, ".ins")) return false;
    if (realpath(decoded, full)) return true;
    char *slash = strrchr(decoded, '/');
    char folder[PATH_MAX], base[PATH_MAX];
    memcpy(folder, decoded, (size_t)(slash - decoded) + 1);
    folder[slash - decoded + 1] = 0;
    if (!realpath(folder, base)) return false;
    return snprintf(full, PATH_MAX, "%s%s%s", base, !strcmp(base, "/") ? "" : "/", slash + 1) < PATH_MAX;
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
    if (!fseek(in, 0, SEEK_END) && (length = ftell(in)) >= 0 && length <= 33554432 &&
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

static void document_request(V id, const char *method, V params) {
    bool format = !strcmp(method, "textDocument/formatting");
    bool actions = !strcmp(method, "textDocument/codeAction");
    bool hover = !strcmp(method, "textDocument/hover");
    if (!format && !actions && !hover && strcmp(method, "textDocument/definition")) {
        rpc_error(id, -32601, "Method not found");
        return;
    }
    char file[PATH_MAX];
    const char *uri = prop(lm_json_member(params, "textDocument"), "uri");
    struct LspDocument *doc = file_uri(uri, file) ? by_path(file) : NULL;
    if (!doc) { result(id, format || actions ? "[]" : "null"); return; }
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
            result(id, "{\"capabilities\":{\"positionEncoding\":\"utf-16\","
                       "\"textDocumentSync\":{\"openClose\":true,\"change\":1},"
                       "\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\"]},"
                       "\"documentFormattingProvider\":true,\"definitionProvider\":true,\"hoverProvider\":true},"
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
    lm_cleanup();
    return status;
}

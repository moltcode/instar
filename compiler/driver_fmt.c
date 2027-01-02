#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "driver_fmt.h"
#include "driver_internal.h"
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

enum Kind { PUNCT, WORD, NUMBER, STRING, COMMENT };
enum Style { NORMAL, PREFIX, RANGE, INDEX, ANGLE_OPEN, ANGLE_CLOSE, ANGLE_ASSIGN, BAR_OPEN, BAR_CLOSE, BAR_EMPTY };

struct Token {
    const char *text;
    size_t len, column, indent;
    unsigned breaks;
    bool layout_start;
    enum Kind kind;
    enum Style style;
};

struct Text {
    char *bytes;
    size_t len, cap;
};

static void *grow(void *data, size_t *cap, size_t need, size_t width) {
    if (need <= *cap) return data;
    if (need > SIZE_MAX / width) die("source too large to format");
    size_t next = *cap <= SIZE_MAX / width / 2 ? *cap * 2 : need;
    if (next < need) next = need;
    data = realloc(data, next * width);
    if (!data) die("out of memory");
    *cap = next;
    return data;
}

static void append(struct Text *out, const char *bytes, size_t len) {
    if (!len) return;
    if (len > SIZE_MAX - out->len) die("source too large to format");
    out->bytes = grow(out->bytes, &out->cap, out->len + len, 1);
    memcpy(out->bytes + out->len, bytes, len);
    out->len += len;
}

static bool is(const struct Token *tok, const char *word) {
    size_t len = strlen(word);
    return tok->len == len && !memcmp(tok->text, word, len);
}

static bool one_of(const struct Token *tok, const char *words) {
    if (!tok->len || tok->len > 16) return false;
    const char *end;
    for (const char *p = words; *p; p = end + 1) {
        end = strchr(p, ' ');
        if (!end) return is(tok, p);
        if ((size_t)(end - p) == tok->len && !memcmp(p, tok->text, tok->len)) return true;
    }
    return false;
}

static bool digit(char ch) { return ch >= '0' && ch <= '9'; }
static bool upper(char ch) { return ch >= 'A' && ch <= 'Z'; }
static bool name_start(char ch) { return upper(ch) || (ch >= 'a' && ch <= 'z') || ch == '_'; }

static bool pair(const char *p) {
    switch (p[0]) {
    case '=': return p[1] == '>' || p[1] == '=';
    case '-': return p[1] == '>';
    case '!': return p[1] == '=';
    case '>': return p[1] == '=' || p[1] == '>';
    case '<': return p[1] == '=' || p[1] == '<';
    case '|': return p[1] == '>' || p[1] == '|';
    case '?': case '&': case ':': case '.': case '*': case '/': return p[1] == p[0];
    default: return false;
    }
}

static const char *number_end(const char *p) {
    if (*p == '0' && p[1] && strchr("xXoObB", p[1])) {
        p += 2;
        while (digit(*p) || name_start(*p)) p++;
        return p;
    }
    while (digit(*p) || *p == '_') p++;
    bool fractional = *p == '.' && digit(p[1]);
    if (fractional) {
        for (p += 2; digit(*p); p++) {}
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        while (digit(*p)) p++;
    } else if (!fractional && *p == 'm' && p[1] == 's') {
        p += 2;
    } else if (!fractional && *p == 's') {
        p++;
    }
    return p;
}

// Match the source scanner. Interpolation stays inside the string token,
// including escaped quotes, embedded newlines and trailing spaces in its value.
static const char *string_end(const char *p, bool raw) {
    for (p++; *p; p++) {
        if (*p == '"') return p + 1;
        if (!raw && *p == '\\' && p[1]) p++;
    }
    return NULL;
}

static struct Token *scan(const char *source, size_t *count) {
    size_t cap = 0;
    struct Token *tokens = grow(NULL, &cap, 1, sizeof *tokens);
    const char *line = source;
    const char *p = source;
    bool member = false;
    tokens[0] = (struct Token){.text = ""};
    *count = 1;
    while (*p) {
        unsigned breaks = 0;
        while (*p && strchr(" \t\r\n", *p)) {
            if (*p++ == '\n') {
                line = p;
                if (breaks < 2) breaks++;
            }
        }
        if (!*p) break;
        struct Token tok = {.text = p, .column = (size_t)(p - line), .breaks = breaks};
        bool raw = *p == 'r' && p[1] == '"';
        if (name_start(*p) && !raw) {
            tok.kind = WORD;
            do p++; while (name_start(*p) || digit(*p));
        } else if (digit(*p)) {
            tok.kind = NUMBER;
            if (member) {
                do p++; while (digit(*p));
            } else {
                p = number_end(p);
            }
        } else if (*p == '"' || raw) {
            tok.kind = STRING;
            p = string_end(p + raw, raw);
            if (!p) {
                free(tokens);
                return NULL;
            }
            for (const char *q = tok.text; q < p; q++)
                if (*q == '\n') line = q + 1;
        } else if (p[0] == '/' && p[1] == '/') {
            tok.kind = COMMENT;
            p += strcspn(p, "\n");
        } else {
            p += p[1] && pair(p) ? 2 : 1;
        }
        tok.len = (size_t)(p - tok.text);
        if (tok.kind != COMMENT)
            member = tok.kind == PUNCT && tok.len == 1 && tok.text[0] == '.';
        tokens = grow(tokens, &cap, *count + 1, sizeof *tokens);
        tokens[(*count)++] = tok;
    }
    tokens = grow(tokens, &cap, *count + 1, sizeof *tokens);
    tokens[*count] = tokens[0];
    return tokens;
}

struct TypeCursor {
    struct Token *tok;
    char remaining;
};

static void skip_type_comments(struct TypeCursor *c) {
    while (c->tok->kind == COMMENT) c->tok++;
}

static bool type_eat(struct TypeCursor *c, const char *word) {
    if (c->remaining || !is(c->tok, word)) return false;
    c->tok++;
    skip_type_comments(c);
    return true;
}

static bool type_angle_end(struct TypeCursor *c) {
    if (c->remaining == '=') return false;
    if (!c->remaining && one_of(c->tok, ">> >=")) {
        c->remaining = c->tok->text[1];
        return true;
    }
    if (!c->remaining) return type_eat(c, ">");
    c->remaining = 0;
    c->tok++;
    skip_type_comments(c);
    return true;
}

static bool read_fmt_type(struct TypeCursor *c, unsigned depth);

static bool read_type_args(struct TypeCursor *c, unsigned depth) {
    do {
        if (!read_fmt_type(c, depth)) return false;
    } while (type_eat(c, ",") && !one_of(c->tok, "> >> >="));
    return type_angle_end(c);
}

static bool read_paren_types(struct TypeCursor *c, unsigned depth) {
    if (type_eat(c, ")")) return true;
    do {
        if (!read_fmt_type(c, depth)) return false;
    } while (type_eat(c, ",") && !is(c->tok, ")"));
    return type_eat(c, ")");
}

static bool read_fmt_type(struct TypeCursor *c, unsigned depth) {
    if (depth == 128 || c->remaining) return false;
    if (type_eat(c, "dyn")) return read_fmt_type(c, depth + 1);
    if (type_eat(c, "fn"))
        return type_eat(c, "(") && read_paren_types(c, depth + 1) &&
               (!type_eat(c, "->") || read_fmt_type(c, depth + 1));
    if (type_eat(c, "(")) return read_paren_types(c, depth + 1);
    if (c->tok->kind != WORD) return false;
    while (c->tok->kind == WORD && !upper(c->tok->text[0])) {
        c->tok++;
        skip_type_comments(c);
        if (!type_eat(c, "::")) return false;
    }
    if (c->tok->kind != WORD) return false;
    c->tok++;
    skip_type_comments(c);
    return !type_eat(c, "<") || read_type_args(c, depth + 1);
}

static struct Token *next_code(struct Token *tok) {
    do tok++; while (tok->kind == COMMENT);
    return tok;
}

static struct Token *prev_code(struct Token *tok) {
    do tok--; while (tok->kind == COMMENT);
    return tok;
}

static bool read_fmt_parameters(struct TypeCursor *c) {
    do {
        if (c->tok->kind != WORD || !upper(c->tok->text[0])) return false;
        c->tok++;
        skip_type_comments(c);
        if (type_eat(c, ":")) {
            do {
                if (!read_fmt_type(c, 0)) return false;
            } while (type_eat(c, "+"));
        }
    } while (type_eat(c, ","));
    return type_angle_end(c);
}

static void mark_angles(struct Token *open, struct Token *name) {
    if (name->kind != WORD) return;
    struct TypeCursor c = {.tok = next_code(open)};
    if (!read_type_args(&c, 0)) {
        c = (struct TypeCursor){.tok = next_code(open)};
        if (!read_fmt_parameters(&c) || !is(c.tok, "(")) return;
    }
    if (c.remaining == '>') return;
    if (!upper(name->text[0]) && !one_of(name, "impl") && !is(c.tok, "(")) {
        struct Token *before = prev_code(name);
        if (is(before, "::")) {
            before = prev_code(before);
            if (before->len) before = prev_code(before);
        }
        if (!one_of(before, "fn actor test")) return;
    }
    struct Token *end = c.tok + (c.remaining == '=');
    for (struct Token *t = open; t < end; t++) {
        if (is(t, "<")) t->style = ANGLE_OPEN;
        if (one_of(t, "> >>")) t->style = ANGLE_CLOSE;
        if (is(t, ">=")) t->style = ANGLE_ASSIGN;
    }
}

static bool starts_operand(const struct Token *prev) {
    return !prev->len || prev->style == PREFIX || prev->style == BAR_CLOSE ||
           prev->style == BAR_EMPTY || prev->style == ANGLE_ASSIGN ||
           (prev->style == NORMAL &&
            one_of(prev, "return if else while in match after with not and or ( [ { , ; : = => .. "
                         "+ - * / % ** & | ^ << >> < <= > >= == != && || ?? |>"));
}

static bool ends_operand(const struct Token *tok) {
    return (tok->kind == WORD || tok->kind == NUMBER || tok->kind == STRING ||
            one_of(tok, ") ] } ?")) && !starts_operand(tok) && !is(tok, "let");
}

static bool verb(const struct Token *tok) {
    return one_of(tok, "each times map keep find any all count sum sort");
}

static void mark_styles(struct Token *tokens, size_t count) {
    struct Token *prev = tokens;
    for (struct Token *t = tokens + 1; t < tokens + count; t++) {
        if (t->kind == COMMENT) continue;
        if (is(t, "<") && t->style == NORMAL) mark_angles(t, prev);
        if (t->style == NORMAL && (is(t, "|") || is(t, "||"))) {
            if (t->layout_start || starts_operand(prev) || (verb(prev) && is(prev_code(prev), "."))) {
                struct Token *end = t;
                if (is(t, "|")) {
                    end = next_code(t);
                    while (end->kind == WORD) {
                        end = next_code(end);
                        if (!is(end, ",")) break;
                        end = next_code(end);
                    }
                }
                if (is(end, "|")) {
                    t->style = BAR_OPEN;
                    end->style = BAR_CLOSE;
                } else if (end == t) {
                    t->style = BAR_EMPTY;
                }
            }
        }
        if (is(t, "..")) t->style = ends_operand(prev) ? RANGE : PREFIX;
        if (is(t, "[") && !t->breaks && ends_operand(prev)) t->style = INDEX;
        if (one_of(t, "! ~") || (is(t, "-") && (t->layout_start || starts_operand(prev))))
            t->style = PREFIX;
        prev = t;
    }
}

static bool opens(const struct Token *tok) { return one_of(tok, "( [ {"); }
static bool closes(const struct Token *tok) { return one_of(tok, ") ] }"); }

// Keep these two sets in step with continues() in scan.ins. The compiler
// uses the raw tokens here, even when an angle or bar has a different role.
static bool continues(const struct Token *prev, const struct Token *next) {
    return one_of(prev, "( [ { , . .. + - * ** / % & ^ << ~ == != < <= >= && || |> ?? and or not :: -> :") ||
           one_of(next, ". .. :: |> ?? + * ** / % & | ^ << >> == != < <= > >= && || and or =>");
}

static void indent_tokens(struct Token *tokens, size_t count) {
    size_t *layout = NULL, layout_cap = 0, depth = 0;
    size_t *brackets = NULL, bracket_cap = 0, brackets_len = 0;
    struct Token *prev = tokens;
    struct Token *head = tokens;
    size_t indent = 0;
    bool new_line = true;
    for (struct Token *t = tokens + 1; t < tokens + count; t++) {
        new_line = new_line || t->breaks;
        if (t->kind == COMMENT) {
            size_t level = depth;
            while (level && t->column < layout[level - 1]) level--;
            t->indent = brackets_len ? brackets[brackets_len - 1] + 1 : level;
            continue;
        }
        if (new_line && brackets_len) {
            indent = brackets[brackets_len - 1] + 1;
            size_t level = brackets_len;
            for (struct Token *close = t; level && closes(close); close++) {
                indent = brackets[--level];
                if (close[1].breaks) break;
            }
        } else if (new_line) {
            size_t top = depth ? layout[depth - 1] : 0;
            struct Token *kind = is(head, "pub") ? next_code(head) : head;
            bool lambda_body = is(kind, "fn") && one_of(t, "| ||") && !continues(prev, tokens);
            bool alias_target = one_of(kind, "type fn") && is(prev, "=");
            bool continuation = prev->len && t->column > top &&
                                (alias_target || (!lambda_body && continues(prev, t)));
            t->layout_start = !continuation;
            if (!continuation) head = t;
            if (prev->len && t->column > top && !continuation) {
                layout = grow(layout, &layout_cap, depth + 1, sizeof *layout);
                layout[depth++] = t->column;
            } else {
                while (depth && t->column < layout[depth - 1]) depth--;
            }
            indent = depth + continuation;
        }
        if (opens(t)) {
            brackets = grow(brackets, &bracket_cap, brackets_len + 1, sizeof *brackets);
            brackets[brackets_len++] = indent;
        } else if (closes(t) && brackets_len) {
            brackets_len--;
        }
        t->indent = indent;
        new_line = false;
        prev = t;
    }
    // A comment aligned with the next code line belongs to that line even
    // when the layout block has yet to open or the explicit bracket is closing.
    struct Token *next = tokens + count;
    for (struct Token *t = next - 1; t > tokens; t--) {
        if (t->kind != COMMENT) next = t;
        else if ((t->breaks || t == tokens + 1) && t->column == next->column && next->len)
            t->indent = next->indent;
    }
    free(brackets);
    free(layout);
}

static bool space_between(const struct Token *left, const struct Token *right) {
    if (right->kind == COMMENT) return true;
    if (left->len == 1 && left->kind == PUNCT && right->kind == PUNCT) {
        char chars[] = {left->text[0], right->text[0]};
        if (pair(chars)) return true; // Do not fuse distinct scanner tokens.
    }
    if (one_of(right, ") ] , ; : . :: ?") || right->style == ANGLE_OPEN ||
        right->style == ANGLE_CLOSE || right->style == ANGLE_ASSIGN || right->style == BAR_CLOSE ||
        right->style == RANGE || right->style == INDEX)
        return false;
    if (is(right, "??")) {
        // Preserve postfix propagation before a call, index, or subtraction.
        const struct Token *next = right + 1;
        while (next->kind == COMMENT) next++;
        if (left->text + left->len == right->text ||
            (one_of(next, "( [ -") && right->text + right->len == next->text))
            return false;
    }
    if (is(right, "}") && is(left, "{")) return false;
    if (one_of(left, "( [ . ::") || left->style == PREFIX || left->style == RANGE ||
        left->style == ANGLE_OPEN || left->style == BAR_OPEN)
        return false;
    if (is(right, "(") && (left->style == ANGLE_CLOSE || one_of(left, ") ] ?"))) return false;
    if (is(right, "(") && left->kind == WORD)
        return starts_operand(left) || one_of(left, "let for receives defer");
    return true;
}

static void replace_tokens(struct Text *out, const char **from, const char *to,
                           const char *replacement) {
    append(out, *from, (size_t)(to - *from));
    append(out, replacement, strlen(replacement));
}

static bool callback_binding(const struct Token *t, const struct Token *name) {
    return t->kind == WORD && t->len == name->len && !memcmp(t->text, name->text, t->len) &&
           !one_of(t - 1, ". ::") && !one_of(t + 1, ": ::");
}

// A simple interpolation has one identifier and optional field projections.
// Leave other interpolation expressions alone because they can introduce
// scopes, escaped braces, or field labels.
static int callback_interpolation(const struct Token *t, const struct Token *name,
                                  struct Text *out, const char **from) {
    if (t->text[0] != '"') return 0;
    const char *end = t->text + t->len - 1;
    int uses = 0;
    for (const char *p = t->text + 1; p < end; p++) {
        if (*p == '\\') {
            if (p[1] == 'u') return -1;
            p++;
            continue;
        }
        if (*p != '{') continue;
        const char *first = ++p;
        if (!name_start(*first)) return -1;
        while (name_start(*p) || digit(*p)) p++;
        const char *last = p;
        while (*p == '.' && name_start(p[1])) {
            do p++; while (name_start(*p) || digit(*p));
        }
        if (*p != '}' || p[1] == '}') return -1;
        if ((size_t)(last - first) == name->len && !memcmp(first, name->text, name->len)) {
            uses = 1;
            if (out) {
                replace_tokens(out, from, first, "_");
                *from = last;
            }
        }
    }
    return uses;
}

// Rewrite a single expression with one lexical binding.
static struct Token *canonical_callback(struct Token *open, struct Text *out, const char **from) {
    bool braced = is(open, "{");
    struct Token *body = open + 1;
    struct Token implicit = {.text = "it", .len = 2};
    struct Token *name = &implicit;
    if (is(body, "|") && body[1].kind == WORD && is(body + 2, "|")) {
        name = body + 1;
        if (is(name, "_")) return NULL;
        body += 3;
    } else if (!braced) {
        return NULL;
    }
    int depth = 0;
    bool uses_name = false;
    struct Token *close = body;
    for (; close->len && !close->breaks; close++) {
        if (depth == 0 && is(close, braced ? "}" : ")")) break;
        if (close->kind == COMMENT ||
            one_of(close, "{ } ; _ | || let var match if for while return break continue")) return NULL;
        if (close->kind == STRING) {
            int interpolation = callback_interpolation(close, name, NULL, NULL);
            if (interpolation < 0) return NULL;
            uses_name |= interpolation > 0;
        }
        if (depth == 0 && one_of(close, ", =")) return NULL;
        if (opens(close)) depth++;
        if (closes(close) && --depth < 0) return NULL;
        uses_name |= callback_binding(close, name);
    }
    if (close == body || depth || !is(close, braced ? "}" : ")")) return NULL;
    // A placeholder-free value is a thunk for the native Int verbs.
    if (!uses_name && (!braced || (open - 3)->kind != NUMBER)) return NULL;
    replace_tokens(out, from, open->text, "(");
    *from = body->text;
    for (struct Token *t = body; t < close; t++) {
        if (t->kind == STRING) callback_interpolation(t, name, out, from);
        if (callback_binding(t, name)) {
            replace_tokens(out, from, t->text, "_");
            *from = t->text + t->len;
        }
    }
    replace_tokens(out, from, close->text, ")");
    *from = close->text + close->len;
    return close;
}

static bool has_verb_override(const struct Token *tokens, size_t count, const struct Token *verb) {
    for (const struct Token *t = tokens + 1; t + 1 < tokens + count; t++) {
        if (is(t, "import") && !is(t + 1, "std")) return true;
        if (t->len == verb->len && !memcmp(t->text, verb->text, t->len) &&
            one_of(t - 1, "fn ::") && one_of(t + 1, "( <")) return true;
    }
    return false;
}

static bool canonical_source(const char *source, struct Text *out) {
    size_t count;
    struct Token *tokens = scan(source, &count);
    if (!tokens) return false;
    const char *from = source;
    for (struct Token *t = tokens + 1; t < tokens + count; t++) {
        if (tokens + count - t >= 6 && is(t, "fn") && !is(prev_code(t), "extern") && is(t + 1, "main") &&
            is(t + 2, "(") && is(t + 3, ")") && is(t + 4, "->") && is(t + 5, "Unit") &&
            (t[6].breaks || one_of(t + 6, "{ = match with"))) {
            replace_tokens(out, &from, t[1].text + t[1].len, "");
            from = t[5].text + t[5].len;
            t += 5;
        } else if (t >= tokens + 4 && one_of(t, "{ (") && verb(t - 1) && is(t - 2, ".")) {
            if (is(t, "{") && has_verb_override(tokens, count, t - 1)) continue;
            struct Token *end = canonical_callback(t, out, &from);
            if (end) t = end;
        }
    }
    append(out, from, strlen(from) + 1);
    free(tokens);
    return true;
}

static bool format(const char *source, struct Text *out) {
    size_t count;
    struct Token *tokens = scan(source, &count);
    if (!tokens) return false;
    indent_tokens(tokens, count);
    mark_styles(tokens, count);
    for (struct Token *t = tokens + 1; t < tokens + count; t++) {
        if (t == tokens + 1 || t->breaks) {
            if (t != tokens + 1) append(out, "\n\n", t->breaks);
            for (size_t i = 0; i < t->indent; i++) append(out, "  ", 2);
        } else if (space_between(t - 1, t)) {
            append(out, " ", 1);
        }
        size_t len = t->len;
        if (t->kind == COMMENT)
            while (len > 2 && strchr(" \t\r", t->text[len - 1])) len--;
        if (t->style == ANGLE_ASSIGN && t[1].len && !t[1].breaks && t[1].kind != COMMENT)
            append(out, "> =", 3);
        else
            append(out, t->text, len);
    }
    append(out, "\n", 1);
    free(tokens);
    return true;
}

char *instar_format_source(const char *source, size_t *length) {
    struct Text output = {0};
    if (!format(source, &output)) {
        free(output.bytes);
        return NULL;
    }
    *length = output.len;
    append(&output, "", 1);
    return output.bytes;
}

enum Mode { PRINT, CHECK, WRITE };

static void fmt_error(const char *path, const char *message) {
    fprintf(stderr, "instar fmt: %s: %s\n", path, message);
    exit(2);
}

static void fmt_io_error(const char *path) {
    fmt_error(path, strerror(errno));
}

static void replace_source(const char *file, const struct Text *out, mode_t mode) {
    char temp[PATH_MAX];
    const char *slash = strrchr(file, '/');
    int dir_len = slash ? (int)(slash - file + 1) : 0;
    if (snprintf(temp, sizeof temp, "%.*s.instar-fmt.XXXXXX", dir_len, file) >= (int)sizeof temp)
        fmt_error(file, "path too long");
    int fd = mkstemp(temp);
    if (fd < 0) fmt_io_error(file);
    FILE *out_file = fdopen(fd, "wb");
    if (!out_file || fwrite(out->bytes, 1, out->len, out_file) != out->len || fflush(out_file) ||
        fchmod(fd, mode & 0777) || fclose(out_file) || rename(temp, file)) {
        int error = errno;
        unlink(temp);
        fmt_error(file, strerror(error));
    }
}

static bool format_file(const char *file, enum Mode mode, mode_t permissions, bool canonical) {
    struct Text input = {0}, output = {0};
    FILE *in = file ? fopen(file, "rb") : stdin;
    const char *label = file ? file : "<stdin>";
    if (!in) fmt_io_error(label);
    char chunk[8192];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, in))) {
        if (memchr(chunk, 0, n)) fmt_error(label, "source contains a NUL byte");
        append(&input, chunk, n);
    }
    if (ferror(in) || (file && fclose(in))) fmt_io_error(label);
    append(&input, "", 1);
    struct Text rewritten = {0};
    if (canonical) {
        const char *source = input.bytes;
        for (;;) {
            struct Text next = {0};
            if (!canonical_source(source, &next)) fmt_error(label, "unterminated string");
            bool stable = !strcmp(source, next.bytes);
            free(rewritten.bytes);
            rewritten = next;
            if (stable) break;
            source = rewritten.bytes;
        }
    }
    output.bytes = instar_format_source(canonical ? rewritten.bytes : input.bytes, &output.len);
    free(rewritten.bytes);
    if (!output.bytes) fmt_error(label, "unterminated string");
    bool changed = input.len - 1 != output.len || memcmp(input.bytes, output.bytes, output.len);
    if (mode == PRINT) {
        if (fwrite(output.bytes, 1, output.len, stdout) != output.len) fmt_io_error("stdout");
    } else if (changed && mode == CHECK) {
        if (puts(label) == EOF) fmt_io_error("stdout");
    } else if (changed) {
        char target[PATH_MAX];
        if (!realpath(file, target)) fmt_io_error(file);
        replace_source(target, &output, permissions);
    }
    free(output.bytes);
    free(input.bytes);
    return changed && mode == CHECK;
}

static int by_path(const struct dirent **a, const struct dirent **b) {
    return strcmp((*a)->d_name, (*b)->d_name);
}

static bool visible(const char *name) {
    return name[0] != '.' && strcmp(name, "bin");
}

static int visible_entry(const struct dirent *entry) {
    return visible(entry->d_name);
}

static bool format_path(const char *file, enum Mode mode, unsigned depth, bool canonical) {
    if (depth > 64) fmt_error(file, "directory nesting exceeds 64");
    struct stat st;
    if (depth ? lstat(file, &st) : stat(file, &st)) fmt_io_error(file);
    if (S_ISREG(st.st_mode))
        return (!depth || ends(file, ".ins")) && format_file(file, mode, st.st_mode, canonical);
    if (!S_ISDIR(st.st_mode)) {
        if (!depth) fmt_error(file, "expected a regular file or directory");
        return false;
    }
    struct dirent **entries;
    int count = scandir(file, &entries, visible_entry, by_path);
    if (count < 0) fmt_io_error(file);
    bool changed = false;
    for (int i = 0; i < count; i++) {
        char sub[PATH_MAX];
        path(sub, file, entries[i]->d_name);
        changed |= format_path(sub, mode, depth + 1, canonical);
        free(entries[i]);
    }
    free(entries);
    return changed;
}

int instar_driver_fmt(int argc, char **argv) {
    enum Mode mode = PRINT;
    bool from_stdin = false, options = true, canonical = false;
    int paths = 0;
    for (int i = 0; i < argc; i++) {
        const char *arg = argv[i];
        if (options && !strcmp(arg, "--")) {
            options = false;
        } else if (options && !strcmp(arg, "--canonical")) {
            canonical = true;
        } else if (options && !strcmp(arg, "--stdin")) {
            from_stdin = true;
        } else if (options && (!strcmp(arg, "--check") || !strcmp(arg, "-w") || !strcmp(arg, "--write"))) {
            enum Mode next = !strcmp(arg, "--check") ? CHECK : WRITE;
            if (mode != PRINT && mode != next) die("fmt: --check and --write are mutually exclusive");
            mode = next;
        } else {
            if (options && arg[0] == '-') fmt_error(arg, "unknown option");
            argv[paths++] = argv[i];
        }
    }
    if (from_stdin && (paths || mode == WRITE)) die("fmt: --stdin cannot be used with paths or --write");
    bool changed = false;
    if (from_stdin) changed = format_file(NULL, mode, 0, canonical);
    else if (!paths) changed = format_path(".", mode, 0, canonical);
    else for (int i = 0; i < paths; i++) changed |= format_path(argv[i], mode, 0, canonical);
    if (fflush(stdout)) fmt_io_error("stdout");
    return changed;
}

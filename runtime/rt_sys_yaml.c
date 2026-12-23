#include "rt_sys_yaml_internal.h"
#include "rt_internal.h"
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Zero-Dependency Bounded YAML 1.2 -> JSON Transpiler & Parser (std::yaml)
// Handles mappings, sequences, inline []/{}, quoted/plain/block (|, >) scalars,
// comments, booleans, numbers, and null; delegates final Json tree construction
// to lm_json_decode() so duplicate-key & schema invariants match std::json 100%.
// ---------------------------------------------------------------------------

#define RT_SYS_MAX_YAML_BYTES  (1024ULL * 1024ULL)

typedef struct YamlLine {
    int indent;
    const char *text;
    size_t len; // without a trailing comment or spaces
    size_t raw; // the whole line, for block text, where '#' is not a comment
    bool ended; // false for a last line without a line break
} YamlLine;

// `|` or `>`, then an optional `-` or `+` and an optional indentation digit.
typedef struct YamlBlock {
    bool folded;
    char chomp;
    int indent;
} YamlBlock;

static bool yaml_block_header(const char *s, size_t len, YamlBlock *b) {
    if (len == 0 || len > 3 || (s[0] != '|' && s[0] != '>')) return false;
    *b = (YamlBlock){ .folded = s[0] == '>' };
    for (size_t i = 1; i < len; i++) {
        if ((s[i] == '-' || s[i] == '+') && !b->chomp) b->chomp = s[i];
        else if (s[i] >= '1' && s[i] <= '9' && !b->indent) b->indent = s[i] - '0';
        else return false;
    }
    return true;
}

static void yaml_newlines(YamlBuf *b, int n) {
    while (n-- > 0) ybuf_putc(b, '\n');
}

static void yaml_emit_block_text(YamlBuf *out, const YamlLine *lines, int total, int *idx,
                                 int parent_indent, YamlBlock b, const char **err) {
    YamlBuf text = {0};
    // The parent of top-level text is column -1, but its digit counts from column 0.
    int block_indent = b.indent ? (parent_indent > 0 ? parent_indent : 0) + b.indent : -1;
    int blank = 0, widest_blank = 0;
    bool any = false, ended = true, prev_deeper = false;
    for (; *idx < total; (*idx)++) {
        const YamlLine *L = &lines[*idx];
        // A line of spaces is blank up to the text's column. Spaces beyond that are text.
        if (L->raw == 0 && (block_indent < 0 || L->indent <= block_indent)) {
            if (L->indent > widest_blank) widest_blank = L->indent;
            blank += L->ended;
            continue;
        }
        if (L->indent <= parent_indent || L->indent < block_indent) break;
        if (block_indent < 0) {
            if (widest_blank > L->indent) *err = "a YAML text block starts with a blank line wider than its text";
            block_indent = L->indent;
        }
        // Folding joins lines with a space, except around blank and more indented ones.
        bool deeper = L->indent > block_indent || L->text[0] == '\t';
        if (!any) yaml_newlines(&text, blank);
        else if (!b.folded || deeper || prev_deeper) yaml_newlines(&text, blank + 1);
        else if (blank) yaml_newlines(&text, blank);
        else ybuf_putc(&text, ' ');
        for (int s = block_indent; s < L->indent; s++) ybuf_putc(&text, ' ');
        for (size_t c = 0; c < L->raw; c++) ybuf_putc(&text, L->text[c]);
        blank = 0;
        any = true;
        ended = L->ended;
        prev_deeper = deeper;
    }
    if (b.chomp == '+') yaml_newlines(&text, blank + (any && ended ? 1 : 0));
    else if (!b.chomp && any && ended) ybuf_putc(&text, '\n');
    ybuf_json_str(out, text.data ? text.data : "", text.len);
    free(text.data);
}

// Move to the next line with content. False at the end or on an error.
static bool yaml_next(const YamlLine *lines, int total, int *idx, const char **err) {
    while (*idx < total && lines[*idx].len == 0) (*idx)++;
    if (*idx < total && lines[*idx].text[0] == '\t' && !*err) *err = "YAML tabs not allowed for indentation";
    return *idx < total && !*err;
}

static bool yaml_is_item(const YamlLine *L) {
    return L->text[0] == '-' && (L->len == 1 || L->text[1] == ' ' || L->text[1] == '\t');
}

static void yaml_emit_node(YamlBuf *out, YamlLine *lines, int total, int *idx,
                           int min_indent, int depth, const char **err) {
    if (*err) return;
    if (depth > RT_SYS_MAX_YAML_DEPTH) { *err = YAML_TOO_DEEP; return; }
    if (!yaml_next(lines, total, idx, err) || lines[*idx].indent < min_indent) {
        ybuf_puts(out, "null");
        return;
    }

    int base = lines[*idx].indent;
    YamlBlock block;

    // Sequence at `base`
    if (yaml_is_item(&lines[*idx])) {
        ybuf_putc(out, '[');
        bool first = true;
        while (yaml_next(lines, total, idx, err)) {
            YamlLine *cur = &lines[*idx];
            if (cur->indent != base || !yaml_is_item(cur)) break;
            if (!first) ybuf_putc(out, ',');
            first = false;
            size_t skip = 1;
            while (skip < cur->len && (cur->text[skip] == ' ' || cur->text[skip] == '\t')) skip++;
            if (skip == cur->len) {
                (*idx)++;
                yaml_emit_node(out, lines, total, idx, base + 1, depth + 1, err);
            } else if (yaml_block_header(cur->text + skip, cur->len - skip, &block)) {
                (*idx)++;
                yaml_emit_block_text(out, lines, total, idx, base, block, err);
            } else {
                // What follows the dash is a node of its own, at the column where it starts.
                cur->indent += (int)skip;
                cur->text += skip;
                cur->len -= skip;
                cur->raw -= skip;
                yaml_emit_node(out, lines, total, idx, cur->indent, depth + 1, err);
            }
        }
        ybuf_putc(out, ']');
        return;
    }

    // Mapping at `base`
    if (yaml_find_colon(lines[*idx].text, lines[*idx].len, false) > 0) {
        ybuf_putc(out, '{');
        bool first = true;
        while (yaml_next(lines, total, idx, err) && lines[*idx].indent >= base) {
            const YamlLine *cur = &lines[*idx];
            if (cur->indent > base) { *err = "unexpected YAML indentation in mapping"; return; }
            ssize_t col = yaml_find_colon(cur->text, cur->len, false);
            if (col <= 0) break;
            if (!first) ybuf_putc(out, ',');
            first = false;
            yaml_emit_key(out, cur->text, (size_t)col, false, err);
            ybuf_putc(out, ':');
            const char *vp = cur->text + col + 1;
            size_t vl = cur->len - (size_t)col - 1;
            while (vl > 0 && (*vp == ' ' || *vp == '\t')) { vp++; vl--; }
            (*idx)++;
            if (vl == 0) {
                // A sequence may start in the same column as the key that holds it.
                bool same = yaml_next(lines, total, idx, err) && lines[*idx].indent == base &&
                            yaml_is_item(&lines[*idx]);
                yaml_emit_node(out, lines, total, idx, same ? base : base + 1, depth + 1, err);
            } else if (yaml_block_header(vp, vl, &block)) {
                yaml_emit_block_text(out, lines, total, idx, base, block, err);
            } else {
                yaml_emit_scalar(out, vp, vl, false, depth, err);
            }
        }
        ybuf_putc(out, '}');
        return;
    }

    // A scalar, flow value or block text on its own line
    const YamlLine *L = &lines[(*idx)++];
    if (yaml_block_header(L->text, L->len, &block))
        yaml_emit_block_text(out, lines, total, idx, min_indent - 1, block, err);
    else yaml_emit_scalar(out, L->text, L->len, false, depth, err);
}

// A line that starts with `---` or `...` in the first column.
static bool yaml_marker(const char *line, size_t len, const char *mark) {
    return len >= 3 && memcmp(line, mark, 3) == 0 && (len == 3 || line[3] == ' ' || line[3] == '\t');
}

static bool sys_yaml_transpile(const char *src, size_t len, YamlBuf *out, const char **err) {
    if (len > RT_SYS_MAX_YAML_BYTES) { *err = "YAML input exceeds 1 MiB limit"; return false; }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if ((c < ' ' && c != '\t' && c != '\n' && c != '\r') || c == 0x7F) {
            *err = "YAML text holds a control character";
            return false;
        }
    }
    int cap = 128, count = 0;
    YamlLine *lines = (YamlLine *)malloc((size_t)cap * sizeof(YamlLine));
    size_t pos = 0;
    // One document: an optional `---`, the text, and an optional `...`, after which nothing is
    // read. A second `---` is an error, because merging two documents would lose data.
    bool marked = false, content = false, same_line = false;
    while (pos < len) {
        size_t eol = pos;
        while (eol < len && src[eol] != '\n' && src[eol] != '\r') eol++;
        const char *line = src + pos;
        size_t lsz = eol - pos;
        pos = (eol < len) ? eol + 1 : eol;
        if (pos < len && src[eol] == '\r' && src[pos] == '\n') pos++;

        int ind = 0;
        while ((size_t)ind < lsz && line[ind] == ' ') ind++;
        const char *body = line + ind;
        size_t raw = lsz - (size_t)ind;
        bool start = yaml_marker(line, lsz, "---"), end = yaml_marker(line, lsz, "...");
        if (start || end) {
            body += 3;
            raw -= 3;
            while (raw > 0 && (*body == ' ' || *body == '\t')) { body++; raw--; }
        }
        size_t blen = yaml_strip_comment_and_trim(body, raw);
        if ((start && (marked || content)) || (end && blen > 0)) {
            free(lines);
            *err = "YAML holds more than one document";
            return false;
        }
        if (end) break;
        marked |= start;
        content |= blen > 0;
        same_line |= start && blen > 0;
        if (start && blen == 0) continue;

        if (count >= 16384) {
            free(lines);
            *err = "YAML exceeds 16,384 line limit";
            return false;
        }
        if (count == cap) {
            cap *= 2;
            lines = (YamlLine *)realloc(lines, (size_t)cap * sizeof(YamlLine));
        }
        lines[count].indent = ind;
        lines[count].text = body;
        lines[count].len = blen;
        lines[count].raw = raw;
        lines[count].ended = eol < len;
        count++;
    }

    int idx = 0;
    if (yaml_next(lines, count, &idx, err)) {
        if (same_line && (yaml_is_item(&lines[idx]) || yaml_find_colon(lines[idx].text, lines[idx].len, false) > 0))
            *err = "a YAML mapping or list can't start on the '---' line";
        yaml_emit_node(out, lines, count, &idx, 0, 0, err);
        if (yaml_next(lines, count, &idx, err)) *err = "trailing unparsed YAML content";
    } else {
        ybuf_puts(out, "{}");
    }
    free(lines);
    if (out->overflow && !(*err)) *err = "YAML output exceeds 4 MiB limit";
    return !(*err);
}

// The document as JSON text, or an error in *err.
static V yaml_json(V input, const char **err) {
    YamlBuf out = {0};
    *err = NULL;
    bool ok = sys_yaml_transpile(str(input), (size_t)size(input), &out, err);
    if (!ok && !*err) *err = "YAML parse error";
    rt_hold(free, out.data);
    V json = ok ? literal(out.data ? out.data : "{}", out.len) : VUNIT;
    rt_release();
    return json;
}

V instar_sys_yaml_to_json(int n, V *args) {
    if (n < 1) return rt_err(vs("missing YAML input"));
    const char *err;
    V json = yaml_json(args[0], &err);
    return err ? rt_err(vs(err)) : rt_ok(json);
}

V instar_sys_yaml_parse(int n, V *args) {
    if (n < 1) return rt_err(vs("missing YAML input"));
    const char *err;
    V jstr = yaml_json(args[0], &err);
    if (err) return rt_err(vs(err));
    LmFrame fr = { lm_top, &jstr, 1 };
    lm_top = &fr;
    return lm_return(&fr, lm_json_decode(jstr));
}

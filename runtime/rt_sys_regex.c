#include "rt_internal.h"
#include "rt_net_buffer.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    RX_MAX_PATTERN_BYTES = 64 << 10,
    RX_MAX_CODE = 4096,
    RX_MAX_DEPTH = 64,
    RX_MAX_GROUPS = 16,
    RX_SLOTS = (RX_MAX_GROUPS + 1) * 2,
    RX_MAX_RANGES = 4096,
    RX_MAX_LOOKAHEAD_BYTES = 64 << 20,
};

typedef enum { RX_CHAR, RX_CLASS, RX_ANY, RX_BEGIN, RX_END, RX_JUMP, RX_SPLIT, RX_SAVE, RX_MATCH } Op;

typedef struct {
    Op op;
    int next, alt;
    uint32_t arg;
} Inst;

typedef struct { uint32_t low, high; } Range;
typedef struct {
    int base, end;
    unsigned mask;
    bool negate;
} Class;

typedef struct {
    Inst code[RX_MAX_CODE];
    Range ranges[RX_MAX_RANGES];
    Class classes[RX_MAX_CODE];
    int count, range_count, class_count, start, groups;
} Program;

typedef struct {
    Program *p;
    const uint8_t *input;
    int pos, len, depth;
    const char *error;
} Parser;

// Read one scalar from an Instar String. Offsets remain byte offsets.
static uint32_t scalar(const uint8_t *s, int *pos) {
    unsigned lead = s[(*pos)++];
    if (lead < 128) return lead;
    int tail = lead < 224 ? 1 : lead < 240 ? 2 : 3;
    uint32_t value = lead & (0x7fU >> (tail + 1));
    while (tail--) value = (value << 6) | (s[(*pos)++] & 0x3fU);
    return value;
}

static int peek(Parser *p) {
    return p->pos < p->len ? p->input[p->pos] : -1;
}

static bool eat(Parser *p, int c) {
    if (peek(p) != c) return false;
    p->pos++;
    return true;
}

static int emit(Parser *p, Op op, uint32_t arg) {
    if (p->error) return -1;
    if (p->p->count == RX_MAX_CODE) {
        p->error = "regex program too large";
        return -1;
    }
    int i = p->p->count++;
    p->p->code[i] = (Inst){op, -1, -1, arg};
    return i;
}

// An unresolved edge stores the next edge in its patch list. A resolved edge
// stores twice the instruction index, so cloning can relocate both forms.
typedef struct { int start, first, last; } Frag;

static int *edge(Program *p, int ref) {
    return ref % 2 ? &p->code[ref / 2].alt : &p->code[ref / 2].next;
}

static Frag bad(Parser *p, const char *error) {
    if (!p->error) p->error = error;
    return (Frag){-1, -1, -1};
}

static void patch(Program *p, Frag f, int target) {
    for (int ref = f.first; ref >= 0;) {
        int *slot = edge(p, ref);
        ref = *slot;
        *slot = target * 2;
    }
}

static Frag one(Parser *p, Op op, uint32_t arg) {
    int i = emit(p, op, arg);
    return (Frag){i, i * 2, i * 2};
}

static Frag append(Parser *p, Frag left, Frag right) {
    if (p->error) return left;
    patch(p->p, left, right.start);
    return (Frag){left.start, right.first, right.last};
}

static Frag alternate(Parser *p, Frag left, Frag right) {
    int i = emit(p, RX_SPLIT, 0);
    if (i < 0) return left;
    p->p->code[i].next = left.start * 2;
    p->p->code[i].alt = right.start * 2;
    *edge(p->p, left.last) = right.first;
    return (Frag){i, left.first, right.last};
}

static Frag quantify(Parser *p, Frag body, int op, bool lazy) {
    // Give * its own entry split. If the body matches empty, it must be able
    // to reach the loop's exit before a lower-priority consuming alternative.
    if (op == '*') return quantify(p, quantify(p, body, '+', lazy), '?', lazy);
    int i = emit(p, RX_SPLIT, 0);
    if (i < 0) return body;
    *edge(p->p, i * 2 + lazy) = body.start * 2;
    int exit = i * 2 + !lazy;
    if (op == '?') {
        *edge(p->p, body.last) = exit;
        return (Frag){i, body.first, exit};
    }
    patch(p->p, body, i);
    return (Frag){body.start, exit, exit};
}

enum { DIGIT = 1, WORD = 2, SPACE = 4, NOT_DIGIT = 8, NOT_WORD = 16, NOT_SPACE = 32 };

static bool escaped(Parser *p, uint32_t *ch, unsigned *mask) {
    if (p->pos == p->len) return false;
    *ch = scalar(p->input, &p->pos);
    switch (*ch) {
        case 'd': *mask = DIGIT; break;
        case 'w': *mask = WORD; break;
        case 's': *mask = SPACE; break;
        case 'D': *mask = NOT_DIGIT; break;
        case 'W': *mask = NOT_WORD; break;
        case 'S': *mask = NOT_SPACE; break;
        case 'n': *ch = '\n'; break;
        case 'r': *ch = '\r'; break;
        case 't': *ch = '\t'; break;
        case 'f': *ch = '\f'; break;
        case 'v': *ch = '\v'; break;
        default:
            if (!*ch || *ch > 127 || !strchr("\\.^$|?*+()[]{}-", (int)*ch)) return false;
            break;
    }
    return true;
}

static bool class_item(Parser *p, uint32_t *ch, unsigned *mask) {
    if (eat(p, '\\')) return escaped(p, ch, mask);
    if (p->pos == p->len) return false;
    *ch = scalar(p->input, &p->pos);
    return true;
}

static Frag make_class(Parser *p, Class cls) {
    int i = emit(p, RX_CLASS, (uint32_t)p->p->class_count);
    if (i < 0) return bad(p, "regex program too large");
    p->p->classes[p->p->class_count++] = cls;
    return (Frag){i, i * 2, i * 2};
}

static Frag bracket(Parser *p) {
    Class cls = {.base = p->p->range_count, .negate = eat(p, '^')};
    bool first = true;
    while (first || peek(p) != ']') {
        uint32_t low, high;
        unsigned mask = 0;
        if (!class_item(p, &low, &mask)) return bad(p, "invalid or unterminated regex class");
        first = false;
        if (mask) {
            cls.mask |= mask;
            continue;
        }
        high = low;
        if (peek(p) == '-' && p->pos + 1 < p->len && p->input[p->pos + 1] != ']') {
            p->pos++;
            if (!class_item(p, &high, &mask) || mask || high < low)
                return bad(p, "invalid regex class range");
        }
        if (p->p->range_count == RX_MAX_RANGES) return bad(p, "too many regex class ranges");
        p->p->ranges[p->p->range_count++] = (Range){low, high};
    }
    p->pos++;
    cls.end = p->p->range_count;
    return make_class(p, cls);
}

static Frag expression(Parser *p);

static Frag group(Parser *p) {
    if (p->depth >= RX_MAX_DEPTH) return bad(p, "regex groups nested too deeply");
    bool capturing = !eat(p, '?');
    if (!capturing && !eat(p, ':')) return bad(p, "unsupported regex group");
    int index = capturing ? ++p->p->groups : 0;
    if (index > RX_MAX_GROUPS) return bad(p, "too many regex capture groups");
    p->depth++;
    Frag inner = expression(p);
    p->depth--;
    if (!eat(p, ')')) return bad(p, "unterminated regex group");
    if (!capturing || p->error) return inner;
    Frag begin = one(p, RX_SAVE, (uint32_t)index * 2);
    Frag end = one(p, RX_SAVE, (uint32_t)index * 2 + 1);
    return append(p, append(p, begin, inner), end);
}

static Frag atom(Parser *p) {
    uint32_t ch = scalar(p->input, &p->pos);
    switch (ch) {
        case '(': return group(p);
        case '[': return bracket(p);
        case '.': return one(p, RX_ANY, 0);
        case '^': return one(p, RX_BEGIN, 0);
        case '$': return one(p, RX_END, 0);
        case '\\': {
            unsigned mask = 0;
            if (!escaped(p, &ch, &mask)) return bad(p, "invalid regex escape");
            if (mask) return make_class(p, (Class){.mask = mask});
            break;
        }
        case '*': case '+': case '?': case '{': case '}': case ']':
            return bad(p, "unexpected regex metacharacter");
    }
    return one(p, RX_CHAR, ch);
}

static Frag clone_atom(Parser *p, Frag body, int base, int end) {
    int delta = p->p->count - base;
    for (int i = base; i < end; ++i) {
        Inst inst = p->p->code[i];
        int copy = emit(p, inst.op, inst.arg);
        if (copy < 0) return body;
        if (inst.next >= 0) inst.next += delta * 2;
        if (inst.alt >= 0) inst.alt += delta * 2;
        p->p->code[copy] = inst;
    }
    return (Frag){body.start + delta, body.first + delta * 2, body.last + delta * 2};
}

static int count_digits(Parser *p) {
    int count = 0;
    int start = p->pos;
    while (peek(p) >= '0' && peek(p) <= '9') {
        count = count * 10 + (p->input[p->pos++] - '0');
        if (count > RX_MAX_CODE) return -1;
    }
    return p->pos == start ? -1 : count;
}

static Frag repeat_count(Parser *p, Frag body, int base) {
    int min = count_digits(p), max = min;
    if (min < 0) return bad(p, "invalid regex repetition count");
    if (eat(p, ',')) max = peek(p) == '}' ? RX_MAX_CODE + 1 : count_digits(p);
    if (!eat(p, '}') || max < min) return bad(p, "invalid regex repetition range");
    bool lazy = eat(p, '?');
    bool unlimited = max > RX_MAX_CODE;
    int copies = unlimited ? min + 1 : max;
    int end = p->p->count;
    if (copies == 0) return one(p, RX_JUMP, 0);
    // Retain the pristine atom until all copies have been emitted.
    for (int i = 1; i < copies && !p->error; ++i) clone_atom(p, body, base, end);
    if (p->error) return body;

    // Construct optional suffixes backwards. Skipping one skips the rest.
    int exit = emit(p, RX_JUMP, 0);
    if (exit < 0) return body;
    Frag tail = {exit, exit * 2, exit * 2};
    for (int i = copies - 1; i >= 0 && !p->error; --i) {
        int offset = i * (end - base);
        Frag part = {body.start + offset, body.first + offset * 2, body.last + offset * 2};
        if (unlimited && i == min) part = quantify(p, part, '*', lazy);
        if (i < min || unlimited) {
            tail = append(p, part, tail);
            continue;
        }
        int choice = emit(p, RX_SPLIT, 0);
        if (choice < 0) break;
        *edge(p->p, choice * 2 + lazy) = part.start * 2;
        *edge(p->p, choice * 2 + !lazy) = exit * 2;
        tail = append(p, part, tail);
        tail.start = choice;
    }
    return tail;
}

static Frag concatenation(Parser *p) {
    Frag result = {-1, -1, -1};
    while (!p->error && peek(p) >= 0 && peek(p) != ')' && peek(p) != '|') {
        int base = p->p->count;
        Frag next = atom(p);
        if (p->error) return next;
        int op = peek(p);
        if (op == '*' || op == '+' || op == '?') {
            p->pos++;
            next = quantify(p, next, op, eat(p, '?'));
        } else if (eat(p, '{')) {
            next = repeat_count(p, next, base);
        }
        result = result.start < 0 ? next : append(p, result, next);
    }
    return result.start < 0 ? one(p, RX_JUMP, 0) : result;
}

static Frag expression(Parser *p) {
    Frag left = concatenation(p);
    while (!p->error && eat(p, '|')) {
        Frag right = concatenation(p);
        left = alternate(p, left, right);
    }
    return left;
}

static const char *compile(Program *program, V pattern) {
    if (size(pattern) > RX_MAX_PATTERN_BYTES) return "regex pattern too large";
    Parser p = {.p = program, .input = v_bytes_ptr(pattern), .len = size(pattern)};
    Frag body = expression(&p);
    if (p.error) return p.error;
    if (p.pos != p.len) return "unexpected regex closing parenthesis";
    int match = emit(&p, RX_MATCH, 0);
    if (p.error) return p.error;
    patch(program, body, match);
    program->start = body.start;
    return NULL;
}

static bool class_matches(const Program *p, Class cls, uint32_t ch) {
    bool digit = ch >= '0' && ch <= '9';
    bool word = digit || ch == '_' || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
    bool space = ch == ' ' || (ch >= '\t' && ch <= '\r');
    unsigned mask = (digit ? DIGIT : NOT_DIGIT) | (word ? WORD : NOT_WORD) | (space ? SPACE : NOT_SPACE);
    bool match = (mask & cls.mask) != 0;
    for (int i = cls.base; !match && i < cls.end; ++i)
        match = ch >= p->ranges[i].low && ch <= p->ranges[i].high;
    return match != cls.negate;
}

static bool consumes(const Program *p, Inst i, uint32_t ch) {
    switch (i.op) {
        case RX_CHAR: return ch == i.arg;
        case RX_CLASS: return class_matches(p, p->classes[i.arg], ch);
        case RX_ANY: return ch != '\n';
        default: return false;
    }
}

static bool allowed(Op op, int pos, int end) {
    return (op != RX_BEGIN || pos == 0) && (op != RX_END || pos == end);
}

typedef struct { int pc, slots[RX_SLOTS]; } Thread;
typedef struct {
    int count;
    bool seen[RX_MAX_CODE];
    Thread threads[RX_MAX_CODE];
} Wave;
typedef struct { int start, end; } Span;
typedef struct {
    int heads[RX_MAX_CODE];
    int links[RX_MAX_CODE * 2];
    int queue[RX_MAX_CODE];
} Reverse;
typedef enum { MATCH_ONLY, FIND, FIND_ALL, CAPTURES, REPLACE, REPLACE_ALL, SPLIT } Mode;

typedef struct {
    Program program;
    Wave waves[2];
    Thread pending[RX_MAX_CODE];
    const uint8_t *input;
    int len;
    int row_bytes;
    uint8_t *viable;
    Reverse *reverse;
    NetBuf output;
} Regex;

static void regex_free(void *data) {
    Regex *re = data;
    free(re->viable);
    free(re->reverse);
    nb_free(&re->output);
    free(re);
}

static bool bit(const uint8_t *row, int i) {
    return (row[i / 8] & (1 << (i % 8))) != 0;
}

static void mark(uint8_t *row, int i) {
    row[i / 8] |= (uint8_t)(1 << (i % 8));
}

static uint8_t *row_at(Regex *re, int pos) {
    return re->viable + (size_t)pos * re->row_bytes;
}

static void link_reverse(Reverse *r, int source, int target) {
    if (target < 0) return;
    int to = target / 2;
    r->links[source] = r->heads[to];
    r->heads[to] = source;
}

static void fill_row(Regex *re, Reverse *r, int pos) {
    Program *p = &re->program;
    uint8_t *row = row_at(re, pos);
    int next = pos;
    uint32_t ch = pos < re->len ? scalar(re->input, &next) : 0;
    uint8_t *future = row_at(re, next);
    int queued = 0;
    for (int i = 0; i < p->count; ++i) {
        Inst inst = p->code[i];
        if (inst.op == RX_MATCH ||
            (pos < re->len && inst.next >= 0 && bit(future, inst.next / 2) && consumes(p, inst, ch))) {
            mark(row, i);
            r->queue[queued++] = i;
        }
    }
    for (int i = 0; i < queued; ++i) {
        for (int edge_ref = r->heads[r->queue[i]]; edge_ref >= 0; edge_ref = r->links[edge_ref]) {
            int from = edge_ref / 2;
            if (bit(row, from) || !allowed(p->code[from].op, pos, re->len)) continue;
            mark(row, from);
            r->queue[queued++] = from;
        }
    }
}

// A backwards reachability pass lets repeated searches discard hopeless paths
// up front. For example, finding all matches of a.*z|a in many a's must not scan
// to the end again for every a. Each scalar and instruction is visited a
// bounded number of times in this pass and the following ordered VM scans.
static const char *build_viability(Regex *re) {
    Program *p = &re->program;
    re->row_bytes = (p->count + 7) / 8;
    size_t rows = (size_t)re->len + 1;
    if (rows > RX_MAX_LOOKAHEAD_BYTES / (size_t)re->row_bytes)
        return "regex input and pattern exceed the scan limit";
    re->viable = calloc(rows, (size_t)re->row_bytes);
    if (!re->viable) return "out of memory";

    Reverse *r = malloc(sizeof(*r));
    if (!r) return "out of memory";
    for (int i = 0; i < p->count; ++i) r->heads[i] = -1;
    for (int i = 0; i < p->count; ++i) {
        Inst inst = p->code[i];
        if (inst.op >= RX_BEGIN && inst.op < RX_MATCH) link_reverse(r, i * 2, inst.next);
        if (inst.op == RX_SPLIT) link_reverse(r, i * 2 + 1, inst.alt);
    }
    re->reverse = r;
    for (int pos = re->len;;) {
        fill_row(re, r, pos);
        rt_charge(1 + p->count / 8);
        if (pos == 0) break;
        do { pos--; } while (pos > 0 && (re->input[pos] & 0xc0) == 0x80);
    }
    free(r);
    re->reverse = NULL;
    return NULL;
}

static void reset_wave(Wave *wave, int count) {
    wave->count = 0;
    memset(wave->seen, 0, (size_t)count * sizeof(wave->seen[0]));
}

// Expand epsilon instructions in priority order. The first thread to reach an
// instruction wins, since later threads have the same continuation.
static void enqueue(Regex *re, Wave *wave, int pos, Thread t, bool groups) {
    const Program *p = &re->program;
    const uint8_t *row = re->viable ? row_at(re, pos) : NULL;
    int saved = 0;
    for (;;) {
        int pc = t.pc;
        if (!wave->seen[pc] && (!row || bit(row, pc))) {
            wave->seen[pc] = true;
            Inst i = p->code[pc];
            switch (i.op) {
                case RX_SPLIT:
                    t.pc = i.alt / 2;
                    re->pending[saved++] = t;
                    t.pc = i.next / 2;
                    continue;
                case RX_SAVE:
                    if (groups) t.slots[i.arg] = pos;
                    t.pc = i.next / 2;
                    continue;
                case RX_BEGIN: case RX_END: case RX_JUMP:
                    if (allowed(i.op, pos, re->len)) {
                        t.pc = i.next / 2;
                        continue;
                    }
                    break;
                default:
                    wave->threads[wave->count++] = t;
                    break;
            }
        }
        if (saved == 0) return;
        t = re->pending[--saved];
    }
}

static bool search(Regex *re, int from, int *hit, bool groups, bool any) {
    Program *p = &re->program;
    Wave *current = &re->waves[0], *next = &re->waves[1];
    reset_wave(current, p->count);
    bool matched = false;
    Thread start = { .pc = p->start };
    for (int i = 0; i < RX_SLOTS; ++i) start.slots[i] = -1;

    for (int pos = from;;) {
        if (!matched) {
            start.slots[0] = pos;
            enqueue(re, current, pos, start, groups);
        }
        reset_wave(next, p->count);
        int after = pos;
        uint32_t ch = pos < re->len ? scalar(re->input, &after) : 0;
        for (int i = 0; i < current->count; ++i) {
            Thread t = current->threads[i];
            Inst inst = p->code[t.pc];
            if (inst.op == RX_MATCH) {
                if (any) return true;
                t.slots[1] = pos;
                memcpy(hit, t.slots, (size_t)(groups ? (p->groups + 1) * 2 : 2) * sizeof(*hit));
                matched = true;
                break;
            }
            if (pos < re->len && consumes(p, inst, ch)) {
                t.pc = inst.next / 2;
                enqueue(re, next, after, t, groups);
            }
        }
        rt_charge(1 + p->count / 8);
        if (pos == re->len || (matched && next->count == 0)) return matched;
        Wave *swap = current;
        current = next;
        next = swap;
        pos = after;
    }
}

static V subtext(Regex *re, Span span) {
    return literal((const char *)re->input + span.start, (size_t)(span.end - span.start));
}

static V match_record(Regex *re, Span span) {
    static const char *keys[] = {"start", "end", "text"};
    V fields[] = {vi(span.start), vi(span.end), subtext(re, span)};
    LmFrame frame = {lm_top, fields, 3};
    lm_top = &frame;
    return lm_return(&frame, record("regex::Match", 3, keys, fields, VUNIT));
}

static V capture_list(Regex *re, const int *hit) {
    int count = re->program.groups + 1;
    V list = lm_list_sized(count);
    LmFrame frame = {lm_top, &list, 1};
    lm_top = &frame;
    for (int i = 0; i < count; ++i) {
        int lo = hit[i * 2], hi = hit[i * 2 + 1];
        V value = lo < 0 ? rt_none() : rt_some(subtext(re, (Span){lo, hi}));
        lm_list_put(list, i, value);
    }
    return lm_return(&frame, rt_some(list));
}

static V span_list(Regex *re, Mode mode) {
    int count = (int)(re->output.len / sizeof(Span));
    const Span *spans = (const Span *)re->output.data;
    V list = lm_list_sized(count);
    LmFrame frame = {lm_top, &list, 1};
    lm_top = &frame;
    for (int i = 0; i < count; ++i) {
        V value = mode == SPLIT ? subtext(re, spans[i]) : match_record(re, spans[i]);
        lm_list_put(list, i, value);
        rt_charge(1);
    }
    return lm_return(&frame, list);
}

static bool append_span(Regex *re, Span span, bool text) {
    return text ? nb_append(&re->output, re->input + span.start, (size_t)(span.end - span.start))
                : nb_append(&re->output, &span, sizeof(span));
}

// Pass a null match to validate the template, including when there are no matches.
static const char *expand(Regex *re, V template, const int *hit) {
    const uint8_t *text = v_bytes_ptr(template);
    int len = size(template);
    for (int i = 0; i < len;) {
        int begin = i++;
        if (text[begin] != '$' || i == len) {
            while (i < len && text[i] != '$') ++i;
        } else if (text[i] == '$') {
            ++i;
            ++begin;
        } else if (text[i] >= '0' && text[i] <= '9') {
            int group = 0;
            do {
                group = group * 10 + text[i++] - '0';
                if (group > re->program.groups) return "unknown regex replacement group";
            } while (i < len && text[i] >= '0' && text[i] <= '9');
            if (hit && hit[group * 2] >= 0 &&
                !append_span(re, (Span){hit[group * 2], hit[group * 2 + 1]}, true))
                return "regex output too large or unavailable";
            continue;
        }
        if (hit && !nb_append(&re->output, text + begin, (size_t)(i - begin)))
            return "regex output too large or unavailable";
    }
    return NULL;
}

static V collect(Regex *re, Mode mode, V template) {
    bool replace = mode == REPLACE || mode == REPLACE_ALL;
    const char *error = replace ? expand(re, template, NULL) : NULL;
    int hit[RX_SLOTS];
    int from = 0, copied = 0;
    while (!error && search(re, from, hit, replace, false)) {
        Span match = {hit[0], hit[1]};
        Span gap = {copied, match.start};
        if (!append_span(re, mode == FIND_ALL ? match : gap, replace)) break;
        copied = match.end;
        if (replace) error = expand(re, template, hit);
        if (mode == REPLACE || (match.start == match.end && match.end == re->len)) break;
        from = match.end;
        if (match.start == match.end) scalar(re->input, &from);
    }
    if (!error && mode != FIND_ALL) (void)append_span(re, (Span){copied, re->len}, replace);
    if (error || re->output.oom)
        return rt_err(vs(error ? error : "regex output too large or unavailable"));
    if (replace) {
        const char *data = re->output.data ? (const char *)re->output.data : "";
        return rt_ok(literal(data, re->output.len));
    }
    return rt_ok(span_list(re, mode));
}

static V run_regex(V *args, Mode mode) {
    Regex *re = calloc(1, sizeof(*re));
    if (!re) return rt_err(vs("out of memory"));
    rt_hold(regex_free, re);
    re->input = v_bytes_ptr(args[1]);
    re->len = size(args[1]);
    nb_init(&re->output, INT_MAX - 1);

    const char *error = compile(&re->program, args[0]);
    if (!error && (mode == FIND_ALL || mode == REPLACE_ALL || mode == SPLIT))
        error = build_viability(re);

    V result;
    if (error) result = rt_err(vs(error));
    else if (mode == MATCH_ONLY) result = rt_ok(vb(search(re, 0, NULL, false, true)));
    else if (mode == FIND || mode == CAPTURES) {
        int hit[RX_SLOTS];
        if (!search(re, 0, hit, mode == CAPTURES, false)) result = rt_ok(rt_none());
        else if (mode == CAPTURES) result = rt_ok(capture_list(re, hit));
        else result = rt_ok(rt_some(match_record(re, (Span){hit[0], hit[1]})));
    } else {
        result = collect(re, mode, mode == REPLACE || mode == REPLACE_ALL ? args[2] : VUNIT);
    }
    rt_release();
    return result;
}

V instar_sys_regex_is_match(int n, V *args) {
    (void)n;
    return run_regex(args, MATCH_ONLY);
}

V instar_sys_regex_find(int n, V *args) {
    (void)n;
    return run_regex(args, FIND);
}

V instar_sys_regex_find_all(int n, V *args) {
    (void)n;
    return run_regex(args, FIND_ALL);
}

V instar_sys_regex_captures(int n, V *args) {
    (void)n;
    return run_regex(args, CAPTURES);
}

V instar_sys_regex_replace(int n, V *args) {
    (void)n;
    return run_regex(args, REPLACE);
}

V instar_sys_regex_replace_all(int n, V *args) {
    (void)n;
    return run_regex(args, REPLACE_ALL);
}

V instar_sys_regex_split(int n, V *args) {
    (void)n;
    return run_regex(args, SPLIT);
}

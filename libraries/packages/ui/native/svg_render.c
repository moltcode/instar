#include "svg_render.h"
#include "edge_math.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_SVG_BYTES = 128 * 1024, MAX_NODES = 1024, MAX_DEPTH = 32,
    MAX_SEGMENTS = 16384, MAX_SIDE = 4096, MAX_PIXELS = 1024 * 1024,
    MAX_LAYER_PIXELS = 4 * MAX_PIXELS, MAX_CACHE_ENTRIES = 512, MAX_CACHE_BYTES = 2 * 1024 * 1024,
};

typedef struct { const char *at, *end; } Span;
typedef struct { double x, y; } Point;
typedef struct { double x0, y0, x1, y1; } Box;
typedef struct {
    Span name, attrs;
    int parent, child, next, tail;
} Node;
typedef struct {
    Node nodes[MAX_NODES + 1];
    int count;
} Document;
typedef struct {
    SvgSegment *items;
    size_t count, capacity;
} Path;

static const SvgMatrix identity = {1, 0, 0, 1, 0, 0};
static const double pi = 3.14159265358979323846;

static void skip_space(Span *s) {
    while (s->at < s->end && isspace((unsigned char)*s->at)) s->at++;
}

static void skip_separator(Span *s) {
    skip_space(s);
    if (s->at < s->end && *s->at == ',') {
        s->at++;
        skip_space(s);
    }
}

static Span trim(Span s) {
    skip_space(&s);
    while (s.at < s.end && isspace((unsigned char)s.end[-1])) s.end--;
    return s;
}

static bool equal(Span a, Span b) {
    size_t len = a.end - a.at;
    return len == (size_t)(b.end - b.at) && (!len || memcmp(a.at, b.at, len) == 0);
}

static bool is(Span s, const char *word) {
    return equal(s, (Span){word, word + strlen(word)});
}

static bool starts(Span s, const char *word) {
    size_t len = strlen(word);
    return (size_t)(s.end - s.at) >= len && memcmp(s.at, word, len) == 0;
}

static Span empty(void) {
    const char *s = "";
    return (Span){s, s};
}

static Span name(Span *s) {
    const char *begin = s->at;
    while (s->at < s->end) {
        unsigned char c = *s->at;
        if (!(isalnum(c) || c == '_' || c == ':' || c == '-' || c == '.')) break;
        s->at++;
    }
    return (Span){begin, s->at};
}

static bool until(Span *s, const char *end) {
    while (s->at < s->end && !starts(*s, end)) s->at++;
    if (s->at == s->end) return false;
    s->at += strlen(end);
    return true;
}

static bool quoted(Span *s, Span *value) {
    if (s->at == s->end || (*s->at != '\'' && *s->at != '"')) return false;
    char quote = *s->at++;
    const char *start = s->at;
    const char *end = memchr(start, quote, s->end - start);
    if (!end) return false;
    *value = (Span){start, end};
    s->at = end + 1;
    return true;
}

static Span attr(const Node *node, const char *key) {
    Span s = node->attrs;
    while (s.at < s.end) {
        skip_space(&s);
        Span n = name(&s), value;
        skip_space(&s);
        if (s.at == s.end || *s.at++ != '=') break;
        skip_space(&s);
        if (!quoted(&s, &value)) break;
        if (is(n, key)) return trim(value);
    }
    return empty();
}

static Span property(const Node *node, const char *key) {
    Span css = attr(node, "style"), value = attr(node, key);
    while (css.at < css.end) {
        const char *end = memchr(css.at, ';', css.end - css.at);
        if (!end) end = css.end;
        const char *colon = memchr(css.at, ':', end - css.at);
        if (colon && is(trim((Span){css.at, colon}), key))
            value = trim((Span){colon + 1, end});
        css.at = end == css.end ? end : end + 1;
    }
    return value;
}

static bool parse_document(Document *doc, Span input) {
    int parent = 0, depth = 0;
    if (starts(input, "\xef\xbb\xbf")) input.at += 3;
    while (input.at < input.end) {
        const char *tag = memchr(input.at, '<', input.end - input.at);
        if (!tag) break;
        input.at = tag + 1;
        if (starts(input, "!--")) {
            if (!until(&input, "-->")) return false;
            continue;
        }
        if (starts(input, "?")) {
            if (!until(&input, "?>")) return false;
            continue;
        }
        if (starts(input, "![CDATA[")) {
            if (!until(&input, "]]>")) return false;
            continue;
        }
        if (starts(input, "!")) return false; // No DTD or entity processing.
        bool closing = starts(input, "/");
        input.at += closing;
        Span tag_name = name(&input);
        if (tag_name.at == tag_name.end) return false;
        skip_space(&input);
        if (closing) {
            if (!parent || !equal(doc->nodes[parent].name, tag_name) ||
                input.at == input.end || *input.at++ != '>') return false;
            parent = doc->nodes[parent].parent;
            depth--;
            continue;
        }

        const char *attrs = input.at;
        while (input.at < input.end && *input.at != '>' && *input.at != '/') {
            Span key = name(&input), value;
            skip_space(&input);
            if (key.at == key.end || input.at == input.end || *input.at++ != '=') return false;
            skip_space(&input);
            if (!quoted(&input, &value)) return false;
            skip_space(&input);
        }
        const char *attrs_end = input.at;
        bool self_closing = starts(input, "/");
        input.at += self_closing;
        if (input.at == input.end || *input.at++ != '>' || doc->count == MAX_NODES ||
            depth == MAX_DEPTH || (!parent && doc->count)) return false;
        int index = ++doc->count;
        doc->nodes[index] = (Node){.name = tag_name, .attrs = {attrs, attrs_end}, .parent = parent};
        Node *container = &doc->nodes[parent];
        if (container->tail) doc->nodes[container->tail].next = index;
        else container->child = index;
        container->tail = index;
        if (!self_closing) {
            parent = index;
            depth++;
        }
    }
    return !parent && doc->count && is(doc->nodes[1].name, "svg");
}

static bool digit(Span s) {
    return s.at < s.end && *s.at >= '0' && *s.at <= '9';
}

// SVG numbers are locale-independent. Leaving the sign or dot of the next
// number unconsumed also handles compact paths such as "m.5-.5".
static bool number(Span *s, double *out) {
    Span p = *s;
    skip_separator(&p);
    bool negative = starts(p, "-");
    if (negative || starts(p, "+")) p.at++;
    const char *start = p.at;
    double value = 0;
    while (digit(p)) value = value * 10 + (*p.at++ - '0');
    bool digits = p.at != start;
    if (starts(p, ".")) {
        p.at++;
        double place = 0.1;
        while (digit(p)) {
            value += (*p.at++ - '0') * place;
            place *= 0.1;
            digits = true;
        }
    }
    if (!digits) return false;
    if (starts(p, "e") || starts(p, "E")) {
        Span exp = {p.at + 1, p.end};
        bool inverse = starts(exp, "-");
        if (inverse || starts(exp, "+")) exp.at++;
        if (digit(exp)) {
            int power = 0;
            while (digit(exp)) {
                int next = *exp.at++ - '0';
                if (power <= 300) power = power * 10 + next;
            }
            if (power > 300) return false;
            value *= pow(10, inverse ? -power : power);
            p = exp;
        }
    }
    if (!isfinite(value) || value > 1e7) return false;
    *s = p;
    *out = negative ? -value : value;
    return true;
}

static bool numbers(Span *s, double *values, size_t count) {
    for (size_t i = 0; i < count; i++)
        if (!number(s, &values[i])) return false;
    return true;
}

static double length(Span s, double fallback, double basis) {
    double value;
    if (!number(&s, &value)) return fallback;
    s = trim(s);
    if (is(s, "%")) return value * basis / 100;
    return is(s, "") || is(s, "px") ? value : fallback;
}

static SvgMatrix multiply(SvgMatrix a, SvgMatrix b) {
    return (SvgMatrix){a.a * b.a + a.c * b.b, a.b * b.a + a.d * b.b,
                       a.a * b.c + a.c * b.d, a.b * b.c + a.d * b.d,
                       a.a * b.x + a.c * b.y + a.x, a.b * b.x + a.d * b.y + a.y};
}

static bool matrix_valid(SvgMatrix m) {
    return fabs(m.a) <= 1e9 && fabs(m.b) <= 1e9 && fabs(m.c) <= 1e9 &&
           fabs(m.d) <= 1e9 && fabs(m.x) <= 1e9 && fabs(m.y) <= 1e9 &&
           fabs(m.a * m.d - m.b * m.c) > 1e-18;
}

static SvgMatrix transform(Span s) {
    SvgMatrix result = identity;
    skip_space(&s);
    while (s.at < s.end) {
        Span key = name(&s);
        skip_space(&s);
        if (s.at == s.end || *s.at++ != '(') return identity;
        double p[6];
        size_t n = 0;
        while (n < 6 && number(&s, &p[n])) n++;
        skip_space(&s);
        if (s.at == s.end || *s.at++ != ')') return identity;
        SvgMatrix m = identity;
        if (is(key, "matrix") && n == 6) {
            m = (SvgMatrix){p[0], p[1], p[2], p[3], p[4], p[5]};
        } else if (is(key, "translate") && (n == 1 || n == 2)) {
            m.x = p[0]; m.y = n == 2 ? p[1] : 0;
        } else if (is(key, "scale") && (n == 1 || n == 2)) {
            m.a = p[0]; m.d = n == 2 ? p[1] : p[0];
        } else if (is(key, "rotate") && (n == 1 || n == 3)) {
            double angle = p[0] * pi / 180;
            m.a = m.d = cos(angle);
            m.b = sin(angle); m.c = -m.b;
            if (n == 3) {
                m.x = p[1] - m.a * p[1] - m.c * p[2];
                m.y = p[2] - m.b * p[1] - m.d * p[2];
            }
        } else if (is(key, "skewX") && n == 1) {
            m.c = tan(p[0] * pi / 180);
        } else if (is(key, "skewY") && n == 1) {
            m.b = tan(p[0] * pi / 180);
        } else {
            return identity;
        }
        result = multiply(result, m);
        skip_separator(&s);
    }
    return result;
}

static Point plus(Point a, Point b) {
    return (Point){a.x + b.x, a.y + b.y};
}

static Point reflect(Point a, Point around) {
    return (Point){2 * around.x - a.x, 2 * around.y - a.y};
}

static bool segment(Path *path, SvgSegment item) {
    if (path->count == MAX_SEGMENTS) return false;
    if (path->count == path->capacity) {
        size_t capacity = path->capacity ? 2 * path->capacity : 32;
        SvgSegment *items = realloc(path->items, capacity * sizeof(*items));
        if (!items) return false;
        path->items = items;
        path->capacity = capacity;
    }
    path->items[path->count++] = item;
    return true;
}

static bool point(Path *path, char op, Point p) {
    return segment(path, (SvgSegment){op, {p.x, p.y}});
}

static bool cubic(Path *path, Point a, Point b, Point end) {
    return segment(path, (SvgSegment){'C', {a.x, a.y, b.x, b.y, end.x, end.y}});
}

static bool close_path(Path *path) {
    return segment(path, (SvgSegment){.op = 'Z'});
}

static Point arc_point(Point center, double c, double s, double x, double y) {
    return (Point){center.x + c * x - s * y, center.y + s * x + c * y};
}

// SVG endpoint arcs are normalized to center form, then split into cubics.
static bool arc(Path *path, Point start, double rx, double ry, double rotation, bool large, bool sweep, Point end) {
    if (start.x == end.x && start.y == end.y) return true;
    rx = fabs(rx);
    ry = fabs(ry);
    if (rx < 1e-9 || ry < 1e-9) return point(path, 'L', end);
    double angle = rotation * pi / 180, c = cos(angle), s = sin(angle);
    double dx = (start.x - end.x) / 2, dy = (start.y - end.y) / 2;
    double x = (c * dx + s * dy) / rx, y = (-s * dx + c * dy) / ry;
    double sum = x * x + y * y;
    if (sum <= 1e-24) return point(path, 'L', end);
    if (sum > 1) {
        double scale = sqrt(sum);
        rx *= scale; ry *= scale;
        x /= scale; y /= scale;
        sum = 1;
    }
    double factor = sqrt(fmax(0, 1 / sum - 1)) * (large == sweep ? -1 : 1);
    double cx = factor * y, cy = -factor * x;
    Point midpoint = {(start.x + end.x) / 2, (start.y + end.y) / 2};
    Point center = arc_point(midpoint, c, s, rx * cx, ry * cy);
    double first = atan2(y - cy, x - cx);
    double delta = atan2(-y - cy, -x - cx) - first;
    if (sweep && delta < 0) delta += 2 * pi;
    if (!sweep && delta > 0) delta -= 2 * pi;
    int count = (int)ceil(fabs(delta) / (pi / 2));
    if (!count) return point(path, 'L', end);
    double step = delta / count, k = 4.0 / 3 * tan(step / 4);
    for (int i = 0; i < count; i++) {
        double a = first + i * step, b = a + step;
        Point p = arc_point(center, c, s, rx * (cos(a) - k * sin(a)), ry * (sin(a) + k * cos(a)));
        Point q = arc_point(center, c, s, rx * (cos(b) + k * sin(b)), ry * (sin(b) - k * cos(b)));
        Point next = i + 1 == count ? end : arc_point(center, c, s, rx * cos(b), ry * sin(b));
        if (!cubic(path, p, q, next)) return false;
    }
    return true;
}

static bool flag(Span *s, double *value) {
    skip_separator(s);
    if (!(starts(*s, "0") || starts(*s, "1"))) return false;
    *value = *s->at++ - '0';
    return true;
}

static bool path_data(Path *path, Span s) {
    Point head = {0}, origin = {0}, control = {0};
    char cmd = 0, previous = 0;
    skip_space(&s);
    while (s.at < s.end) {
        if (isalpha((unsigned char)*s.at)) cmd = *s.at++;
        if (!cmd) return false;
        bool rel = islower((unsigned char)cmd) != 0;
        char op = (char)toupper((unsigned char)cmd);
        if (!path->count && op != 'M') return false;
        double v[7];
        Point offset = rel ? head : (Point){0}, end = head;
        switch (op) {
        case 'M':
        case 'L':
            if (!numbers(&s, v, 2)) return false;
            end = plus(offset, (Point){v[0], v[1]});
            if (!point(path, op, end)) return false;
            if (op == 'M') {
                origin = end;
                cmd = rel ? 'l' : 'L';
            }
            break;
        case 'H':
        case 'V':
            if (!number(&s, v)) return false;
            if (op == 'H') end.x = offset.x + v[0];
            else end.y = offset.y + v[0];
            if (!point(path, 'L', end)) return false;
            break;
        case 'C':
        case 'S': {
            Point first = (previous == 'C' || previous == 'S') ? reflect(control, head) : head;
            if (op == 'C') {
                if (!numbers(&s, v, 2)) return false;
                first = plus(offset, (Point){v[0], v[1]});
            }
            if (!numbers(&s, v, 4)) return false;
            control = plus(offset, (Point){v[0], v[1]});
            end = plus(offset, (Point){v[2], v[3]});
            if (!cubic(path, first, control, end)) return false;
            break;
        }
        case 'Q':
        case 'T':
            if (op == 'Q') {
                if (!numbers(&s, v, 2)) return false;
                control = plus(offset, (Point){v[0], v[1]});
            } else {
                control = (previous == 'Q' || previous == 'T') ? reflect(control, head) : head;
            }
            if (!numbers(&s, v, 2)) return false;
            end = plus(offset, (Point){v[0], v[1]});
            if (!segment(path, (SvgSegment){'Q', {control.x, control.y, end.x, end.y}})) return false;
            break;
        case 'A':
            if (!numbers(&s, v, 3) || !flag(&s, &v[3]) || !flag(&s, &v[4]) ||
                !numbers(&s, v + 5, 2)) return false;
            end = plus(offset, (Point){v[5], v[6]});
            if (!arc(path, head, v[0], v[1], v[2], v[3] != 0, v[4] != 0, end)) return false;
            break;
        case 'Z':
            if (!close_path(path)) return false;
            end = origin;
            cmd = 0;
            break;
        default: return false;
        }
        head = end;
        previous = op;
        skip_separator(&s);
    }
    return true;
}

static bool ellipse(Path *path, Point center, double rx, double ry) {
    Point first = {center.x + rx, center.y}, opposite = {center.x - rx, center.y};
    return point(path, 'M', first) &&
           arc(path, first, rx, ry, 0, false, true, opposite) &&
           arc(path, opposite, rx, ry, 0, false, true, first) && close_path(path);
}

static bool rectangle(Path *path, double x, double y, double w, double h, double rx, double ry) {
    rx = fmin(fmax(rx, 0), w / 2);
    ry = fmin(fmax(ry, 0), h / 2);
    if (!rx || !ry) rx = ry = 0;
    Point corners[] = {{x + rx, y}, {x + w - rx, y}, {x + w, y + ry}, {x + w, y + h - ry},
                       {x + w - rx, y + h}, {x + rx, y + h}, {x, y + h - ry}, {x, y + ry}};
    if (!point(path, 'M', corners[0])) return false;
    for (int i = 1; i <= 8; i++) {
        Point to = corners[i % 8];
        if (i % 2) {
            if (!point(path, 'L', to)) return false;
        } else if (rx && !arc(path, corners[i - 1], rx, ry, 0, false, true, to)) {
            return false;
        }
    }
    return close_path(path);
}

static double coord(const Node *node, const char *key, double basis) {
    return length(attr(node, key), 0, basis);
}

static bool geometry(Path *path, const Node *node, double w, double h) {
    Span kind = node->name;
    if (is(kind, "path")) return path_data(path, attr(node, "d"));
    if (is(kind, "line")) {
        return point(path, 'M', (Point){coord(node, "x1", w), coord(node, "y1", h)}) &&
               point(path, 'L', (Point){coord(node, "x2", w), coord(node, "y2", h)});
    }
    if (is(kind, "polygon") || is(kind, "polyline")) {
        Span s = attr(node, "points");
        double p[2];
        while (s.at < s.end) {
            if (!numbers(&s, p, 2) || !point(path, path->count ? 'L' : 'M', (Point){p[0], p[1]}))
                return false;
            skip_separator(&s);
        }
        return !path->count || !is(kind, "polygon") || close_path(path);
    }
    if (is(kind, "circle") || is(kind, "ellipse")) {
        Point center = {coord(node, "cx", w), coord(node, "cy", h)};
        double r = coord(node, "r", hypot(w, h) / sqrt(2));
        double rx = is(kind, "circle") ? r : coord(node, "rx", w);
        double ry = is(kind, "circle") ? r : coord(node, "ry", h);
        return rx <= 0 || ry <= 0 || ellipse(path, center, rx, ry);
    }
    if (is(kind, "rect")) {
        double width = coord(node, "width", w), height = coord(node, "height", h);
        double rx = length(attr(node, "rx"), -1, w), ry = length(attr(node, "ry"), -1, h);
        if (rx < 0) rx = ry;
        if (ry < 0) ry = rx;
        return width <= 0 || height <= 0 ||
               rectangle(path, coord(node, "x", w), coord(node, "y", h), width, height, rx, ry);
    }
    return true;
}

static int hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static double clamp(double v, double low, double high) {
    return fmin(high, fmax(low, v));
}

static uint32_t color(Span s, uint32_t fallback) {
    if (is(s, "none") || is(s, "transparent")) return 0;
    if (starts(s, "#")) {
        unsigned n = (unsigned)(s.end - ++s.at);
        uint32_t value = 0;
        if (n != 3 && n != 4 && n != 6 && n != 8) return fallback;
        for (unsigned i = 0; i < n; i++) {
            int digit = hex((unsigned char)s.at[i]);
            if (digit < 0) return fallback;
            value = n <= 4 ? (value << 8) | (17 * digit) : (value << 4) | digit;
        }
        return (n == 3 || n == 6) ? (value << 8) | 255 : value;
    }
    bool alpha = starts(s, "rgba(");
    if (alpha || starts(s, "rgb(")) {
        s.at += alpha ? 5 : 4;
        uint32_t value = 0;
        for (int i = 0; i < 3 + alpha; i++) {
            double v;
            if (!number(&s, &v)) return fallback;
            if (starts(s, "%")) {
                v *= i == 3 ? 0.01 : 2.55;
                s.at++;
            }
            value = (value << 8) | (uint32_t)lround(clamp(v * (i == 3 ? 255 : 1), 0, 255));
        }
        return starts(trim(s), ")") ? (alpha ? value : (value << 8) | 255) : fallback;
    }
    static const struct { const char *name; uint32_t rgb; } named[] = {
        {"black", 0x000000}, {"white", 0xffffff}, {"red", 0xff0000}, {"green", 0x008000},
        {"blue", 0x0000ff}, {"yellow", 0xffff00}, {"gray", 0x808080}, {"grey", 0x808080},
        {"silver", 0xc0c0c0}, {"maroon", 0x800000}, {"purple", 0x800080}, {"fuchsia", 0xff00ff},
        {"lime", 0x00ff00}, {"olive", 0x808000}, {"navy", 0x000080}, {"teal", 0x008080},
        {"aqua", 0x00ffff}, {"orange", 0xffa500},
    };
    for (size_t i = 0; i < sizeof(named) / sizeof(*named); i++)
        if (is(s, named[i].name)) return (named[i].rgb << 8) | 255;
    return fallback;
}

typedef struct {
    SvgStyle ink;
    uint32_t current_color;
    double fill_opacity, stroke_opacity;
    bool current_fill, current_stroke, hidden;
} Style;

static const Style default_style = {
    .ink = {.fill = 255, .width = 1, .miter_limit = 4}, .current_color = 255,
    .fill_opacity = 1, .stroke_opacity = 1,
};

static double opacity(Span s, double fallback) {
    return clamp(length(s, fallback, 1), 0, 1);
}

static Style style(const Node *node, Style base, double width, double height) {
    base.current_color = color(property(node, "color"), base.current_color);
    Span fill = property(node, "fill"), stroke = property(node, "stroke");
    if (!is(fill, "") && !is(fill, "inherit")) {
        base.current_fill = is(fill, "currentColor");
        base.ink.fill = color(fill, base.ink.fill);
    }
    if (!is(stroke, "") && !is(stroke, "inherit")) {
        base.current_stroke = is(stroke, "currentColor");
        base.ink.stroke = color(stroke, base.ink.stroke);
    }
    base.fill_opacity = opacity(property(node, "fill-opacity"), base.fill_opacity);
    base.stroke_opacity = opacity(property(node, "stroke-opacity"), base.stroke_opacity);
    base.ink.width = fmax(0, length(property(node, "stroke-width"), base.ink.width, hypot(width, height) / sqrt(2)));
    base.ink.miter_limit = fmax(1, length(property(node, "stroke-miterlimit"), base.ink.miter_limit, 1));
    Span cap = property(node, "stroke-linecap"), join = property(node, "stroke-linejoin");
    if (is(cap, "butt") || is(cap, "round") || is(cap, "square"))
        base.ink.cap = is(cap, "round") ? 1 : is(cap, "square") ? 2 : 0;
    if (is(join, "miter") || is(join, "round") || is(join, "bevel"))
        base.ink.join = is(join, "round") ? 1 : is(join, "bevel") ? 2 : 0;
    Span fill_rule = property(node, "fill-rule");
    if (is(fill_rule, "evenodd") || is(fill_rule, "nonzero")) base.ink.even_odd = is(fill_rule, "evenodd");
    Span visibility = property(node, "visibility");
    if (is(visibility, "visible") || is(visibility, "hidden") || is(visibility, "collapse"))
        base.hidden = !is(visibility, "visible");
    return base;
}

static uint32_t alpha(uint32_t color, double opacity) {
    return (color & 0xffffff00) | (uint32_t)lround((color & 255) * opacity);
}

static SvgStyle inks(Style style) {
    SvgStyle ink = style.ink;
    ink.fill = alpha(style.current_fill ? style.current_color : ink.fill, style.fill_opacity);
    ink.stroke = alpha(style.current_stroke ? style.current_color : ink.stroke, style.stroke_opacity);
    return ink;
}

static int mask_reference(const Document *doc, Span ref) {
    if (!starts(ref, "url(") || ref.end[-1] != ')') return 0;
    ref = trim((Span){ref.at + 4, ref.end - 1});
    if (starts(ref, "'") || starts(ref, "\"")) {
        if (ref.end - ref.at < 2 || *ref.at != ref.end[-1]) return 0;
        ref = (Span){ref.at + 1, ref.end - 1};
    }
    if (!starts(ref, "#") || ref.end - ref.at < 2) return 0;
    ref.at++;
    for (int i = 1; i <= doc->count; i++)
        if (is(doc->nodes[i].name, "mask") && equal(ref, attr(&doc->nodes[i], "id"))) return i;
    return 0;
}

static bool container(Span kind) {
    return is(kind, "svg") || is(kind, "g") || is(kind, "a");
}

static Point project(SvgMatrix m, Point p) {
    return (Point){m.a * p.x + m.c * p.y + m.x, m.b * p.x + m.d * p.y + m.y};
}

static void extend(Box *box, Point p) {
    box->x0 = fmin(box->x0, p.x); box->x1 = fmax(box->x1, p.x);
    box->y0 = fmin(box->y0, p.y); box->y1 = fmax(box->y1, p.y);
}

static void curve_extrema(Box *box, Point a, Point b, Point c, Point d, bool y_axis) {
    double p = y_axis ? a.y : a.x, q = y_axis ? b.y : b.x;
    double r = y_axis ? c.y : c.x, s = y_axis ? d.y : d.x;
    double aa = -p + 3 * q - 3 * r + s, bb = 2 * (p - 2 * q + r), cc = q - p;
    double roots[2];
    int count = 0;
    if (fabs(aa) < 1e-12) {
        if (fabs(bb) >= 1e-12) roots[count++] = -cc / bb;
    } else {
        double discriminant = bb * bb - 4 * aa * cc;
        if (discriminant >= 0) {
            double delta = sqrt(discriminant);
            roots[count++] = (-bb - delta) / (2 * aa);
            roots[count++] = (-bb + delta) / (2 * aa);
        }
    }
    for (int i = 0; i < count; i++) {
        double t = roots[i], u = 1 - t;
        if (t <= 0 || t >= 1) continue;
        double a0 = u * u * u, a1 = 3 * u * u * t, a2 = 3 * u * t * t, a3 = t * t * t;
        extend(box, (Point){a.x * a0 + b.x * a1 + c.x * a2 + d.x * a3,
                            a.y * a0 + b.y * a1 + c.y * a2 + d.y * a3});
    }
}

static void path_bounds(Box *box, Path path, SvgMatrix m) {
    Point head = {0}, origin = {0};
    for (size_t i = 0; i < path.count; i++) {
        SvgSegment s = path.items[i];
        Point a = project(m, (Point){s.p[0], s.p[1]});
        if (s.op == 'Z') head = origin;
        if (s.op == 'M') head = origin = a;
        if (s.op == 'L') head = a;
        if (s.op == 'C' || s.op == 'Q') {
            Point b = project(m, (Point){s.p[2], s.p[3]});
            Point end = b;
            if (s.op == 'Q') {
                b = (Point){(end.x + 2 * a.x) / 3, (end.y + 2 * a.y) / 3};
                a = (Point){(head.x + 2 * a.x) / 3, (head.y + 2 * a.y) / 3};
            } else {
                end = project(m, (Point){s.p[4], s.p[5]});
            }
            curve_extrema(box, head, a, b, end, false);
            curve_extrema(box, head, a, b, end, true);
            head = end;
        }
        extend(box, head);
    }
}

typedef struct {
    const Document *doc;
    const SvgBackend *backend;
    int width, height;
    size_t count, active_layer_pixels, work, node_visits;
} Raster;

typedef struct { uint32_t *pixels; void *canvas; } Target;
typedef struct { SvgMatrix matrix; double width, height; } Space;

static void flush_target(Raster *r, Target *target) {
    if (target->canvas) r->backend->end(target->canvas);
    target->canvas = NULL;
}

static Target layer(Raster *r) {
    if (r->active_layer_pixels + r->count > MAX_LAYER_PIXELS || r->work + r->count > 32 * MAX_PIXELS)
        return (Target){0};
    Target target = {.pixels = calloc(r->count, sizeof(uint32_t))};
    if (target.pixels) {
        r->active_layer_pixels += r->count;
        r->work += r->count;
    }
    return target;
}

static void drop_layer(Raster *r, Target *target) {
    if (!target->pixels) return;
    flush_target(r, target);
    free(target->pixels);
    r->active_layer_pixels -= r->count;
}

static unsigned times(unsigned value, unsigned alpha) {
    return (value * alpha + 127) / 255;
}

static uint32_t attenuate(uint32_t p, unsigned a) {
    return times(p >> 24, a) << 24 | times((p >> 16) & 255, a) << 16 |
           times((p >> 8) & 255, a) << 8 | times(p & 255, a);
}

static void merge(Raster *r, Target *target, Target *source, const Target *mask, bool luminance, unsigned opacity) {
    flush_target(r, target);
    flush_target(r, source);
    for (size_t i = 0; i < r->count; i++) {
        uint32_t p = source->pixels[i];
        if (!p) continue;
        unsigned amount = opacity;
        if (mask) {
            uint32_t m = mask->pixels[i];
            unsigned coverage = luminance
                ? (54 * ((m >> 16) & 255) + 183 * ((m >> 8) & 255) + 19 * (m & 255) + 128) >> 8
                : m >> 24;
            amount = times(coverage, amount);
        }
        p = attenuate(p, amount);
        target->pixels[i] = p + attenuate(target->pixels[i], 255 - (p >> 24));
    }
}

static void measure(Raster *r, const Node *node, Space space, Box *box) {
    if (is(property(node, "display"), "none") || ++r->node_visits > 8192) return;
    if (container(node->name)) {
        for (int i = node->child; i; i = r->doc->nodes[i].next) {
            const Node *child = &r->doc->nodes[i];
            Space local = space;
            local.matrix = multiply(space.matrix, transform(property(child, "transform")));
            measure(r, child, local, box);
        }
    } else {
        Path path = {0};
        if (geometry(&path, node, space.width, space.height)) path_bounds(box, path, space.matrix);
        free(path.items);
    }
}

static bool render_node(Raster *r, Target *target, int index, Space space, Style parent, int depth);

static bool render_children(Raster *r, Target *target, const Node *node, Space space, Style style, int depth) {
    for (int i = node->child; i; i = r->doc->nodes[i].next)
        if (!render_node(r, target, i, space, style, depth + 1)) return false;
    return true;
}

static bool render_content(Raster *r, Target *target, const Node *node, Space space, Style style, int depth) {
    if (container(node->name)) return render_children(r, target, node, space, style, depth);
    if (style.hidden) return true;
    Path path = {0};
    bool ok = true;
    SvgStyle ink = inks(style);
    if (geometry(&path, node, space.width, space.height) && path.count &&
        ((ink.fill & 255) || ((ink.stroke & 255) && ink.width > 0))) {
        if (!target->canvas) target->canvas = r->backend->begin(target->pixels, r->width, r->height);
        ok = target->canvas && r->backend->draw(target->canvas, space.matrix, path.items, path.count, ink);
    }
    free(path.items);
    return ok;
}

static void clip_aligned_mask(Raster *r, Target *mask, SvgMatrix matrix, double x, double y, double w, double h) {
    Point a = project(matrix, (Point){x, y}), b = project(matrix, (Point){x + w, y + h});
    EdgeShape region = edge_shape(fmin(a.x, b.x), fmin(a.y, b.y), fabs(a.x - b.x), fabs(a.y - b.y), 0, 0, 0);
    for (int row = 0; row < r->height; row++) {
        for (int col = 0; col < r->width; col++) {
            float area = edge_area(region, col, row, col + 1, row + 1, 0, 0, NULL);
            size_t i = (size_t)row * r->width + col;
            mask->pixels[i] = attenuate(mask->pixels[i], (unsigned)lroundf(255 * area));
        }
    }
}

static void clip_mask(Raster *r, Target *mask, SvgMatrix matrix, double x, double y, double w, double h) {
    if (w > 0 && h > 0 && matrix.b == 0 && matrix.c == 0) {
        clip_aligned_mask(r, mask, matrix, x, y, w, h);
        return;
    }
    double inv = 1 / (matrix.a * matrix.d - matrix.b * matrix.c);
    for (int row = 0; row < r->height; row++) {
        for (int col = 0; col < r->width; col++) {
            double px = col + 0.5 - matrix.x, py = row + 0.5 - matrix.y;
            double u = (matrix.d * px - matrix.c * py) * inv;
            double v = (-matrix.b * px + matrix.a * py) * inv;
            if (u < x || v < y || u >= x + w || v >= y + h)
                mask->pixels[(size_t)row * r->width + col] = 0;
        }
    }
}

static bool render_mask(Raster *r, Target *target, const Node *mask, const Node *masked, Space space, int depth) {
    bool user_units = is(attr(mask, "maskUnits"), "userSpaceOnUse");
    bool box_content = is(attr(mask, "maskContentUnits"), "objectBoundingBox");
    SvgMatrix bounds = identity;
    if (!user_units || box_content) {
        Box box = {INFINITY, INFINITY, -INFINITY, -INFINITY};
        measure(r, masked, (Space){identity, space.width, space.height}, &box);
        if (!(box.x1 > box.x0 && box.y1 > box.y0)) return true;
        bounds = (SvgMatrix){box.x1 - box.x0, 0, 0, box.y1 - box.y0, box.x0, box.y0};
    }
    Space content = space;
    if (box_content) content = (Space){multiply(space.matrix, bounds), 1, 1};
    content.matrix = multiply(content.matrix, transform(property(mask, "transform")));
    Style inherited = default_style;
    int ancestors[MAX_DEPTH], count = 0;
    for (int i = mask->parent; i && count < MAX_DEPTH; i = r->doc->nodes[i].parent)
        ancestors[count++] = i;
    while (count) inherited = style(&r->doc->nodes[ancestors[--count]], inherited, content.width, content.height);
    if (matrix_valid(content.matrix) &&
        !render_children(r, target, mask, content, style(mask, inherited, content.width, content.height), depth))
        return false;
    flush_target(r, target);
    SvgMatrix region = user_units ? space.matrix : multiply(space.matrix, bounds);
    double w = user_units ? space.width : 1, h = user_units ? space.height : 1;
    if (matrix_valid(region))
        clip_mask(r, target, region, length(attr(mask, "x"), -w / 10, w),
                  length(attr(mask, "y"), -h / 10, h),
                  length(attr(mask, "width"), 1.2 * w, w), length(attr(mask, "height"), 1.2 * h, h));
    return true;
}

static bool render_node(Raster *r, Target *target, int index, Space space, Style parent, int depth) {
    if (depth > MAX_DEPTH || ++r->node_visits > 8192) return false;
    const Node *node = &r->doc->nodes[index];
    if (is(node->name, "defs") || is(node->name, "mask") || is(property(node, "display"), "none")) return true;
    space.matrix = multiply(space.matrix, transform(property(node, "transform")));
    if (!matrix_valid(space.matrix)) return true;
    Style current = style(node, parent, space.width, space.height);
    double amount = opacity(property(node, "opacity"), 1);
    if (amount <= 0) return true;
    int mask = mask_reference(r->doc, property(node, "mask"));
    if (!mask && amount == 1) return render_content(r, target, node, space, current, depth);

    Target isolated = layer(r), coverage = {0};
    bool ok = isolated.pixels && render_content(r, &isolated, node, space, current, depth);
    if (ok && mask) {
        coverage = layer(r);
        ok = coverage.pixels && render_mask(r, &coverage, &r->doc->nodes[mask], node, space, depth);
    }
    if (ok) {
        bool luminance = mask && !is(property(&r->doc->nodes[mask], "mask-type"), "alpha");
        merge(r, target, &isolated, mask ? &coverage : NULL, luminance, (unsigned)lround(amount * 255));
    }
    drop_layer(r, &coverage);
    drop_layer(r, &isolated);
    return ok;
}

static void svg_geometry(const Node *root, double fallback_w, double fallback_h,
                         double view[4], double *width, double *height) {
    Span view_box = attr(root, "viewBox");
    double explicit_view[4];
    bool has_view = numbers(&view_box, explicit_view, 4) && explicit_view[2] > 0 && explicit_view[3] > 0;
    *width = length(attr(root, "width"), 0, has_view && fallback_w == 0 ? explicit_view[2] : fallback_w);
    *height = length(attr(root, "height"), 0, has_view && fallback_h == 0 ? explicit_view[3] : fallback_h);
    if (has_view) {
        memcpy(view, explicit_view, sizeof(explicit_view));
    } else {
        view[0] = view[1] = 0;
        view[2] = *width;
        view[3] = *height;
    }
}

bool ui_svg_dimensions(const uint8_t *markup, size_t length, double *width, double *height) {
    if (!markup || !length || length > MAX_SVG_BYTES) return false;
    Document *doc = calloc(1, sizeof(*doc));
    if (!doc) return false;
    bool ok = parse_document(doc, (Span){(const char *)markup, (const char *)markup + length});
    if (ok) {
        double view[4];
        svg_geometry(&doc->nodes[1], 0, 0, view, width, height);
        ok = isfinite(*width) && isfinite(*height) && *width > 0 && *height > 0;
    }
    free(doc);
    return ok;
}

static bool paint_svg(uint32_t *pixels, int width, int height, Span markup, bool tinted, uint32_t tint,
                      int fit, const SvgBackend *backend, const SvgMatrix *output_transform) {
    Document *doc = calloc(1, sizeof(*doc));
    if (!doc) return false;
    bool ok = parse_document(doc, markup);
    if (ok) {
        const Node *root = &doc->nodes[1];
        double intrinsic_w, intrinsic_h, view[4];
        svg_geometry(root, output_transform ? 0 : width, output_transform ? 0 : height, view,
                     &intrinsic_w, &intrinsic_h);
        double viewport_w = output_transform && intrinsic_w > 0 ? intrinsic_w : width;
        double viewport_h = output_transform && intrinsic_h > 0 ? intrinsic_h : height;
        double w = view[2] > 0 ? view[2] : viewport_w, h = view[3] > 0 ? view[3] : viewport_h;
        Span aspect = attr(root, "preserveAspectRatio");
        Span align = name(&aspect);
        aspect = trim(aspect);
        double sx = viewport_w / w, sy = viewport_h / h, x = 0, y = 0;
        if (fit != 2 && !is(align, "none")) {
            sx = sy = fit == 1 || is(aspect, "slice") ? fmax(sx, sy) : fmin(sx, sy);
            if (fit == 3 && intrinsic_w > 0 && intrinsic_h > 0)
                sx = sy = fmin(sx, fmin(intrinsic_w / w, intrinsic_h / h));
            x = (viewport_w - w * sx) * (starts(align, "xMin") ? 0 : starts(align, "xMax") ? 1 : 0.5);
            y = (viewport_h - h * sy) * (align.end - align.at == 8 && memcmp(align.at + 5, "Min", 3) == 0 ? 0 :
                                    align.end - align.at == 8 && memcmp(align.at + 5, "Max", 3) == 0 ? 1 : 0.5);
        }
        Space space = {{sx, 0, 0, sy, x - view[0] * sx, y - view[1] * sy}, w, h};
        if (output_transform) space.matrix = multiply(*output_transform, space.matrix);
        Raster raster = {.doc = doc, .backend = backend, .width = width, .height = height,
                         .count = (size_t)width * height};
        Target target = {.pixels = pixels};
        ok = render_node(&raster, &target, 1, space, default_style, 0);
        flush_target(&raster, &target);
        if (ok && tinted) {
            unsigned red = tint >> 24, green = (tint >> 16) & 255, blue = (tint >> 8) & 255;
            for (size_t i = 0; i < raster.count; i++) {
                unsigned a = times(pixels[i] >> 24, tint & 255);
                pixels[i] = a << 24 | times(red, a) << 16 | times(green, a) << 8 | times(blue, a);
            }
        }
    }
    free(doc);
    return ok;
}

struct SvgImage {
    SvgImage *older, *newer;
    const SvgBackend *backend;
    uint32_t *pixels;
    char *markup;
    size_t length, bytes;
    unsigned references;
    uint32_t tint;
    int width, height, fit;
    bool tinted;
};

// Cache exact markup and device pixel sizes. The cache owns one reference;
// a frame can retain pixels safely while another capture evicts an entry.
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static SvgImage *newest, *oldest;
static size_t cache_bytes, cache_count;

static void free_ref(SvgImage *image) {
    if (--image->references) return;
    free(image->pixels);
    free(image->markup);
    free(image);
}

static void unlink_image(SvgImage *image) {
    if (image->newer) image->newer->older = image->older;
    else newest = image->older;
    if (image->older) image->older->newer = image->newer;
    else oldest = image->newer;
}

static void touch(SvgImage *image) {
    image->older = newest;
    image->newer = NULL;
    if (newest) newest->newer = image;
    else oldest = image;
    newest = image;
}

static SvgImage *find_image(UiDraw draw, bool tinted, int w, int h, const SvgBackend *backend) {
    for (SvgImage *image = newest; image; image = image->older) {
        if (image->backend == backend && image->width == w && image->height == h &&
            image->tinted == tinted && image->tint == draw.fill && image->fit == (int)draw.size &&
            image->length == draw.length && memcmp(image->markup, draw.label, draw.length) == 0) {
            unlink_image(image);
            touch(image);
            image->references++;
            return image;
        }
    }
    return NULL;
}

static SvgImage *cached_svg(UiDraw draw, int w, int h, const SvgBackend *backend) {
    if (!draw.length || draw.length > MAX_SVG_BYTES) return NULL;
    bool tinted = draw.fill != 0 || draw.stroke != 0;
    pthread_mutex_lock(&cache_lock);
    SvgImage *image = find_image(draw, tinted, w, h, backend);
    pthread_mutex_unlock(&cache_lock);
    if (image) return image;

    size_t bytes = (size_t)w * h * sizeof(uint32_t);
    image = calloc(1, sizeof(*image));
    if (!image) return NULL;
    *image = (SvgImage){.backend = backend, .pixels = calloc(1, bytes), .length = draw.length,
                        .references = 1, .tint = draw.fill, .width = w, .height = h,
                        .fit = (int)draw.size, .tinted = tinted, .bytes = bytes + draw.length + sizeof(*image)};
    Span xml = {draw.label, draw.label + draw.length};
    if (!image->pixels || !paint_svg(image->pixels, w, h, xml, tinted, image->tint, image->fit, backend, NULL)) {
        free_ref(image);
        return NULL;
    }
    if (image->bytes > MAX_CACHE_BYTES) return image;
    image->markup = malloc(draw.length);
    if (!image->markup) return image;
    memcpy(image->markup, draw.label, draw.length);

    pthread_mutex_lock(&cache_lock);
    SvgImage *existing = find_image(draw, tinted, w, h, backend);
    if (existing) {
        free_ref(image);
        image = existing;
    } else {
        while (oldest && (cache_count >= MAX_CACHE_ENTRIES || cache_bytes + image->bytes > MAX_CACHE_BYTES)) {
            SvgImage *evicted = oldest;
            oldest = evicted->newer;
            if (oldest) oldest->older = NULL;
            else newest = NULL;
            cache_bytes -= evicted->bytes;
            cache_count--;
            free_ref(evicted);
        }
        touch(image);
        image->references++;
        cache_bytes += image->bytes;
        cache_count++;
    }
    pthread_mutex_unlock(&cache_lock);
    return image;
}

SvgImage *ui_svg_image(UiDraw draw, float scale, const SvgBackend *backend) {
    int w = (int)fmin(MAX_SIDE, ceil(draw.box.w * scale));
    int h = (int)fmin(MAX_SIDE, ceil(draw.box.h * scale));
    if (w <= 0 || h <= 0) return NULL;
    if ((size_t)w * h > MAX_PIXELS) {
        double shrink = sqrt((double)MAX_PIXELS / ((double)w * h));
        w = (int)fmax(1, floor(w * shrink));
        h = (int)fmax(1, floor(h * shrink));
    }
    if (draw.kind == UI_SVG) return cached_svg(draw, w, h, backend);
    char *path = ui_copy_path(draw);
    if (!path) return NULL;
    FILE *file = fopen(path, "rb");
    free(path);
    if (!file) return NULL;
    char *markup = malloc(MAX_SVG_BYTES + 1);
    draw.length = markup ? fread(markup, 1, MAX_SVG_BYTES + 1, file) : 0;
    bool read = !ferror(file);
    fclose(file);
    draw.label = markup;
    SvgImage *image = read ? cached_svg(draw, w, h, backend) : NULL;
    free(markup);
    return image;
}

static uint8_t straight_channel(unsigned channel, unsigned alpha) {
    if (!alpha) return 0;
    unsigned value = (channel * 255 + alpha / 2) / alpha;
    return value < 255 ? (uint8_t)value : 255;
}

uint8_t *ui_svg_render_premultiplied(const uint8_t *markup, size_t length, int64_t width, int64_t height,
                                    double sx, double sy, double tx, double ty) {
    if (width < 1 || height < 1 || width > MAX_SIDE || height > MAX_SIDE ||
        width * height > MAX_PIXELS || !markup || !length || length > MAX_SVG_BYTES ||
        !isfinite(sx) || !isfinite(sy) || !isfinite(tx) || !isfinite(ty))
        return NULL;
    size_t count = (size_t)width * (size_t)height;
    uint32_t *pixels = calloc(count, sizeof(*pixels));
    if (!pixels) return NULL;
    const SvgMatrix matrix = {sx, 0, 0, sy, tx, ty};
    Span xml = {(const char *)markup, (const char *)markup + length};
    if (!paint_svg(pixels, (int)width, (int)height, xml, false, 0, 0, &ui_svg_backend, &matrix)) {
        free(pixels);
        return NULL;
    }
    uint8_t *rgba = (uint8_t *)pixels;
    for (size_t i = 0; i < count; i++) {
        uint32_t pixel = pixels[i];
        rgba[4 * i] = (uint8_t)(pixel >> 16);
        rgba[4 * i + 1] = (uint8_t)(pixel >> 8);
        rgba[4 * i + 2] = (uint8_t)pixel;
        rgba[4 * i + 3] = (uint8_t)(pixel >> 24);
    }
    return rgba;
}

uint8_t *ui_svg_rgba(const uint8_t *markup, size_t markup_length, int64_t width, int64_t height) {
    if (width < 1 || height < 1 || width > MAX_SIDE || height > MAX_SIDE ||
        width * height > MAX_PIXELS || !markup || !markup_length || markup_length > MAX_SVG_BYTES)
        return NULL;

    UiDraw draw = {.kind = UI_SVG, .label = (const char *)markup, .length = markup_length};
    SvgImage *image = cached_svg(draw, (int)width, (int)height, &ui_svg_backend);
    if (!image) return NULL;
    size_t count = (size_t)width * (size_t)height;
    uint8_t *rgba = malloc(count * 4);
    if (!rgba) {
        ui_svg_release(image);
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        uint32_t pixel = image->pixels[i];
        unsigned alpha = pixel >> 24;
        rgba[4 * i] = straight_channel((pixel >> 16) & 255, alpha);
        rgba[4 * i + 1] = straight_channel((pixel >> 8) & 255, alpha);
        rgba[4 * i + 2] = straight_channel(pixel & 255, alpha);
        rgba[4 * i + 3] = (uint8_t)alpha;
    }
    ui_svg_release(image);

    return rgba;
}

uint32_t *ui_svg_pixels(SvgImage *image) { return image->pixels; }
int ui_svg_width(const SvgImage *image) { return image->width; }
int ui_svg_height(const SvgImage *image) { return image->height; }

void ui_svg_release(SvgImage *image) {
    if (!image) return;
    pthread_mutex_lock(&cache_lock);
    free_ref(image);
    pthread_mutex_unlock(&cache_lock);
}

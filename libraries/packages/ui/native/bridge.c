#include "instar_ffi.h"
#include "ui.h"
#include "clip_cache.h"
#include "svg_render.h"
#include <pthread.h>

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static void be32(uint8_t *out, uint32_t value) {
    out[0] = value >> 24;
    out[1] = value >> 16;
    out[2] = value >> 8;
    out[3] = value;
}

static bool chunk(FILE *file, const char type[4], const uint8_t *data, uint32_t size) {
    uint8_t word[4];
    be32(word, size);
    if (fwrite(word, 1, 4, file) != 4 || fwrite(type, 1, 4, file) != 4) return false;
    uLong checksum = crc32(0, (const Bytef *)type, 4);
    if (size) {
        if (fwrite(data, 1, size, file) != size) return false;
        checksum = crc32(checksum, data, size);
    }
    be32(word, (uint32_t)checksum);
    return fwrite(word, 1, 4, file) == 4;
}

bool ui_png(const char *path, int width, int height, const uint8_t *rgba, size_t stride) {
    const size_t row = (size_t)width * 4 + 1;
    const size_t size = row * height;
    uint8_t *raw = malloc(size);
    if (!raw) return false;
    for (int y = 0; y < height; y++) {
        raw[y * row] = 0;
        memcpy(raw + y * row + 1, rgba + y * stride, row - 1);
    }

    uLongf compressed = compressBound((uLong)size);
    uint8_t *data = malloc(compressed);
    bool ok = data && compress2(data, &compressed, raw, (uLong)size, 4) == Z_OK;
    free(raw);

    FILE *file = ok ? fopen(path, "wb") : NULL;
    if (file) {
        const uint8_t magic[] = {137, 80, 78, 71, 13, 10, 26, 10};
        uint8_t header[13] = {0};
        be32(header, width);
        be32(header + 4, height);
        header[8] = 8;
        header[9] = 6;
        ok = fwrite(magic, 1, sizeof(magic), file) == sizeof(magic) &&
             chunk(file, "IHDR", header, sizeof(header)) &&
             chunk(file, "IDAT", data, (uint32_t)compressed) &&
             chunk(file, "IEND", NULL, 0);
        if (fclose(file)) ok = false;
    } else {
        ok = false;
    }
    free(data);
    return ok;
}

bool ui_post(UiEventTarget target, int kind, int a, int b, int c, const char *value, size_t length) {
    V slots[] = {instar_ffi_int(kind), instar_ffi_int(a), instar_ffi_int(b), instar_ffi_int(c), VUNIT, VUNIT, VUNIT};
    LmFrame frame = {lm_top, slots, 7};
    lm_top = &frame;
    slots[4] = instar_ffi_string(value, length);
    slots[5] = tag("Platform", 5, slots);
    V event = slots[5];
    if (target.window_id) {
        V fields[] = {vi(target.window_id), event};
        slots[6] = tag("GpuiPlatform", 2, fields);
        event = slots[6];
    }
    bool accepted = instar_ffi_send_raw(target.pid, event);
    lm_top = frame.prev;
    return accepted;
}

static char *copy_c_string(V value) {
    size_t length;
    const char *text = instar_ffi_as_string(value, &length);
    if (memchr(text, '\0', length)) return NULL;
    char *copy = malloc(length + 1);
    if (copy) {
        memcpy(copy, text, length);
        copy[length] = '\0';
    }
    return copy;
}

static bool dimensions(int64_t width, int64_t height, int64_t scale) {
    return scale >= 1 && scale <= 4 && width >= 1 && height >= 1 &&
           width <= 4096 / scale && height <= 4096 / scale;
}

enum PaintField {
    PAINT_KIND, PAINT_BOX, PAINT_CLIP, PAINT_FILL, PAINT_STROKE,
    PAINT_BORDER, PAINT_RADIUS, PAINT_BLUR, PAINT_SIZE, PAINT_LABEL, PAINT_PIXELS, PAINT_CURVE, PAINT_CLIPS,
    PAINT_FIELDS
};

static const char *const paint_fields[] = {
    "kind", "box", "clip", "fill", "stroke", "stroke_width", "radius", "blur", "size", "label", "image_pixels", "corner_curve", "rounded_clips",
};
static const char *const rect_fields[] = {"x", "y", "w", "h"};

typedef struct {
    const LmRecordLayout *layout;
    int offsets[PAINT_FIELDS];
} DrawFields;

static const LmRecordLayout *draw_layout(DrawFields *fields, V value, const char *const *keys, int count) {
    const LmRecordLayout *layout = lm_record_layout(value);
    if (layout && fields->layout != layout) {
        fields->layout = layout;
        for (int i = 0; i < count; i++) {
            fields->offsets[i] = -1;
            for (int slot = 0; slot < layout->count; slot++) {
                if (strcmp(keys[i], layout->keys[slot]) != 0) continue;
                fields->offsets[i] = slot;
                break;
            }
        }
    }
    return layout;
}

static inline V draw_field(V value, const LmRecordLayout *layout, const DrawFields *fields,
                           const char *const *keys, int field) {
    if (!layout) return opt_field(value, keys[field]);
    int offset = fields->offsets[field];
    return offset < 0 ? VUNIT : ((const LmItems *)value.ptr)->items[offset];
}

static bool draw_rect(V value, DrawFields *fields, int64_t *out) {
    const LmRecordLayout *layout = draw_layout(fields, value, rect_fields, 4);
    for (int i = 0; i < 4; i++) {
        V field = draw_field(value, layout, fields, rect_fields, i);
        if (field.kind != V_INT || field.i < -1000000 || field.i > 1000000) return false;
        out[i] = field.i;
    }
    return true;
}

static bool decode_draw(V paint, UiDraw *draw, DrawFields *fields, DrawFields *rects) {
    const LmRecordLayout *layout = draw_layout(fields, paint, paint_fields, PAINT_FIELDS);
    int64_t d[15];
    if (!draw_rect(draw_field(paint, layout, fields, paint_fields, PAINT_BOX), rects, d + 1) ||
        !draw_rect(draw_field(paint, layout, fields, paint_fields, PAINT_CLIP), rects, d + 5)) return false;
    static const int scalar_slots[] = {0, 9, 10, 11, 12, 13, 14};
    static const enum PaintField scalars[] = {
        PAINT_KIND, PAINT_FILL, PAINT_STROKE, PAINT_BORDER, PAINT_RADIUS, PAINT_BLUR, PAINT_SIZE,
    };
    for (size_t i = 0; i < sizeof(scalars) / sizeof(scalars[0]); i++) {
        int slot = scalar_slots[i];
        V field = draw_field(paint, layout, fields, paint_fields, scalars[i]);
        if (field.kind != V_INT) return false;
        d[slot] = field.i;
        if (slot != 9 && slot != 10 && (field.i < -1000000 || field.i > 1000000)) return false;
    }
    if (d[0] < UI_RECT || d[0] > UI_GRADIENT ||
        (d[0] == UI_TEXT && (d[14] < 1 || d[14] > 256 || d[13] < 0)) ||
        (d[0] == UI_SHADOW && d[13] <= 0)) return false;
    *draw = (UiDraw){
        .kind = (int)d[0], .box = {d[1], d[2], d[3], d[4]}, .clip = {d[5], d[6], d[7], d[8]},
        .fill = (uint32_t)d[9], .stroke = (uint32_t)d[10], .border = d[11],
        .radius = d[12], .blur = d[13], .size = d[14],
    };
    V curve;
    if (instar_ffi_as_some(draw_field(paint, layout, fields, paint_fields, PAINT_CURVE), &curve)) {
        if (curve.kind != V_FLOAT || !(curve.f >= 0 && curve.f <= 1)) return false;
        draw->curve = (float)curve.f;
    }
    V label = draw_field(paint, layout, fields, paint_fields, PAINT_LABEL);
    if (label.kind != V_STRING) return false;
    draw->label = instar_ffi_as_string(label, &draw->length);
    V pixels;
    if (d[0] == UI_RGBA_IMAGE && instar_ffi_as_some(draw_field(paint, layout, fields, paint_fields, PAINT_PIXELS), &pixels)) {
        if (pixels.kind != V_BYTES || d[11] < 1 || d[11] > 4096 ||
            d[12] < 1 || d[12] > 4096 || d[10] <= 0) return false;
        size_t size;
        draw->image_pixels = instar_ffi_as_bytes(pixels, &size);
        draw->image_handle = (uint64_t)d[10];
        if (size != (size_t)d[11] * d[12] * 4) return false;
    }
    return d[0] != UI_TEXT || (size_t)d[13] <= draw->length;
}

typedef struct {
    UiDraw *draws;
    size_t capacity;
    UiRoundedClip *clips;
    size_t clip_capacity;
} DrawBuffer;

static bool append_clips(DrawBuffer *buffer, V masks, UiDraw *draw, size_t *used,
                         DrawFields *mask_fields, DrawFields *rects) {
    static const char *const keys[] = {"box", "top", "bottom", "curve"};
    size_t n = (size_t)instar_ffi_list_len(masks);
    if (n > 0xffffff - *used) return false; // Clip indices travel through float instance data.
    size_t end = *used + n;
    if (end > buffer->clip_capacity) {
        size_t capacity = buffer->clip_capacity ? buffer->clip_capacity : 64;
        while (capacity < end) capacity *= 2;
        UiRoundedClip *clips = realloc(buffer->clips, capacity * sizeof(*clips));
        if (!clips) return false;
        buffer->clips = clips;
        buffer->clip_capacity = capacity;
    }
    for (size_t i = 0; i < n; i++) {
        V mask = v_list_at(masks, (int)i);
        const LmRecordLayout *layout = draw_layout(mask_fields, mask, keys, 4);
        int64_t r[4];
        if (!draw_rect(draw_field(mask, layout, mask_fields, keys, 0), rects, r)) return false;
        V top = draw_field(mask, layout, mask_fields, keys, 1);
        V bottom = draw_field(mask, layout, mask_fields, keys, 2);
        V curve = draw_field(mask, layout, mask_fields, keys, 3);
        if (top.kind != V_INT || bottom.kind != V_INT || curve.kind != V_FLOAT ||
            top.i < 0 || bottom.i < 0 || !(curve.f >= 0 && curve.f <= 1)) return false;
        buffer->clips[*used + i] = (UiRoundedClip){{r[0], r[1], r[2], r[3]}, top.i, bottom.i, (float)curve.f, 0};
    }
    draw->first_clip = *used;
    draw->clip_count = n;
    *used = end;
    return true;
}

static _Thread_local DrawBuffer present_buffer;

// The draw array borrows labels and pixels from paint until the renderer returns.
static bool commands(V paint, DrawBuffer *buffer, size_t *count) {
    if (paint.kind != V_LIST) return false;
    size_t length = (size_t)instar_ffi_list_len(paint);
    if (length > buffer->capacity) {
        if (length > SIZE_MAX / sizeof(*buffer->draws)) return false;
        UiDraw *draws = realloc(buffer->draws, length * sizeof(*draws));
        if (!draws) return false;
        buffer->draws = draws;
        buffer->capacity = length;
    }
    DrawFields fields = {0}, rects = {0}, mask_fields = {0};
    UiClipRange recent[UI_CLIP_CACHE_SLOTS] = {0}, previous = {0};
    size_t used = 0;
    for (size_t i = 0; i < length; i++) {
        V command = v_list_at(paint, (int)i);
        UiDraw *draw = &buffer->draws[i];
        if (!decode_draw(command, draw, &fields, &rects)) return false;
        V masks;
        const LmRecordLayout *layout = lm_record_layout(command);
        if (!instar_ffi_as_some(draw_field(command, layout, &fields, paint_fields, PAINT_CLIPS), &masks)) continue;
        if (masks.kind != V_LIST) return false;
        if (!masks.ptr) continue;
        // Pointer identity is valid while this immutable paint list is borrowed.
        // Keep the adjacent fast path and reuse stacks revisited after child clips.
        if (previous.key != masks.ptr) {
            UiClipRange *range = &recent[ui_clip_cache_slot(masks.ptr)];
            if (range->key != masks.ptr) {
                if (!append_clips(buffer, masks, draw, &used, &mask_fields, &rects)) return false;
                *range = (UiClipRange){masks.ptr, draw->first_clip, draw->clip_count};
            }
            previous = *range;
        }
        draw->first_clip = previous.first;
        draw->clip_count = previous.count;
    }
    for (size_t i = 0; i < length; i++) buffer->draws[i].clips = buffer->clips;
    *count = length;
    return true;
}

V ui_native_capture(int argc, V *args) {
    if (argc != 5) return instar_ffi_bool(false);
    int64_t width = instar_ffi_as_int(args[1]), height = instar_ffi_as_int(args[2]);
    int64_t scale = instar_ffi_as_int(args[3]);
    if (!dimensions(width, height, scale)) return instar_ffi_bool(false);
    char *path = copy_c_string(args[0]);
    size_t count;
    DrawBuffer buffer = {0};
    bool ok = path && commands(args[4], &buffer, &count) &&
        ui_capture(path, (int)width, (int)height, (int)scale, buffer.draws, count);
    free(buffer.draws);
    free(buffer.clips);
    free(path);
    return instar_ffi_bool(ok);
}

static V open_window(int argc, V *args, bool owner_events) {
    if (argc < 4 || argc > 6) return instar_ffi_bool(false);
    int64_t id = argc >= 5 ? instar_ffi_as_int(args[4]) : 0;
    int64_t width = instar_ffi_as_int(args[1]), height = instar_ffi_as_int(args[2]);
    if (!dimensions(width, height, 1)) return instar_ffi_bool(false);
    char *title = copy_c_string(args[0]);
    bool unified_titlebar = argc == 6 && instar_ffi_as_bool(args[5]);
    UiEventTarget target = {instar_ffi_pid(args[3]), owner_events ? id : 0};
    bool ok = title && ui_open(title, (int)width, (int)height, target, id, unified_titlebar);
    free(title);
    return instar_ffi_bool(ok);
}

V ui_native_open(int argc, V *args) { return open_window(argc, args, false); }
V ui_native_open_gpui(int argc, V *args) { return open_window(argc, args, true); }

V ui_native_select(int argc, V *args) {
    return instar_ffi_bool(argc == 1 && ui_select_window(instar_ffi_as_int(args[0])));
}

V ui_native_pump(int argc, V *args) {
    (void)argc;
    (void)args;
    return instar_ffi_bool(ui_pump());
}

V ui_native_close(int argc, V *args) {
    (void)argc;
    (void)args;
    ui_close();
    free(present_buffer.draws);
    free(present_buffer.clips);
    present_buffer = (DrawBuffer){0};
    return instar_ffi_unit();
}

V ui_native_present(int argc, V *args) {
    if (argc != 1) return instar_ffi_bool(false);
    const char *bench = getenv("INSTAR_UI_BENCH");
    ui_render_metrics = (UiRenderMetrics){.enabled = bench && *bench && strcmp(bench, "0")};
    size_t count;
    bool ok = commands(args[0], &present_buffer, &count) && ui_present(present_buffer.draws, count);
    return instar_ffi_bool(ok);
}

V ui_native_clipboard(int argc, V *args) {
    (void)argc;
    size_t length;
    const char *value = instar_ffi_as_string(args[0], &length);
    ui_clipboard(value, length);
    return instar_ffi_unit();
}

enum { TEXT_WIDTH_CAPACITY = 4096, TEXT_WIDTH_BUCKETS = 8192, TEXT_WIDTH_KEY_BYTES = 4096 };

typedef struct TextWidthEntry TextWidthEntry;
struct TextWidthEntry {
    TextWidthEntry *bucket_next, *older, *newer;
    char *key;
    size_t length, family_len, bucket;
    int size, weight, slant;
    int64_t width;
};

static pthread_mutex_t text_width_lock = PTHREAD_MUTEX_INITIALIZER;
static TextWidthEntry text_width_entries[TEXT_WIDTH_CAPACITY];
static TextWidthEntry *text_width_buckets[TEXT_WIDTH_BUCKETS];
static TextWidthEntry *text_width_oldest, *text_width_newest;
static size_t text_width_count;
static _Atomic int64_t text_width_revision;

static void unlink_text_width(TextWidthEntry *entry) {
    if (entry->older) entry->older->newer = entry->newer;
    else text_width_oldest = entry->newer;
    if (entry->newer) entry->newer->older = entry->older;
    else text_width_newest = entry->older;
}

static void touch_text_width(TextWidthEntry *entry) {
    entry->older = text_width_newest;
    entry->newer = NULL;
    if (text_width_newest) text_width_newest->newer = entry;
    else text_width_oldest = entry;
    text_width_newest = entry;
}

static uint64_t text_width_hash(uint64_t hash, const char *value, size_t length) {
    for (size_t i = 0; i < length; i++) hash = (hash ^ (uint8_t)value[i]) * UINT64_C(1099511628211);
    return hash;
}

static int64_t cached_text_width(const char *value, size_t length, int size, int weight,
        const char *family, size_t family_len, int slant) {
    pthread_mutex_lock(&text_width_lock);
    if (length > TEXT_WIDTH_KEY_BYTES || family_len > TEXT_WIDTH_KEY_BYTES - length) {
        int64_t width = ui_measure_text(value, length, size, weight, family, family_len, slant);
        pthread_mutex_unlock(&text_width_lock);
        return width;
    }
    const int style[] = {size, weight, slant};
    uint64_t hash = text_width_hash(UINT64_C(14695981039346656037), (const char *)style, sizeof(style));
    hash = text_width_hash(hash, value, length);
    hash = text_width_hash(hash ^ length, family, family_len);
    size_t bucket = hash % TEXT_WIDTH_BUCKETS;
    for (TextWidthEntry *entry = text_width_buckets[bucket]; entry; entry = entry->bucket_next) {
        if (entry->size != size || entry->weight != weight || entry->slant != slant ||
                entry->length != length || entry->family_len != family_len ||
                memcmp(entry->key, value, length) || memcmp(entry->key + length, family, family_len)) continue;
        unlink_text_width(entry);
        touch_text_width(entry);
        int64_t width = entry->width;
        pthread_mutex_unlock(&text_width_lock);
        return width;
    }
    int64_t width = ui_measure_text(value, length, size, weight, family, family_len, slant);
    char *key = malloc(length + family_len);
    if (key) {
        memcpy(key, value, length);
        memcpy(key + length, family, family_len);
        TextWidthEntry *entry;
        if (text_width_count < TEXT_WIDTH_CAPACITY) {
            entry = &text_width_entries[text_width_count++];
        } else {
            entry = text_width_oldest;
            TextWidthEntry **link = &text_width_buckets[entry->bucket];
            while (*link != entry) link = &(*link)->bucket_next;
            *link = entry->bucket_next;
            unlink_text_width(entry);
            free(entry->key);
        }
        *entry = (TextWidthEntry){.bucket_next = text_width_buckets[bucket], .key = key,
            .length = length, .family_len = family_len, .bucket = bucket,
            .size = size, .weight = weight, .slant = slant, .width = width};
        text_width_buckets[bucket] = entry;
        touch_text_width(entry);
    }
    pthread_mutex_unlock(&text_width_lock);
    return width;
}

V ui_native_add_font(int argc, V *args) {
    if (argc != 1) return instar_ffi_bool(false);
    size_t length;
    const uint8_t *data = instar_ffi_as_bytes(args[0], &length);
    if (!length) return instar_ffi_bool(false);
    pthread_mutex_lock(&text_width_lock);
    bool added = ui_add_font(data, length);
    if (added) {
        for (size_t i = 0; i < text_width_count; i++) free(text_width_entries[i].key);
        memset(text_width_buckets, 0, sizeof(text_width_buckets));
        text_width_count = 0;
        text_width_oldest = text_width_newest = NULL;
        atomic_fetch_add_explicit(&text_width_revision, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&text_width_lock);
    return instar_ffi_bool(added);
}

V ui_native_text_width_revision(int argc, V *args) {
    (void)argc;
    (void)args;
    return instar_ffi_int(atomic_load_explicit(&text_width_revision, memory_order_relaxed));
}

V ui_native_text_width(int argc, V *args) {
    if (argc != 5) return instar_ffi_int(0);
    int64_t size = instar_ffi_as_int(args[1]);
    if (size < 1 || size > 256) return instar_ffi_int(0);
    size_t length, family_len;
    const char *value = instar_ffi_as_string(args[0], &length);
    if (!length) return instar_ffi_int(0);
    const char *family = instar_ffi_as_string(args[3], &family_len);
    int weight = (int)instar_ffi_as_int(args[2]), slant = (int)instar_ffi_as_int(args[4]);
    return instar_ffi_int(cached_text_width(value, length, (int)size, weight, family, family_len, slant));
}

V ui_native_cursor(int argc, V *args) {
    (void)argc;
    ui_cursor((int)instar_ffi_as_int(args[0]));
    return instar_ffi_unit();
}

V ui_native_pasteboard(int argc, V *args) {
    (void)argc;
    (void)args;
    size_t length = 0;
    char *text = ui_pasteboard(&length);
    if (!text) return tag("None", 0, NULL);
    V value = instar_ffi_string(text, length);
    free(text);
    LmFrame frame = {lm_top, &value, 1};
    lm_top = &frame;
    V result = tag("Some", 1, &value);
    lm_top = frame.prev;
    return result;
}

char *ui_copy_path(UiDraw draw) {
    if (!draw.length || memchr(draw.label, '\0', draw.length)) return NULL;
    char *copy = malloc(draw.length + 1);
    if (copy) {
        memcpy(copy, draw.label, draw.length);
        copy[draw.length] = '\0';
    }
    return copy;
}

V ui_native_activate(int argc, V *args) {
    if (argc == 1) ui_activate(instar_ffi_as_bool(args[0]));
    return instar_ffi_unit();
}

V ui_native_configure(int argc, V *args) {
    (void)argc;
    ui_configure(instar_ffi_as_bool(args[0]), (int)instar_ffi_as_int(args[1]), (int)instar_ffi_as_int(args[2]));
    return instar_ffi_unit();
}

// Intern content so views rebuilding the same image reuse its texture handle.
enum { IMAGE_CACHE_BYTES = 16 * 1024 * 1024, IMAGE_CACHE_ENTRIES = 512 };

typedef struct ImageIdentity {
    struct ImageIdentity *next;
    uint64_t hash, handle;
    int64_t width, height;
    size_t size;
    uint8_t pixels[];
} ImageIdentity;

static V svg_some(V value) {
    LmFrame frame = {lm_top, &value, 1};
    lm_top = &frame;
    V result = instar_ffi_some(value);
    lm_top = frame.prev;
    return result;
}

V ui_native_svg_dimensions(int argc, V *args) {
    if (argc != 1) return instar_ffi_none();
    size_t length;
    const uint8_t *markup = instar_ffi_as_bytes(args[0], &length);
    double width, height;
    if (!ui_svg_dimensions(markup, length, &width, &height)) return instar_ffi_none();
    V dimensions[] = {instar_ffi_float(width), instar_ffi_float(height)};
    return svg_some(lm_tuple(2, dimensions));
}

V ui_native_svg_render_premultiplied(int argc, V *args) {
    if (argc != 7) return instar_ffi_none();
    size_t length;
    const uint8_t *markup = instar_ffi_as_bytes(args[0], &length);
    int64_t width = instar_ffi_as_int(args[1]), height = instar_ffi_as_int(args[2]);
    uint8_t *rgba = ui_svg_render_premultiplied(markup, length, width, height,
        instar_ffi_as_float(args[3]), instar_ffi_as_float(args[4]),
        instar_ffi_as_float(args[5]), instar_ffi_as_float(args[6]));
    if (!rgba) return instar_ffi_none();
    V data = instar_ffi_bytes(rgba, (size_t)width * (size_t)height * 4);
    free(rgba);
    return svg_some(data);
}

V ui_native_rasterize_svg(int argc, V *args) {
    if (argc != 3) return instar_ffi_none();
    size_t length;
    const uint8_t *markup = instar_ffi_as_bytes(args[0], &length);
    int64_t width = instar_ffi_as_int(args[1]), height = instar_ffi_as_int(args[2]);
    uint8_t *rgba = ui_svg_rgba(markup, length, width, height);
    if (!rgba) return instar_ffi_none();

    V bytes = instar_ffi_bytes(rgba, (size_t)width * (size_t)height * 4);
    free(rgba);
    return svg_some(bytes);
}

V ui_native_image_handle(int argc, V *args) {
    (void)argc;
    int64_t width = args[0].i, height = args[1].i;
    size_t size;
    const uint8_t *pixels = instar_ffi_as_bytes(args[2], &size);
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    static ImageIdentity *images;
    static size_t used, entries;
    static uint64_t next_handle = 1;
    uint64_t hash = UINT64_C(14695981039346656037);
    if (size <= IMAGE_CACHE_BYTES) {
        for (size_t i = 0; i < size; i++) hash = (hash ^ pixels[i]) * UINT64_C(1099511628211);
    }

    pthread_mutex_lock(&mutex);
    ImageIdentity **link = &images;
    for (; *link; link = &(*link)->next) {
        ImageIdentity *image = *link;
        if (image->hash == hash && image->size == size && image->width == width &&
            image->height == height && !memcmp(image->pixels, pixels, size)) {
            *link = image->next;
            image->next = images;
            images = image;
            uint64_t handle = image->handle;
            pthread_mutex_unlock(&mutex);
            return instar_ffi_int((int64_t)handle);
        }
    }
    uint64_t handle = next_handle++;
    ImageIdentity *image = size <= IMAGE_CACHE_BYTES ? malloc(sizeof(*image) + size) : NULL;
    if (image) {
        *image = (ImageIdentity){images, hash, handle, width, height, size};
        memcpy(image->pixels, pixels, size);
        images = image;
        used += size;
        entries++;
        while (used > IMAGE_CACHE_BYTES || entries > IMAGE_CACHE_ENTRIES) {
            ImageIdentity **tail = &images;
            while ((*tail)->next) tail = &(*tail)->next;
            used -= (*tail)->size;
            entries--;
            free(*tail);
            *tail = NULL;
        }
    }
    pthread_mutex_unlock(&mutex);
    return instar_ffi_int((int64_t)handle);
}

// Keep accepting the original raw-image paint format for UI callers.
static int hex_digit(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    return -1;
}

uint8_t *ui_decode_rgba(UiDraw draw, int *width, int *height) {
    int w = (int)draw.border, h = (int)draw.radius;
    if (w < 1 || w > 4096 || h < 1 || h > 4096) return NULL;
    size_t count = (size_t)w * h * 4;
    if (!draw.image_pixels && draw.length != count * 2) return NULL;
    uint8_t *pixels = malloc(count);
    if (!pixels) return NULL;
    if (draw.image_pixels) memcpy(pixels, draw.image_pixels, count);
    for (size_t i = 0; !draw.image_pixels && i < count; i++) {
        int high = hex_digit(draw.label[i * 2]), low = hex_digit(draw.label[i * 2 + 1]);
        if (high < 0 || low < 0) {
            free(pixels);
            return NULL;
        }
        pixels[i] = (uint8_t)(high * 16 + low);
    }
    for (size_t i = 0; i < count; i += 4) {
        unsigned alpha = pixels[i + 3];
        for (int c = 0; c < 3; c++) pixels[i + c] = (pixels[i + c] * alpha + 127) / 255;
    }
    *width = w;
    *height = h;
    return pixels;
}

UiRect ui_fit_image(UiRect box, float width, float height, int fit) {
    if (fit == 2) return box;
    float sx = box.w / width, sy = box.h / height;
    float ratio = fit == 1 ? fmaxf(sx, sy) : fminf(sx, sy);
    if (fit == 3) ratio = fminf(ratio, 1);
    width *= ratio;
    height *= ratio;
    return (UiRect){box.x + (box.w - width) / 2, box.y + (box.h - height) / 2, width, height};
}

bool ui_trace_path(UiDraw draw, UiPathOp add, void *ctx) {
    char *text = ui_copy_path(draw);
    if (!text) return false;
    char *cursor = text;
    bool valid = *cursor == 'M';
    while (valid && *cursor) {
        while (*cursor == ' ') cursor++;
        if (!*cursor) break;
        char op = *cursor++;
        int count;
        switch (op) {
        case 'M': case 'L': count = 2; break;
        case 'Q': count = 4; break;
        case 'C': count = 6; break;
        case 'Z': count = 0; break;
        default: count = -1; break;
        }
        if (count < 0) {
            valid = false;
            break;
        }
        double points[6];
        for (int i = 0; i < count; i++) {
            char *end;
            points[i] = strtod(cursor, &end);
            if (end == cursor || !isfinite(points[i])) {
                valid = false;
                break;
            }
            cursor = end;
        }
        if (valid) add(ctx, op, points);
    }
    free(text);
    return valid;
}

_Thread_local UiRenderMetrics ui_render_metrics;

V instar_sys_time_mono_ns(int argc, V *args);

uint64_t ui_frame_clock(void) {
    return (uint64_t)instar_sys_time_mono_ns(0, NULL).i;
}

enum { PROFILE_BATCH = 120 };

static int compare_time(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

V ui_native_sample(int argc, V *args) {
    (void)argc;
    static const char *names[] = {"event", "layout", "paint", "upload", "submit", "total"};
    static _Thread_local uint64_t samples[6][PROFILE_BATCH];
    static _Thread_local size_t count;
    static _Thread_local uint64_t atlas_uploads, texture_allocations, instance_allocations;
    uint64_t event = args[0].i, layout = args[1].i, render = args[2].i;
    uint64_t upload = ui_render_metrics.upload_ns, submit = ui_render_metrics.submit_ns;
    uint64_t paint = render > upload + submit ? render - upload - submit : 0;
    uint64_t frame[] = {event, layout, paint, upload, submit, event + layout + render};
    const char *format = getenv("INSTAR_UI_BENCH");
    if (format && strcmp(format, "csv") == 0)
        fprintf(stderr, "INSTAR_UI_FRAME %llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            (unsigned long long)ui_frame_clock(), (unsigned long long)event, (unsigned long long)layout,
            (unsigned long long)paint, (unsigned long long)upload, (unsigned long long)submit,
            (unsigned long long)frame[5], (unsigned long long)ui_render_metrics.atlas_uploads,
            (unsigned long long)ui_render_metrics.texture_allocations,
            (unsigned long long)ui_render_metrics.instance_allocations);
    for (size_t i = 0; i < sizeof(frame) / sizeof(frame[0]); i++) samples[i][count] = frame[i];
    atlas_uploads += ui_render_metrics.atlas_uploads;
    texture_allocations += ui_render_metrics.texture_allocations;
    instance_allocations += ui_render_metrics.instance_allocations;
    if (++count == PROFILE_BATCH) {
        fprintf(stderr, "INSTAR_UI_BENCH frames=%zu ms p50/p95/p99", count);
        for (size_t i = 0; i < sizeof(frame) / sizeof(frame[0]); i++) {
            qsort(samples[i], count, sizeof(samples[i][0]), compare_time);
            fprintf(stderr, " %s=%.3f/%.3f/%.3f", names[i], samples[i][count / 2 - 1] / 1e6,
                samples[i][(95 * count + 99) / 100 - 1] / 1e6, samples[i][(99 * count + 99) / 100 - 1] / 1e6);
        }
        fprintf(stderr, " atlas_uploads=%llu texture_allocations=%llu instance_allocations=%llu heap_bytes=%lld\n",
            (unsigned long long)atlas_uploads, (unsigned long long)texture_allocations,
            (unsigned long long)instance_allocations, (long long)lm_heap_live_bytes(lm_get_heap()));
        count = atlas_uploads = texture_allocations = instance_allocations = 0;
    }
    return VUNIT;
}

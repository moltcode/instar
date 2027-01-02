#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "../../libraries/packages/ui/native/atlas_shelves.h"
#include "../../libraries/packages/ui/native/clip_cache.h"

#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

enum { SAMPLES = 41, WARMUP = 5 };
static volatile uint64_t observed;

static uint64_t now_ns(void) {
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

static int compare_times(const void *lhs, const void *rhs) {
    uint64_t a = *(const uint64_t *)lhs, b = *(const uint64_t *)rhs;
    return (a > b) - (a < b);
}

static void report(uint64_t times[SAMPLES]) {
    struct rusage usage;
    assert(getrusage(RUSAGE_SELF, &usage) == 0);
    uint64_t rss = (uint64_t)usage.ru_maxrss;
#ifndef __APPLE__
    rss *= 1024;
#endif
    qsort(times, SAMPLES, sizeof(*times), compare_times);
    printf("p50_ns=%" PRIu64 " p95_ns=%" PRIu64 " peak_rss_bytes=%" PRIu64 "\n",
           times[SAMPLES / 2], times[(SAMPLES * 95 + 99) / 100 - 1], rss);
}

static uint32_t random_word(uint32_t *state) {
    *state = *state * UINT32_C(1664525) + UINT32_C(1013904223);
    return *state;
}

typedef struct { int x, y, row; } OpenShelf;

static bool place_open_shelf(OpenShelf *shelf, int w, int h, int *x, int *y) {
    if (shelf->x + w > UI_ATLAS_SIZE) {
        shelf->x = 0;
        shelf->y += shelf->row;
        shelf->row = 0;
    }
    if (shelf->y + h > UI_ATLAS_SIZE) return false;
    *x = shelf->x;
    *y = shelf->y;
    shelf->x += w;
    if (h > shelf->row) shelf->row = h;
    return true;
}

static void glyph_size(uint32_t *state, int *w, int *h, bool mixed) {
    uint32_t value = random_word(state);
    const int heights[] = {9, 14, 19, 25, 38, 48};
    *h = mixed ? heights[(value >> 16) % 6] : 17;
    *w = 3 + (int)((value >> 8) % (uint32_t)(*h + 4));
}

static void check_atlas(void) {
    enum { WORD_BITS = 32 };
    uint32_t *bits = calloc(UI_ATLAS_SIZE * UI_ATLAS_SIZE / WORD_BITS, sizeof(*bits));
    assert(bits);
    UiAtlasShelves shelves = {0};
    uint32_t state = 59;
    unsigned placed = 0;
    while (true) {
        int w, h, x, y;
        glyph_size(&state, &w, &h, true);
        if (!ui_atlas_place(&shelves, w, h, &x, &y)) break;
        assert(x >= 0 && y >= 0 && x + w <= UI_ATLAS_SIZE && y + h <= UI_ATLAS_SIZE);
        for (int row = y; row < y + h; row++) {
            for (int col = x; col < x + w; col++) {
                unsigned pixel = (unsigned)(row * UI_ATLAS_SIZE + col);
                uint32_t bit = UINT32_C(1) << (pixel % WORD_BITS);
                assert(!(bits[pixel / WORD_BITS] & bit));
                bits[pixel / WORD_BITS] |= bit;
            }
        }
        placed++;
    }
    assert(placed > 5000);
    ui_atlas_reset(&shelves);
    int x, y;
    assert(!ui_atlas_place(&shelves, UI_ATLAS_SIZE + 1, 1, &x, &y));
    assert(ui_atlas_place(&shelves, UI_ATLAS_SIZE, UI_ATLAS_SIZE, &x, &y));
    assert(x == 0 && y == 0);
    assert(!ui_atlas_place(&shelves, 1, 1, &x, &y));
    free(bits);
}

static void bench_atlas(bool candidate, bool mixed) {
    enum { GLYPHS = 24000 };
    uint64_t times[SAMPLES];
    unsigned total_resets = 0, first_full = 0;
    for (int sample = -WARMUP; sample < SAMPLES; sample++) {
        uint32_t state = 59;
        UiAtlasShelves shelves = {0};
        OpenShelf open = {0};
        uint64_t sum = 0;
        unsigned resets = 0;
        uint64_t start = now_ns();
        for (unsigned i = 0; i < GLYPHS; i++) {
            int w, h, x, y;
            glyph_size(&state, &w, &h, mixed);
            bool fits = candidate ? ui_atlas_place(&shelves, w, h, &x, &y) : place_open_shelf(&open, w, h, &x, &y);
            if (!fits) {
                if (resets++ == 0) first_full = i;
                ui_atlas_reset(&shelves);
                open = (OpenShelf){0};
                assert(candidate ? ui_atlas_place(&shelves, w, h, &x, &y) : place_open_shelf(&open, w, h, &x, &y));
            }
            sum += (uint64_t)(x + y);
        }
        uint64_t elapsed = now_ns() - start;
        observed = sum;
        if (sample >= 0) {
            times[sample] = elapsed;
            total_resets += resets;
        }
    }
    printf("glyphs=%d first_full=%u resets_per_pass=%u alloc_calls=0 metadata_bytes=%zu ",
           GLYPHS, first_full, total_resets / SAMPLES, candidate ? sizeof(UiAtlasShelves) : sizeof(OpenShelf));
    report(times);
}

typedef struct { uint64_t words[4]; } Mask;

static void bench_clips(bool candidate) {
    enum { DRAWS = 8192, STACKS = 5, DEPTH = 4 };
    _Alignas(16) Mask masks[STACKS][DEPTH] = {0};
    for (unsigned i = 0; i < STACKS; i++) {
        for (unsigned j = 0; j < DEPTH; j++) masks[i][j].words[j] = i + 1;
    }
    uint64_t times[SAMPLES];
    Mask *flat = NULL;
    size_t capacity = 0, growths = 0, emitted = 0;
    uint64_t sum = 0;
    for (int sample = -WARMUP; sample < SAMPLES; sample++) {
        UiClipRange previous = {0}, cache[UI_CLIP_CACHE_SLOTS] = {0};
        emitted = 0;
        sum = 0;
        uint64_t start = now_ns();
        for (unsigned i = 0; i < DRAWS; i++) {
            unsigned stack = (i / 2) % STACKS;
            const Mask *key = masks[stack];
            if (key != previous.key) {
                UiClipRange *entry = candidate ? &cache[ui_clip_cache_slot(key)] : &previous;
                if (key != entry->key) {
                    if (emitted + DEPTH > capacity) {
                        capacity = capacity ? capacity * 2 : 64;
                        Mask *next = realloc(flat, capacity * sizeof(*flat));
                        assert(next);
                        flat = next;
                        growths++;
                    }
                    memcpy(flat + emitted, key, sizeof(masks[stack]));
                    *entry = (UiClipRange){key, (uint32_t)emitted, DEPTH};
                    emitted += DEPTH;
                }
                previous = *entry;
            }
            sum += flat[previous.first].words[0];
        }
        uint64_t elapsed = now_ns() - start;
        if (sample >= 0) times[sample] = elapsed;
    }
    assert(sum == 24572);
    printf("draws=%d copied_masks=%zu cold_growth_calls=%zu warm_alloc_calls=0 clip_capacity_bytes=%zu ",
           DRAWS, emitted, growths, capacity * sizeof(*flat));
    report(times);
    free(flat);
}

enum { RING_CAP = 512, MESSAGES = 32768, PUBLISH_BATCH = 32 };

typedef struct {
    _Alignas(128) _Atomic uint64_t indices[32];
    _Alignas(128) uint64_t slots[RING_CAP][8];
    _Atomic bool ready;
    bool candidate;
} Pipe;

static _Atomic uint64_t *pipe_head(Pipe *pipe) {
    return &pipe->indices[pipe->candidate ? 16 : 8];
}

static void *send_messages(void *arg) {
    Pipe *pipe = arg;
    _Atomic uint64_t *head = pipe_head(pipe);
    uint64_t cached_head = 0;
    while (!atomic_load_explicit(&pipe->ready, memory_order_acquire)) {}
    for (uint64_t tail = 0; tail < MESSAGES; tail++) {
        while (tail - cached_head == RING_CAP) cached_head = atomic_load_explicit(head, memory_order_acquire);
        uint64_t *slot = pipe->slots[tail % RING_CAP];
        for (int i = 0; i < 8; i++) slot[i] = tail + (uint64_t)i;
        atomic_store_explicit(&pipe->indices[0], tail + 1, memory_order_release);
    }
    return NULL;
}

static void bench_ipc(bool candidate) {
    uint64_t times[SAMPLES];
    Pipe pipe = {.candidate = candidate};
    for (int sample = -WARMUP; sample < SAMPLES; sample++) {
        _Atomic uint64_t *head = pipe_head(&pipe), *tail = pipe.indices;
        atomic_store_explicit(head, 0, memory_order_relaxed);
        atomic_store_explicit(tail, 0, memory_order_relaxed);
        atomic_store_explicit(&pipe.ready, false, memory_order_relaxed);
        pthread_t producer;
        assert(pthread_create(&producer, NULL, send_messages, &pipe) == 0);
        uint64_t sum = 0, start = now_ns();
        atomic_store_explicit(&pipe.ready, true, memory_order_release);
        for (uint64_t cursor = 0, end = 0; cursor < MESSAGES;) {
            while (end == cursor) end = atomic_load_explicit(tail, memory_order_acquire);
            uint64_t stop = candidate && end - cursor > PUBLISH_BATCH ? cursor + PUBLISH_BATCH : end;
            while (cursor < stop) {
                sum += pipe.slots[cursor % RING_CAP][0] + pipe.slots[cursor % RING_CAP][7];
                cursor++;
                if (!candidate) atomic_store_explicit(head, cursor, memory_order_release);
            }
            if (candidate) atomic_store_explicit(head, cursor, memory_order_release);
        }
        uint64_t elapsed = now_ns() - start;
        assert(pthread_join(producer, NULL) == 0);
        assert(sum == (uint64_t)MESSAGES * (MESSAGES + 6));
        if (sample >= 0) times[sample] = elapsed;
    }
    printf("messages=%d alloc_calls=0 ring_slot_bytes=%zu ", MESSAGES, sizeof(pipe.slots));
    report(times);
}

enum { POSTINGS = 32768, POSTING_BLOCK = 128 };

static size_t encode_varints(const uint32_t *deltas, uint8_t *packed) {
    size_t next = 0;
    for (unsigned i = 0; i < POSTINGS; i++) {
        uint32_t remaining = deltas[i];
        while (remaining >= 128) {
            packed[next++] = (uint8_t)(remaining | 128);
            remaining >>= 7;
        }
        packed[next++] = (uint8_t)remaining;
    }
    return next;
}

static size_t encode_blocks(const uint32_t *deltas, uint8_t *packed) {
    size_t next = 0;
    for (unsigned start = 0; start < POSTINGS; start += POSTING_BLOCK) {
        uint32_t bits = 0;
        for (unsigned i = 0; i < POSTING_BLOCK; i++) bits |= deltas[start + i];
        unsigned width = 32U - (unsigned)__builtin_clz(bits);
        packed[next++] = (uint8_t)width;
        uint64_t word = 0;
        unsigned used = 0;
        for (unsigned i = 0; i < POSTING_BLOCK; i++) {
            word |= (uint64_t)deltas[start + i] << used;
            used += width;
            while (used >= 8) {
                packed[next++] = (uint8_t)word;
                word >>= 8;
                used -= 8;
            }
        }
        assert(used == 0);
    }
    return next;
}

static uint64_t decode_varints(const uint8_t *packed) {
    uint64_t previous = 0, sum = 0;
    for (unsigned i = 0; i < POSTINGS; i++) {
        uint32_t delta = 0;
        unsigned shift = 0, code;
        do {
            code = *packed++;
            delta |= (code & 127) << shift;
            shift += 7;
        } while (code & 128);
        previous += delta;
        sum += previous;
    }
    return sum;
}

static uint64_t decode_blocks(const uint8_t *packed) {
    uint64_t previous = 0, sum = 0;
    for (unsigned start = 0; start < POSTINGS; start += POSTING_BLOCK) {
        unsigned width = *packed++;
        uint32_t mask = (UINT32_C(1) << width) - 1;
        uint64_t word = 0;
        unsigned used = 0;
        for (unsigned i = 0; i < POSTING_BLOCK; i++) {
            while (used < width) {
                word |= (uint64_t)*packed++ << used;
                used += 8;
            }
            previous += word & mask;
            sum += previous;
            word >>= width;
            used -= width;
        }
    }
    return sum;
}

static void bench_postings(bool candidate, bool skewed) {
    uint32_t deltas[POSTINGS], state = 59;
    uint64_t expected = 0, previous = 0, times[SAMPLES];
    uint8_t *packed = malloc(POSTINGS * 5);
    assert(packed);
    for (unsigned i = 0; i < POSTINGS; i++) {
        uint32_t value = random_word(&state);
        deltas[i] = skewed && (value >> 16) % 127 == 0 ? 100000 + (value & 255) : 1 + (value >> 12) % 15;
        previous += deltas[i];
        expected += previous;
    }
    size_t bytes = candidate ? encode_blocks(deltas, packed) : encode_varints(deltas, packed);
    for (int sample = -WARMUP; sample < SAMPLES; sample++) {
        uint64_t start = now_ns();
        uint64_t decoded = candidate ? decode_blocks(packed) : decode_varints(packed);
        uint64_t elapsed = now_ns() - start;
        assert(decoded == expected);
        if (sample >= 0) times[sample] = elapsed;
    }
    printf("postings=%d encoded_bytes=%zu warm_alloc_calls=0 ", POSTINGS, bytes);
    report(times);
    free(packed);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "check")) {
        check_atlas();
        puts("PASS atlas bounds, overlap, exhaustion and reset");
        return 0;
    }
    if (argc != 3 || (strcmp(argv[2], "before") && strcmp(argv[2], "after"))) return 2;
    bool candidate = !strcmp(argv[2], "after");
    printf("%s %s ", argv[1], argv[2]);
    if (!strcmp(argv[1], "atlas-mixed")) bench_atlas(candidate, true);
    else if (!strcmp(argv[1], "atlas-uniform")) bench_atlas(candidate, false);
    else if (!strcmp(argv[1], "clip-stream")) bench_clips(candidate);
    else if (!strcmp(argv[1], "ipc")) bench_ipc(candidate);
    else if (!strcmp(argv[1], "postings-dense")) bench_postings(candidate, false);
    else if (!strcmp(argv[1], "postings-skewed")) bench_postings(candidate, true);
    else return 2;
    return 0;
}

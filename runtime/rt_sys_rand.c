#include "rt_internal.h"
#include "rt_csprng.h"
#include <string.h>

enum { RAND_MAX_BYTES = 16 << 20 };

static bool draw(uint64_t *state, uint64_t *out) {
    if (!state) return rt_csprng_fill((uint8_t *)out, sizeof(*out));
    uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    *out = z ^ (z >> 31);
    return true;
}

static bool bounded(uint64_t *state, uint64_t bound, uint64_t *out) {
    uint64_t threshold = -bound % bound;
    do {
        if (!draw(state, out)) return false;
    } while (*out < threshold);
    *out %= bound;
    return true;
}

static V unavailable(void) { return rt_err(vs("random source unavailable")); }

static V signed_bits(uint64_t value) {
    int64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return vi(bits);
}

static V seeded(uint64_t state, V value) {
    static const char *state_keys[] = {"bits"};
    static const char *draw_keys[] = {"state", "value"};
    V bits = signed_bits(state);
    V fields[] = {record("rand::State", 1, state_keys, &bits, VUNIT), value};
    LmFrame frame = {lm_top, fields, 2};
    lm_top = &frame;
    return lm_return(&frame, record("rand::Draw", 2, draw_keys, fields, VUNIT));
}

static V random_int(uint64_t *state, int64_t low, int64_t high) {
    if (low >= high) return rt_err(vs("random range must have low < high"));
    uint64_t offset;
    if (!bounded(state, (uint64_t)high - (uint64_t)low, &offset)) return unavailable();
    V value = signed_bits((uint64_t)low + offset);
    return rt_ok(state ? seeded(*state, value) : value);
}

V instar_sys_rand_int(int n, V *args) {
    (void)n;
    return random_int(NULL, args[0].i, args[1].i);
}

V instar_sys_rand_next_int(int n, V *args) {
    (void)n;
    uint64_t state = (uint64_t)args[0].i;
    return random_int(&state, args[1].i, args[2].i);
}

static V uniform_float(uint64_t bits) {
    return vf((double)(bits >> 11) * 0x1.0p-53);
}

V instar_sys_rand_float(int n, V *args) {
    (void)n; (void)args;
    uint64_t bits;
    return draw(NULL, &bits) ? rt_ok(uniform_float(bits)) : unavailable();
}

V instar_sys_rand_bool(int n, V *args) {
    (void)n; (void)args;
    uint64_t bits;
    return draw(NULL, &bits) ? rt_ok(vb(bits & 1)) : unavailable();
}

V instar_sys_rand_next_float(int n, V *args) {
    (void)n;
    uint64_t state = (uint64_t)args[0].i, bits;
    draw(&state, &bits);
    return seeded(state, uniform_float(bits));
}

V instar_sys_rand_next_bool(int n, V *args) {
    (void)n;
    uint64_t state = (uint64_t)args[0].i, bits;
    draw(&state, &bits);
    return seeded(state, vb(bits & 1));
}

V instar_sys_rand_bytes(int n, V *args) {
    (void)n;
    int64_t count = args[0].i;
    if (count < 0 || count > RAND_MAX_BYTES) return rt_err(vs("invalid random byte count"));
    uint8_t *data;
    V result = lm_bytes_sized((size_t)count, &data);
    return rt_csprng_fill(data, (size_t)count) ? rt_ok(result) : unavailable();
}

V instar_sys_rand_shuffle(int n, V *args) {
    (void)n;
    int count = size(args[0]);
    if (count < 2) return rt_ok(args[0]);
    V result = lm_list_sized(count);
    LmFrame frame = {lm_top, &result, 1};
    lm_top = &frame;
    for (int i = 0; i < count; ++i) {
        uint64_t j;
        if (!bounded(NULL, (uint64_t)i + 1, &j)) return lm_return(&frame, unavailable());
        // Inside-out Fisher–Yates builds a new list and leaves the input untouched.
        if (j != (uint64_t)i) lm_list_put(result, i, lm_list_at(result, (int64_t)j));
        lm_list_put(result, (int64_t)j, lm_list_at(args[0], i));
        rt_charge(1);
    }
    return lm_return(&frame, rt_ok(result));
}

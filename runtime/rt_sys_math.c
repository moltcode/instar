#include "rt_internal.h"
#include <math.h>

V instar_math_abs_f(int n, V *args) {
    (void)n;
    return vf(fabs(args[0].f));
}

V instar_math_floor(int n, V *args) {
    (void)n;
    return vf(floor(args[0].f));
}

V instar_math_ceil(int n, V *args) {
    (void)n;
    return vf(ceil(args[0].f));
}

V instar_math_round(int n, V *args) {
    (void)n;
    return vf(round(args[0].f));
}

V instar_math_trunc(int n, V *args) {
    (void)n;
    return vf(trunc(args[0].f));
}

V instar_math_exp(int n, V *args) {
    (void)n;
    return vf(exp(args[0].f));
}

V instar_math_log(int n, V *args) {
    (void)n;
    return vf(log(args[0].f));
}

V instar_math_log2(int n, V *args) {
    (void)n;
    return vf(log2(args[0].f));
}

V instar_math_log10(int n, V *args) {
    (void)n;
    return vf(log10(args[0].f));
}

V instar_math_sin(int n, V *args) {
    (void)n;
    return vf(sin(args[0].f));
}

V instar_math_cos(int n, V *args) {
    (void)n;
    return vf(cos(args[0].f));
}

V instar_math_tan(int n, V *args) {
    (void)n;
    return vf(tan(args[0].f));
}

V instar_math_asin(int n, V *args) {
    (void)n;
    return vf(asin(args[0].f));
}

V instar_math_acos(int n, V *args) {
    (void)n;
    return vf(acos(args[0].f));
}

V instar_math_atan(int n, V *args) {
    (void)n;
    return vf(atan(args[0].f));
}

V instar_math_min_f(int n, V *args) {
    (void)n;
    return vf(fmin(args[0].f, args[1].f));
}

V instar_math_max_f(int n, V *args) {
    (void)n;
    return vf(fmax(args[0].f, args[1].f));
}

V instar_math_pow(int n, V *args) {
    (void)n;
    return vf(pow(args[0].f, args[1].f));
}

V instar_math_atan2(int n, V *args) {
    (void)n;
    return vf(atan2(args[0].f, args[1].f));
}

V instar_math_hypot(int n, V *args) {
    (void)n;
    return vf(hypot(args[0].f, args[1].f));
}

V instar_math_is_nan(int n, V *args) {
    (void)n;
    return vb(isnan(args[0].f));
}

V instar_math_is_inf(int n, V *args) {
    (void)n;
    return vb(isinf(args[0].f));
}

static uint64_t magnitude(int64_t value) {
    return value < 0 ? -(uint64_t)value : (uint64_t)value;
}

V instar_math_lcm(int n, V *args) {
    (void)n;
    uint64_t a = magnitude(args[0].i), b = magnitude(args[1].i);
    if (!a || !b) return vi(0);
    uint64_t gcd = a, rest = b;
    while (rest) {
        uint64_t remainder = gcd % rest;
        gcd = rest;
        rest = remainder;
    }
    if (a / gcd > INT64_MAX / b) lm_fail("integer overflow");
    return vi((int64_t)(a / gcd * b));
}

V instar_int_wrapping_add(int n, V *args) {
    (void)n;
    return vi((int64_t)((uint64_t)args[0].i + (uint64_t)args[1].i));
}

V instar_int_wrapping_sub(int n, V *args) {
    (void)n;
    return vi((int64_t)((uint64_t)args[0].i - (uint64_t)args[1].i));
}

V instar_int_wrapping_mul(int n, V *args) {
    (void)n;
    return vi((int64_t)((uint64_t)args[0].i * (uint64_t)args[1].i));
}

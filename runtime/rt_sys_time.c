#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

// Time & ISO-8601 UTC Formatting / Parsing (std::time)
V instar_sys_time_mono_ns(int n, V *args) {
    (void)n; (void)args;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return vi((int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec);
}

V instar_sys_time_format_iso(int n, V *args) {
    int64_t ms = (n >= 1) ? args[0].i : 0;
    time_t sec = (time_t)(ms / 1000);
    int rem_ms = (int)(ms % 1000);
    if (rem_ms < 0) { sec -= 1; rem_ms += 1000; }
    struct tm g;
    if (!gmtime_r(&sec, &g)) return vs("");
    char buf[96];
    snprintf(buf, sizeof(buf), "%04lld-%02d-%02dT%02d:%02d:%02d.%03dZ",
             (long long)g.tm_year + 1900, g.tm_mon + 1, g.tm_mday,
             g.tm_hour, g.tm_min, g.tm_sec, rem_ms);
    return vs(buf);
}

// Exactly `count` digits, or -1.
static int iso_digits(const char **p, const char *end, int count) {
    int value = 0;
    if (end - *p < count) return -1;
    for (int i = 0; i < count; i++, (*p)++) {
        if (**p < '0' || **p > '9') return -1;
        value = value * 10 + (**p - '0');
    }
    return value;
}

static bool iso_char(const char **p, const char *end, char want) {
    if (*p == end || **p != want) return false;
    (*p)++;
    return true;
}

static int days_in_month(int year, int month) {
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return days[month - 1] + (month == 2 && leap ? 1 : 0);
}

// Days from 1970-01-01. timegm() won't do, because on macOS it fails for every year before 1900.
static int64_t days_since_epoch(int year, int month, int day) {
    int y = (month > 2 ? year : year - 1) + 400; // a year that starts in March ends in its leap day
    int day_of_year = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    return (int64_t)y * 365 + y / 4 - y / 100 + y / 400 + day_of_year - 719468 - 146097;
}

// YYYY-MM-DD, a T or a space, hh:mm:ss, then a fraction and a zone (Z, +hh:mm or +hhmm), which
// may both be left out. No zone means UTC.
V instar_sys_time_parse_iso(int n, V *args) {
    if (n < 1) return rt_none();
    const char *p = str(args[0]);
    const char *end = p + size(args[0]);
    int parts[6];
    static const char after[] = "--T::";
    for (int i = 0; i < 6; i++) {
        if ((parts[i] = iso_digits(&p, end, i == 0 ? 4 : 2)) < 0) return rt_none();
        if (i < 5 && !iso_char(&p, end, after[i]) && !(i == 2 && iso_char(&p, end, ' '))) return rt_none();
    }
    int year = parts[0], month = parts[1], day = parts[2];
    if (month < 1 || month > 12 || day < 1 || day > days_in_month(year, month)) return rt_none();
    if (parts[3] > 23 || parts[4] > 59 || parts[5] > 60) return rt_none(); // 60 is a leap second

    int ms = 0;
    if (iso_char(&p, end, '.')) {
        const char *first = p;
        for (int mult = 100; p < end && *p >= '0' && *p <= '9'; p++, mult /= 10) ms += (*p - '0') * mult;
        if (p == first) return rt_none();
    }
    int64_t offset = 0;
    if (p < end && (*p == '+' || *p == '-')) {
        int sign = *p++ == '-' ? -1 : 1;
        int hours = iso_digits(&p, end, 2);
        (void)iso_char(&p, end, ':');
        int minutes = iso_digits(&p, end, 2);
        if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59) return rt_none();
        offset = sign * (hours * 3600 + minutes * 60);
    } else if (!iso_char(&p, end, 'Z')) {
        (void)iso_char(&p, end, 'z');
    }
    if (p != end) return rt_none();

    int64_t seconds = days_since_epoch(year, month, day) * 86400 + parts[3] * 3600 + parts[4] * 60 + parts[5];
    return rt_some(vi((seconds - offset) * 1000 + ms));
}

// Compare both string primitives to a direct scan on deterministic byte strings.
// Include periodic inputs, NULs, partial matches and the 32-byte algorithm switch.
#include "value.h"
#include <string.h>

static unsigned random_byte(void) {
    static uint32_t seed = 607;
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed & 255;
}

static int reference(const char *hay, int n, const char *term, int m) {
    for (int i = 0; i <= n - m; i++)
        if (!memcmp(hay + i, term, (size_t)m)) return i;
    return -1;
}

int main(void) {
    char hay[256], term[128];
    for (int test = 0; test < 10000; test++) {
        int n = (int)random_byte(), m = (int)random_byte() % 128;
        int alphabet = 1 + test % 11;
        int period = 1 + (int)random_byte() % 64;
        for (int j = 0; j < n; j++)
            hay[j] = j < period ? (char)(random_byte() % alphabet) : hay[j - period];
        if (m <= n && test % 3) {
            int offset = (int)random_byte() % (n - m + 1);
            memcpy(term, hay + offset, (size_t)m);
            if (m && test % 3 == 2) term[random_byte() % (unsigned)m] ^= 1;
        } else {
            for (int j = 0; j < m; j++) term[j] = (char)(random_byte() % alphabet);
        }
        V args[] = {literal(hay, n), literal(term, m)};
        V found = B_String_find(args[0], args[1]);
        int want = reference(hay, n, term, m);
        bool match = want < 0 ? is_tag(found, "None")
                              : is_tag(found, "Some") && at(found, 0).i == want;
        if (!match || B_String_contains(args[0], args[1]).i != (want >= 0)) {
            fprintf(stderr, "search mismatch at case %d (n=%d, m=%d)\n", test, n, m);
            return 1;
        }
        if (test % 128 == 0) lm_cleanup();
    }
    lm_cleanup();
    puts("PASS 10000 substring searches against a direct scan");
}

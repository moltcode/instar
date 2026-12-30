#include "rt_internal.h"
#include "rt_netpoll.h"
#include <stdlib.h>
#include <string.h>

enum { RATE_MAX_KEYS = 4096, RATE_SCALE = 1000 };
typedef struct RateBucket {
    int64_t updated, credit;
    uint8_t key[32];
} RateBucket;

typedef struct WebRateTable {
    int64_t capacity, burst, rate;
    RateBucket buckets[];
} WebRateTable;

_Static_assert(sizeof(RateBucket) == 48 && sizeof(WebRateTable) == 24, "rate table byte bound");

static void rate_cleanup(void *table, V pid, V reason) {
    (void)pid;
    (void)reason;
    free(table);
}

V instar_web_rate_init(int n, V *args) {
    InstarProc *owner = rt_sched ? rt_sched->current : NULL;
    if (!owner || owner->web_rate_table || n != 3 ||
        args[0].kind != V_INT || args[1].kind != V_INT || args[2].kind != V_INT)
        return vb(false);
    int64_t capacity = args[0].i, burst = args[1].i, rate = args[2].i;
    if (capacity < 1 || capacity > RATE_MAX_KEYS ||
        burst < 1 || burst > 1000000 || rate < 1 || rate > 1000000) return vb(false);
    WebRateTable *table = calloc(1, sizeof(*table) + (size_t)capacity * sizeof(RateBucket));
    if (!table) return vb(false);
    table->capacity = capacity;
    table->burst = burst * RATE_SCALE;
    table->rate = rate;
    if (!rt_add_exit_hook(owner, rate_cleanup, table)) {
        free(table);
        return vb(false);
    }
    owner->web_rate_table = table;
    return vb(true);
}

static int64_t rate_credit(const WebRateTable *table, const RateBucket *bucket, int64_t now) {
    int64_t elapsed = now - bucket->updated;
    if (elapsed <= 0) return bucket->credit;
    if (elapsed > table->burst / table->rate) return table->burst;
    int64_t credit = bucket->credit + elapsed * table->rate;
    return credit > table->burst ? table->burst : credit;
}

V instar_web_rate_take(int n, V *args) {
    InstarProc *owner = rt_sched ? rt_sched->current : NULL;
    WebRateTable *table = owner ? owner->web_rate_table : NULL;
    if (!table || n != 1 || args[0].kind != V_BYTES || size(args[0]) != 32) return vb(false);
    const char *key = str(args[0]);
    // Zero marks an empty slot, independently of the monotonic clock's origin.
    int64_t now = rt_netpoll_now_ms() + 1;
    RateBucket *replace = NULL;
    for (int64_t i = 0; i < table->capacity; i++) {
        RateBucket *b = &table->buckets[i];
        if (!b->updated) {
            replace = b;
            break;
        }
        int64_t credit = rate_credit(table, b, now);
        if (memcmp(b->key, key, sizeof(b->key)) == 0) {
            if (credit < RATE_SCALE) return vb(false);
            b->credit = credit - RATE_SCALE;
            b->updated = now;
            return vb(true);
        }
        // Reclaim only a fully refilled bucket. Churning keys cannot restore credit.
        if (credit == table->burst && (!replace || b->updated < replace->updated)) replace = b;
    }
    if (!replace) return vb(false);
    memcpy(replace->key, key, sizeof(replace->key));
    replace->updated = now;
    replace->credit = table->burst - RATE_SCALE;
    return vb(true);
}

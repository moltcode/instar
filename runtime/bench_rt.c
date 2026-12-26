#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt.h"
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ns(void) {
    struct timespec ts;
#ifdef CLOCK_UPTIME_RAW
    clock_gettime(CLOCK_UPTIME_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static size_t rss_bytes(void) {
#ifdef __APPLE__
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        return (size_t)info.resident_size;
    }
#elif defined(__linux__)
    FILE *statm = fopen("/proc/self/statm", "r");
    if (statm) {
        size_t pages;
        int fields = fscanf(statm, "%*s %zu", &pages);
        fclose(statm);
        long page_size = sysconf(_SC_PAGESIZE);
        if (fields == 1 && page_size > 0) return pages * (size_t)page_size;
    }
#endif
    return 0;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a;
    int64_t y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

// ---------------------------------------------------------------------------
// 1. Ping-Pong (200k round-trips = 400k messages, plus latency percentiles)
// ---------------------------------------------------------------------------
static V bench_pong_actor(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V msg = rt_receive(-1, NULL, NULL, &sel);
        if (is_tag(msg, "Ping")) {
            rt_reply(at(msg, 1), vi(at(msg, 0).i + 1));
        } else {
            rt_stop();
        }
    }
}

static V main_bench_pingpong(V *env, V *args) {
    (void)env; (void)args;
    V pong = rt_spawn(false, bench_pong_actor, 0, NULL);
    V pf[2] = { vi(0), VUNIT };
    V req = tag("Ping", 2, pf);
    LmFrame f = { lm_top, &req, 1 };
    lm_top = &f;

    // Warmup
    for (int i = 0; i < 10000; i++) {
        (void)rt_call(pong, req, 5000);
    }

    const int N = 200000;
    const int SAMPLE = 20000;
    int64_t *lats = (int64_t *)malloc((size_t)SAMPLE * sizeof(int64_t));

    int64_t t0 = now_ns();
    for (int i = 0; i < N; i++) {
        if (i < SAMPLE) {
            int64_t s0 = now_ns();
            V r = rt_call(pong, req, 5000);
            int64_t s1 = now_ns();
            (void)r;
            lats[i] = s1 - s0;
        } else {
            (void)rt_call(pong, req, 5000);
        }
        if ((i & 4095) == 0) lm_collect();
    }
    int64_t t1 = now_ns();

    qsort(lats, (size_t)SAMPLE, sizeof(int64_t), cmp_i64);
    double secs = (double)(t1 - t0) / 1e9;
    double msgs_per_sec = (2.0 * N) / secs;
    printf("  ping_pong     : %9.0f msgs/s  (%7.0f calls/s)  p50=%4lldns  p99=%5lldns  p99.9=%6lldns\n",
           msgs_per_sec, (double)N / secs,
           (long long)lats[SAMPLE / 2],
           (long long)lats[(SAMPLE * 99) / 100],
           (long long)lats[(SAMPLE * 999) / 1000]);
    free(lats);
    rt_send(pong, tag("Stop", 0, NULL));
    lm_top = f.prev;
    return VUNIT;
}

// ---------------------------------------------------------------------------
// 2. Fan-in (100 senders x 2,000 msgs = 200,000 messages)
// ---------------------------------------------------------------------------
static V fanin_sender_actor(V *env, V *args) {
    (void)env;
    V sink = args[0];
    int count = (int)args[1].i;
    V m = vi(1);
    for (int i = 0; i < count; i++) {
        (void)rt_send(sink, m);
        rt_poll();
    }
    rt_stop();
}

static V main_bench_fanin(V *env, V *args) {
    (void)env; (void)args;
    const int SENDERS = 100;
    const int PER_SENDER = 2000;
    const int TOTAL = SENDERS * PER_SENDER;
    V self = rt_self();

    int64_t t0 = now_ns();
    for (int s = 0; s < SENDERS; s++) {
        V a[2] = { self, vi(PER_SENDER) };
        (void)rt_spawn(false, fanin_sender_actor, 2, a);
    }
    int64_t sum = 0;
    for (int i = 0; i < TOTAL; i++) {
        int sel = -1;
        V m = rt_receive(-1, NULL, NULL, &sel);
        sum += m.i;
    }
    int64_t t1 = now_ns();
    double secs = (double)(t1 - t0) / 1e9;
    printf("  fan_in        : %9.0f msgs/s  (sum=%lld, %.2fms)\n",
           (double)TOTAL / secs, (long long)sum, secs * 1000.0);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// 3. Selective scan (1,000 deferred messages + targeted match x 100 rounds)
// ---------------------------------------------------------------------------
static int bench_select_target(V msg, V *env) {
    return (msg.kind == V_INT && msg.i == env[0].i) ? 0 : -1;
}

static V main_bench_selective(V *env, V *args) {
    (void)env; (void)args;
    const int NOISE = 1000;
    const int ROUNDS = 100;
    V self = rt_self();

    // Enqueue 1000 deferred noise items once
    for (int i = 0; i < NOISE; i++) {
        (void)rt_send(self, vi(-1));
    }

    int64_t *lats = (int64_t *)malloc((size_t)ROUNDS * sizeof(int64_t));
    int64_t t0 = now_ns();
    for (int r = 0; r < ROUNDS; r++) {
        V want = vi(r + 1);
        (void)rt_send(self, want);
        int64_t s0 = now_ns();
        int sel = -1;
        V got = rt_receive(5000, bench_select_target, &want, &sel);
        int64_t s1 = now_ns();
        (void)got;
        lats[r] = s1 - s0;
    }
    int64_t t1 = now_ns();
    // Drain noise
    for (int i = 0; i < NOISE; i++) {
        int sel = -1;
        (void)rt_receive(0, NULL, NULL, &sel);
    }

    qsort(lats, (size_t)ROUNDS, sizeof(int64_t), cmp_i64);
    double secs = (double)(t1 - t0) / 1e9;
    printf("  selective_scan: %9.0f scans/s (1k deferred) p50=%5lldns p99=%6lldns\n",
           (double)ROUNDS / secs, (long long)lats[ROUNDS / 2], (long long)lats[(ROUNDS * 99) / 100]);
    free(lats);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// 4. Spawn / Exit Churn (50,000 actors)
// ---------------------------------------------------------------------------
static V noop_actor(V *env, V *args) {
    (void)env;
    if (args[0].kind == V_PID) {
        (void)rt_send(args[0], vi(1));
    }
    rt_stop();
}

static V main_bench_churn(V *env, V *args) {
    (void)env; (void)args;
    const int N = 50000;
    V self = rt_self();
    int64_t t0 = now_ns();
    for (int i = 0; i < N; i++) {
        (void)rt_spawn(false, noop_actor, 1, &self);
        int sel = -1;
        (void)rt_receive(-1, NULL, NULL, &sel);
    }
    int64_t t1 = now_ns();
    double secs = (double)(t1 - t0) / 1e9;
    printf("  spawn_churn   : %9.0f procs/s (%d actors in %.2fms)\n",
           (double)N / secs, N, secs * 1000.0);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// 5. Binary Transfer (100,000 sends of 4 KiB immutable Bytes)
// ---------------------------------------------------------------------------
static V bin_sink_actor(V *env, V *args) {
    (void)env;
    V done = args[0];
    int count = (int)args[1].i;
    int64_t total_bytes = 0;
    for (int i = 0; i < count; i++) {
        int sel = -1;
        V b = rt_receive(-1, NULL, NULL, &sel);
        total_bytes += (int64_t)v_bytes_len(b);
    }
    rt_send(done, vi(total_bytes));
    rt_stop();
}

static V main_bench_binary(V *env, V *args) {
    (void)env; (void)args;
    const int N = 100000;
    uint8_t raw[4096];
    memset(raw, 0x5A, sizeof(raw));
    V payload = v_bytes(raw, sizeof(raw));
    V self = rt_self();
    V sargs[2] = { self, vi(N) };
    V sink = rt_spawn(false, bin_sink_actor, 2, sargs);

    int64_t t0 = now_ns();
    for (int i = 0; i < N; i++) {
        (void)rt_send(sink, payload);
        if ((i & 1023) == 0) rt_poll();
    }
    int sel = -1;
    V tot = rt_receive(-1, NULL, NULL, &sel);
    int64_t t1 = now_ns();
    double secs = (double)(t1 - t0) / 1e9;
    double gib_s = ((double)tot.i / (1024.0 * 1024.0 * 1024.0)) / secs;
    printf("  binary_4KiB   : %9.0f msgs/s  (%.2f GiB/s zero-copy)\n",
           (double)N / secs, gib_s);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// 6. Idle Actor Memory Footprint (5,000 parked actors)
// ---------------------------------------------------------------------------
static V idle_parked_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    (void)rt_receive(-1, NULL, NULL, &sel);
    rt_stop();
}

static V main_bench_footprint(V *env, V *args) {
    (void)env; (void)args;
    const int N = 5000;
    V *pids = (V *)malloc((size_t)N * sizeof(V));
    size_t rss0 = rss_bytes();
    for (int i = 0; i < N; i++) {
        pids[i] = rt_spawn(false, idle_parked_actor, 0, NULL);
    }
    // Let all 5,000 actors run once and park in receive
    rt_sleep(5);
    size_t rss1 = rss_bytes();
    double delta_kb = (rss1 > rss0) ? (double)(rss1 - rss0) / 1024.0 : 0.0;
    printf("  idle_footprint: %5d actors -> +%.1f MiB RSS (%.2f KiB/actor, peak=%.1f MiB)\n",
           N, delta_kb / 1024.0, delta_kb / (double)N, (double)rss1 / (1024.0 * 1024.0));
    for (int i = 0; i < N; i++) rt_kill(pids[i]);
    free(pids);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// 7. Preemption Polling Overhead (100M tight loop iters: raw vs rt_poll)
// ---------------------------------------------------------------------------
static volatile int64_t g_sink_val = 0;

static __attribute__((noinline)) int64_t raw_loop(int64_t n) {
    int64_t acc = 0;
    for (int64_t i = 0; i < n; i++) {
        acc = (acc * 3 + i) ^ (acc >> 1);
    }
    return acc;
}

static __attribute__((noinline)) int64_t polled_loop(int64_t n) {
    int64_t acc = 0;
    for (int64_t i = 0; i < n; i++) {
        acc = (acc * 3 + i) ^ (acc >> 1);
        rt_poll();
    }
    return acc;
}

static V main_bench_poll_overhead(V *env, V *args) {
    (void)env; (void)args;
    const int64_t N = 50000000LL;
    g_sink_val = raw_loop(1000000LL);
    int64_t t0 = now_ns();
    g_sink_val = raw_loop(N);
    int64_t t1 = now_ns();

    int64_t yields0 = rt_stat_yields();
    int64_t t2 = now_ns();
    g_sink_val = polled_loop(N);
    int64_t t3 = now_ns();
    int64_t yields1 = rt_stat_yields();

    double raw_ms = (double)(t1 - t0) / 1e6;
    double poll_ms = (double)(t3 - t2) / 1e6;
    double pct = ((poll_ms - raw_ms) / raw_ms) * 100.0;
    printf("  poll_overhead : raw=%.2fms  polled=%.2fms  overhead=%+.1f%% (%lld yields on %lldM iters)\n",
           raw_ms, poll_ms, pct, (long long)(yields1 - yields0), (long long)(N / 1000000));
    return VUNIT;
}

static void run_b(InstarFn fn, size_t stack_kb, int64_t mbox_lim) {
    RtConfig cfg = {
        .actor_stack_bytes = stack_kb * 1024,
        .default_mailbox_limit = mbox_lim,
    };
    rt_run_with(fn, &cfg);
    lm_cleanup();
}

int main(void) {
    puts("Instar Native Runtime Benchmarks");
    run_b(main_bench_pingpong, 64, 65536);
    run_b(main_bench_fanin, 64, 250000);
    run_b(main_bench_selective, 64, 65536);
    run_b(main_bench_churn, 64, 65536);
    run_b(main_bench_binary, 64, 150000);
    run_b(main_bench_footprint, 2, 65536);
    run_b(main_bench_poll_overhead, 64, 65536);
    return 0;
}

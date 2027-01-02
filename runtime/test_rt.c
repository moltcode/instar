#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "rt_internal.h"
#include "rt_csprng.h"
#include "rt_net_internal.h"
#include "../entry.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

extern V instar_sys_proc_spawn(int n, V *args);
extern V instar_sys_watch_start(int n, V *args);
extern V instar_sys_watch_stop(int n, V *args);
extern V instar_list_tally(int n, V *args);

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static int g_tests_passed = 0;

static V rev_spawn_pinned(int wid, int64_t mlimit, const char *ov_name, int64_t max_heap,
                          InstarFn fn, int n, V *args);

static void await_dead(V pid) {
    for (int i = 0; rt_is_alive(pid).i; i++) {
        CHECK(i < 10000);
        rt_sleep(1);
    }
}

// ---------------------------------------------------------------------------
// Test 1: Counter & Worker Mailbox (with VirtualClock 30s idle stop)
// ---------------------------------------------------------------------------
static V mailbox_actor(V *env, V *args) {
    (void)env;
    V held = args[0];
    LmFrame f = { lm_top, &held, 1 };
    lm_top = &f;

    for (;;) {
        int sel = -1;
        V msg = rt_receive(30000, NULL, NULL, &sel);
        if (sel < 0) {
            lm_top = f.prev;
            rt_stop();
        }
        if (is_tag(msg, "Put")) {
            V s = at(msg, 0);
            V r = at(msg, 1);
            if (is_tag(held, "None")) {
                rt_reply(r, vb(true));
                held = tag("Some", 1, &s);
            } else {
                rt_reply(r, vb(false));
            }
        } else if (is_tag(msg, "Peek")) {
            rt_reply(at(msg, 0), held);
        } else if (is_tag(msg, "Take")) {
            rt_reply(at(msg, 0), held);
            held = tag("None", 0, NULL);
        } else if (is_tag(msg, "Stop")) {
            lm_top = f.prev;
            rt_stop();
        }
        lm_poll();
    }
}

static V main_test_mailbox(V *env, V *args) {
    (void)env; (void)args;
    V init = tag("None", 0, NULL);
    V p = rt_spawn(false, mailbox_actor, 1, &init);

    V slot = VUNIT;
    V peek = tag("Peek", 1, &slot);
    V take = tag("Take", 1, &slot);
    V none = tag("None", 0, NULL);

    CHECK(equal(rt_call(p, peek, 1000), tag("Ok", 1, &none)));

    V p1a[2] = { vs("first"), VUNIT };
    V p2a[2] = { vs("second"), VUNIT };
    V t = vb(true), fa = vb(false);
    CHECK(equal(rt_call(p, tag("Put", 2, p1a), 1000), tag("Ok", 1, &t)));
    CHECK(equal(rt_call(p, tag("Put", 2, p2a), 1000), tag("Ok", 1, &fa)));

    V s1 = vs("first"), some1 = tag("Some", 1, &s1);
    CHECK(equal(rt_call(p, peek, 1000), tag("Ok", 1, &some1)));
    CHECK(equal(rt_call(p, take, 1000), tag("Ok", 1, &some1)));
    CHECK(equal(rt_call(p, peek, 1000), tag("Ok", 1, &none)));

    // Advance virtual clock 20s, do a Peek (resets 30s idle timer!), advance 20s more -> still alive!
    rt_sleep(20000);
    CHECK(equal(rt_call(p, peek, 1000), tag("Ok", 1, &none)));
    rt_sleep(20000);
    CHECK(rt_is_alive(p).i == 1);

    // Advance 31s idle -> actor stops cleanly via `after 30s => stop`!
    rt_sleep(31000);
    CHECK(rt_is_alive(p).i == 0);
    V np = tag("NoProc", 0, NULL);
    CHECK(equal(rt_call(p, peek, 1000), tag("Err", 1, &np)));
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 2: 1-Worker Preemption (non-allocating infinite spinner + chunked eq + OOM)
// ---------------------------------------------------------------------------
static volatile int64_t g_spinner_iters = 0;
static volatile int64_t g_timer_fired = 0;

static V spinner_actor(V *env, V *args) {
    (void)env; (void)args;
    int64_t acc = 0;
    for (;;) {
        acc += 1;
        g_spinner_iters = acc;
        rt_poll();
    }
    return VUNIT;
}

static V pong_actor(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V msg = rt_receive(-1, NULL, NULL, &sel);
        if (is_tag(msg, "Ping")) {
            V n = at(msg, 0);
            rt_reply(at(msg, 1), vi(n.i + 1));
        } else if (is_tag(msg, "Stop")) {
            rt_stop();
        }
    }
}

static V timer_actor(V *env, V *args) {
    (void)env; (void)args;
    rt_sleep(5);
    g_timer_fired = 1;
    rt_stop();
}

static V heavy_cmp_actor(V *env, V *args) {
    (void)env;
    V a = args[0];
    V b = args[1];
    V r = args[2];
    bool eq = rt_equal_chunked(a, b);
    rt_send(r, vb(eq));
    rt_stop();
}

static V oom_actor(V *env, V *args) {
    (void)env; (void)args;
    for (int i = 0; i < 100; i++) {
        rt_charge_bytes(1024);
        rt_poll();
    }
    rt_stop();
}

static V main_test_preemption(V *env, V *args) {
    (void)env; (void)args;
    g_spinner_iters = 0;
    g_timer_fired = 0;

    // 1. Non-allocating infinite spinner beside ping responder & timer on 1 worker
    V spin = rt_spawn(false, spinner_actor, 0, NULL);
    V pong = rt_spawn(false, pong_actor, 0, NULL);
    V tim = rt_spawn(false, timer_actor, 0, NULL);
    (void)tim;

    for (int i = 0; i < 20; i++) {
        V pf[2] = { vi(i), VUNIT };
        V res = rt_call(pong, tag("Ping", 2, pf), 5000);
        V exp = vi(i + 1);
        CHECK(equal(res, tag("Ok", 1, &exp)));
    }
    CHECK(g_spinner_iters >= 4000);
    CHECK(rt_stat_yields() > 0);

    // Let timer fire despite spinner running continuously
    rt_sleep(10);
    CHECK(g_timer_fired == 1);

    // Kill infinite spinner cleanly
    rt_kill(spin);
    await_dead(spin);
    rt_send(pong, tag("Stop", 0, NULL));

    // 2. Large chunked equality comparison yields mid-operation
    size_t big_sz = 256 * 1024;
    char *buf1 = (char *)malloc(big_sz + 1);
    char *buf2 = (char *)malloc(big_sz + 1);
    memset(buf1, 'A', big_sz); buf1[big_sz] = '\0';
    memset(buf2, 'A', big_sz); buf2[big_sz] = '\0';
    V s1 = literal(buf1, big_sz);
    V s2 = literal(buf2, big_sz);
    free(buf1); free(buf2);

    int64_t red_before = rt_stat_reductions();
    V self = rt_self();
    V cmp_args[3] = { s1, s2, self };
    (void)rt_spawn(false, heavy_cmp_actor, 3, cmp_args);
    int sel = -1;
    V cmp_res = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && cmp_res.i == 1);
    CHECK(rt_stat_reductions() > red_before + 500);

    // 3. Per-actor max_heap_bytes terminates ONLY the runaway actor with OutOfMemory
    const char *okeys[3] = { "max_heap_bytes", "mailbox_limit", "overflow" };
    V cap = vi(4096);
    V mlim = vi(64);
    V ovals[3] = { tag("Some", 1, &cap), tag("Some", 1, &mlim), tag("Reject", 0, NULL) };
    V opts = v_record(3, okeys, ovals);
    V oomp = rt_spawn_with(false, opts, oom_actor, 0, NULL);
    V tagger = closure(NULL, 0, NULL, 1);
    (void)tagger;
    // Wait via call to observe OutOfMemory exit reason
    V req_s = VUNIT;
    V cres = rt_call(oomp, tag("Ping", 1, &req_s), 5000);
    V oom_r = tag("OutOfMemory", 0, NULL);
    V ex_oom = tag("Exited", 1, &oom_r);
    CHECK(equal(cres, tag("Err", 1, &ex_oom)) || is_tag(at(cres, 0), "NoProc"));
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 3: Virtual-Time Call Races & Ties (Reply vs Exit vs Timeout vs 0ms)
// ---------------------------------------------------------------------------
static V reply_then_crash_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(-1, NULL, NULL, &sel);
    rt_reply(at(msg, 0), vi(99));
    rt_panic("crash_after_reply");
}

static V crash_before_reply_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    (void)rt_receive(-1, NULL, NULL, &sel);
    rt_panic("crash_before_reply");
}

static V slow_reply_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(-1, NULL, NULL, &sel);
    rt_sleep(100);
    // Reply AFTER caller's 50ms timeout -> must be harmless discard (zero UAF!)
    rt_reply(at(msg, 0), vi(123));
    rt_stop();
}

static int g_zero_call_received = 0;
static V zero_probe_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(200, NULL, NULL, &sel);
    if (sel >= 0) {
        g_zero_call_received = 1;
        rt_reply(at(msg, 0), vi(1));
    }
    rt_stop();
}

static V main_test_races(V *env, V *args) {
    (void)env; (void)args;
    V slot = VUNIT;
    V req = tag("Ask", 1, &slot);

    // 1. Reply published before crash wins deterministically
    V p1 = rt_spawn(false, reply_then_crash_actor, 0, NULL);
    V ok99 = vi(99);
    CHECK(equal(rt_call(p1, req, 1000), tag("Ok", 1, &ok99)));

    // 2. Crash before reply yields Err(Exited(Panic(...))) immediately (before 10s timeout)
    int64_t t0 = rt_now_ms();
    V p2 = rt_spawn(false, crash_before_reply_actor, 0, NULL);
    V r2 = rt_call(p2, req, 10000);
    CHECK(rt_now_ms() - t0 < 1000);
    V pan_s = vs("crash_before_reply");
    V pan = tag("Panic", 1, &pan_s);
    V ex = tag("Exited", 1, &pan);
    CHECK(equal(r2, tag("Err", 1, &ex)));

    // 3. Timeout at exact deadline + late reply is safe no-op
    V p3 = rt_spawn(false, slow_reply_actor, 0, NULL);
    V r3 = rt_call(p3, req, 50);
    V to = tag("Timeout", 0, NULL);
    CHECK(equal(r3, tag("Err", 1, &to)));
    rt_sleep(150); // let slow_reply_actor execute late rt_reply safely
    CHECK(rt_is_alive(p3).i == 0);

    // 4. Zero-duration call expires BEFORE admission
    g_zero_call_received = 0;
    V p4 = rt_spawn(false, zero_probe_actor, 0, NULL);
    V r4 = rt_call(p4, req, 0);
    CHECK(equal(r4, tag("Err", 1, &to)));
    rt_sleep(250);
    CHECK(g_zero_call_received == 0);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 4: Selective Receive, _ => defer, after 0ms, Flood Fairness & Control Lane
// ---------------------------------------------------------------------------
static int select_wanted_or_cancel(V msg, V *env) {
    if (is_tag(msg, "Item") && at(msg, 0).i == env[0].i) return 0;
    if (is_tag(msg, "Cancel")) return 1;
    return -1; // _ => defer
}

static int select_never_match(V msg, V *env) {
    (void)msg; (void)env;
    return -1;
}

static int select_down_only(V msg, V *env) {
    (void)env;
    return is_tag(msg, "Down") ? 0 : -1;
}

static V selective_actor(V *env, V *args) {
    (void)env;
    V reporter = args[0];
    // Wait briefly so all 3 messages are already queued: [Item(8), Item(3), Cancel]
    rt_sleep(10);
    int sel = -1;
    V want = vi(3);
    V m1 = rt_receive(1000, select_wanted_or_cancel, &want, &sel);
    CHECK(sel == 0 && is_tag(m1, "Item") && at(m1, 0).i == 3);

    // Next receive must see oldest retained message first: Item(8), then Cancel!
    V m2 = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(m2, "Item") && at(m2, 0).i == 8);
    V m3 = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(m3, "Cancel"));
    rt_send(reporter, tag("Done", 0, NULL));
    rt_stop();
}

static V flood_target_actor(V *env, V *args) {
    (void)env;
    V reporter = args[0];
    // Wait for flood to accumulate, then verify after 0ms scans snapshot only
    rt_sleep(10);
    int sel = -1;
    (void)rt_receive(0, select_never_match, NULL, &sel);
    CHECK(sel == -1);

    // Now wait with positive deadline 50ms while flood continues -> must fire after 50ms!
    int64_t t0 = rt_now_ms();
    (void)rt_receive(50, select_never_match, NULL, &sel);
    CHECK(sel == -1);
    CHECK(rt_now_ms() - t0 >= 50);
    rt_send(reporter, tag("FloodDone", 0, NULL));
    rt_stop();
}

static V flooder_actor(V *env, V *args) {
    (void)env;
    V target = args[0];
    for (int i = 0; i < 6000; i++) {
        V x = vi(i);
        (void)rt_send(target, tag("Noise", 1, &x));
        if ((i & 63) == 0) rt_sleep(1);
    }
    rt_stop();
}

static V down_tagger_fn(V *env, V *args) {
    (void)env;
    return tag("Down", 1, &args[0]);
}

static V bounded_ctrl_actor(V *env, V *args) {
    (void)env;
    V target = args[0];
    V reporter = args[1];
    V tagger = closure(down_tagger_fn, 0, NULL, 1);
    (void)rt_monitor(target, tagger);
    rt_send(reporter, tag("Armed", 0, NULL));

    // Sleep so mailbox fills completely (8/8), then target dies -> Down arrives on control lane!
    rt_sleep(20);
    int sel = -1;
    V msg = rt_receive(1000, select_down_only, NULL, &sel);
    CHECK(sel == 0 && is_tag(msg, "Down"));
    rt_send(reporter, tag("CtrlOk", 0, NULL));
    rt_stop();
}

static V idle_victim_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    (void)rt_receive(-1, NULL, NULL, &sel);
    rt_stop();
}

static V main_test_selective_and_bounded(V *env, V *args) {
    (void)env; (void)args;
    V self = rt_self();

    // 1. Selective receive order preservation
    V sp = rt_spawn(false, selective_actor, 1, &self);
    V v8 = vi(8), v3 = vi(3);
    rt_send(sp, tag("Item", 1, &v8));
    rt_send(sp, tag("Item", 1, &v3));
    rt_send(sp, tag("Cancel", 0, NULL));
    int sel = -1;
    V r1 = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(r1, "Done"));

    // 2. after 0ms snapshot & flood-fair positive after deadline
    V ft = rt_spawn(false, flood_target_actor, 1, &self);
    V fl = rt_spawn(false, flooder_actor, 1, &ft);
    V r2 = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(r2, "FloodDone"));
    rt_kill(fl);

    // 3. Bounded mailbox Reject + Reserved Control Lane bypass
    V victim = rt_spawn(false, idle_victim_actor, 0, NULL);
    const char *okeys[3] = { "max_heap_bytes", "mailbox_limit", "overflow" };
    V cap8 = vi(8);
    V ovals[3] = { tag("None", 0, NULL), tag("Some", 1, &cap8), tag("Reject", 0, NULL) };
    V bargs[2] = { victim, self };
    V bounded = rt_spawn_with(false, v_record(3, okeys, ovals), bounded_ctrl_actor, 2, bargs);
    V armed = rt_receive(1000, NULL, NULL, &sel);
    CHECK(is_tag(armed, "Armed"));

    // Fill all 8 slots
    for (int i = 0; i < 8; i++) {
        V x = vi(i);
        CHECK(is_tag(rt_send(bounded, tag("Fill", 1, &x)), "Ok"));
    }
    // 9th send MUST be rejected with Err(MailboxFull)
    V x9 = vi(9);
    V mf = tag("MailboxFull", 0, NULL);
    CHECK(equal(rt_send(bounded, tag("Fill", 1, &x9)), tag("Err", 1, &mf)));
    V cs = VUNIT;
    CHECK(equal(rt_call(bounded, tag("Ask", 1, &cs), 1000), tag("Err", 1, &mf)));

    // Kill victim while bounded's user mailbox is 8/8 full -> Down STILL arrives via control lane!
    rt_kill(victim);
    V ctrl = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(ctrl, "CtrlOk"));
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 5: Links, Monitors, Demonitor Flush, and Exact BEAM Kill Semantics
// ---------------------------------------------------------------------------
static V trap_exit_tagger(V *env, V *args) {
    (void)env;
    return tag("LinkedExit", 1, &args[0]);
}

static V trapping_worker_actor(V *env, V *args) {
    (void)env; (void)args;
    rt_trap_exit(closure(trap_exit_tagger, 0, NULL, 1));
    int sel = -1;
    (void)rt_receive(-1, NULL, NULL, &sel);
    rt_stop();
}

static V main_test_kill_and_demonitor(V *env, V *args) {
    (void)env; (void)args;
    // Main traps exits, spawns linked worker that ALSO traps exits
    rt_trap_exit(closure(trap_exit_tagger, 0, NULL, 1));
    V w = rt_spawn(true, trapping_worker_actor, 0, NULL);
    rt_sleep(5); // let worker install trap_exit

    // Direct kill(w) is UNTRAPPABLE at w even though w called trap_exit!
    rt_kill(w);
    int sel = -1;
    V msg = rt_receive(1000, NULL, NULL, &sel);
    // Linked peer (main) TRAPS propagated ExitReason::Killed!
    V killed = tag("Killed", 0, NULL);
    CHECK(sel == 0 && equal(msg, tag("LinkedExit", 1, &killed)));
    CHECK(rt_is_alive(w).i == 0);

    // Monitor on dead PID -> delivers Custom("noproc")
    V m_dead = rt_monitor(w, closure(down_tagger_fn, 0, NULL, 1));
    (void)m_dead;
    V dm = rt_receive(1000, NULL, NULL, &sel);
    V np_s = vs("noproc"), cust = tag("Custom", 1, &np_s);
    CHECK(sel == 0 && equal(dm, tag("Down", 1, &cust)));

    // Demonitor flushes already-queued Down message!
    V v2 = rt_spawn(false, idle_victim_actor, 0, NULL);
    V m2 = rt_monitor(v2, closure(down_tagger_fn, 0, NULL, 1));
    rt_kill(v2);
    rt_sleep(5); // v2 has died and queued Down onto main
    rt_demonitor(m2);
    (void)rt_receive(0, NULL, NULL, &sel);
    CHECK(sel == -1); // flushed!
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 6: Supervisor Fault Injection (Duplicate, Rollback, Strategies, Budget, DynSup)
// ---------------------------------------------------------------------------
static int g_stop_order[16];
static int g_stop_count = 0;
static int g_start_counts[8];

static V record_stop_worker(V *env, V *args) {
    (void)env;
    int id = (int)args[0].i;
    rt_trap_exit(closure(trap_exit_tagger, 0, NULL, 1));
    for (;;) {
        int sel = -1;
        V msg = rt_receive(-1, NULL, NULL, &sel);
        if (is_tag(msg, "LinkedExit")) {
            g_stop_order[g_stop_count++] = id;
            rt_stop_reason(at(msg, 0));
        }
        if (is_tag(msg, "Crash")) {
            rt_panic("worker_crash");
        }
        if (is_tag(msg, "Ping")) {
            rt_reply(at(msg, 0), vi(id));
        }
    }
}

static V start_rec_worker_fn(V *env, V *args) {
    (void)args;
    int idx = (int)env[0].i;
    g_start_counts[idx]++;
    V a = vi(idx);
    V pid = rt_spawn(true, record_stop_worker, 1, &a);
    // Store latest pid in registry if provided in env[1]
    if (env[1].kind == V_RESOURCE) {
        char kbuf[16];
        snprintf(kbuf, sizeof(kbuf), "w%d", idx);
        rt_registry_unregister(env[1], vs(kbuf));
        (void)rt_registry_register(env[1], vs(kbuf), pid);
    }
    return pid;
}

static V start_fail_fn(V *env, V *args) {
    (void)env; (void)args;
    rt_panic("boot_boom");
}

static V main_test_supervisors(V *env, V *args) {
    (void)env; (void)args;
    const char *skeys[3] = { "strategy", "max_restarts", "within" };

    // 1. Duplicate child IDs rejected BEFORE starting anything
    memset(g_start_counts, 0, sizeof(g_start_counts));
    V e0[2] = { vi(0), VUNIT };
    V fn0 = closure(start_rec_worker_fn, 2, e0, 0);
    V c_dup0 = B_ChildSpec_permanent(vs("dup"), fn0);
    V c_dup1 = B_ChildSpec_permanent(vs("dup"), fn0);
    V opts1 = v_record(3, skeys, (V[]){ tag("OneForOne", 0, NULL), vi(5), vd(10000) });
    V dup_res = rt_supervisor_start(opts1, v_list(2, (V[]){ c_dup0, c_dup1 }));
    V ds = vs("dup"), de = tag("DuplicateChildId", 1, &ds);
    CHECK(equal(dup_res, tag("Err", 1, &de)));
    CHECK(g_start_counts[0] == 0);

    // 2. Startup failure at index 2 rolls back children 1 then 0 in STRICT REVERSE ORDER
    g_stop_count = 0;
    V e1[2] = { vi(1), VUNIT };
    V c0 = B_ChildSpec_permanent(vs("c0"), closure(start_rec_worker_fn, 2, e0, 0));
    V c1 = B_ChildSpec_permanent(vs("c1"), closure(start_rec_worker_fn, 2, e1, 0));
    V c2 = B_ChildSpec_permanent(vs("c2"), closure(start_fail_fn, 0, NULL, 0));
    V boot_fail = rt_supervisor_start(opts1, v_list(3, (V[]){ c0, c1, c2 }));
    CHECK(is_tag(boot_fail, "Err") && is_tag(at(boot_fail, 0), "StartFailed"));
    CHECK(strcmp(str(at(at(boot_fail, 0), 0)), "c2") == 0);
    CHECK(g_stop_count == 2 && g_stop_order[0] == 1 && g_stop_order[1] == 0);

    // 3. OneForOne restart + stale PID isolation + max_restarts escalation
    memset(g_start_counts, 0, sizeof(g_start_counts));
    g_stop_count = 0;
    V reg = rt_registry_new(vs("sup_workers"));
    V re0[2] = { vi(0), reg };
    V re1[2] = { vi(1), reg };
    V sc0 = B_ChildSpec_permanent(vs("w0"), closure(start_rec_worker_fn, 2, re0, 0));
    V sc1 = B_ChildSpec_permanent(vs("w1"), closure(start_rec_worker_fn, 2, re1, 0));
    V opts_lim = v_record(3, skeys, (V[]){ tag("OneForOne", 0, NULL), vi(2), vd(10000) });
    V sres = rt_supervisor_start(opts_lim, v_list(2, (V[]){ sc0, sc1 }));
    CHECK(is_tag(sres, "Ok"));
    V sup = at(sres, 0);

    V old_w1 = at(rt_registry_lookup(reg, vs("w1")), 0);
    // Crash #1 -> restarts w1 (attempt 1 of 2)
    rt_send(old_w1, tag("Crash", 0, NULL));
    rt_sleep(10);
    CHECK(g_start_counts[0] == 1 && g_start_counts[1] == 2);
    V new_w1 = at(rt_registry_lookup(reg, vs("w1")), 0);
    CHECK(!equal(old_w1, new_w1));
    // Stale PID cannot target replacement!
    V dead_err = tag("Dead", 0, NULL);
    CHECK(equal(rt_send(old_w1, tag("Crash", 0, NULL)), tag("Err", 1, &dead_err)));
    CHECK(rt_is_alive(old_w1).i == 0 && rt_is_alive(new_w1).i == 1);

    // Crash #2 -> restarts w1 (attempt 2 of 2)
    rt_send(new_w1, tag("Crash", 0, NULL));
    rt_sleep(10);
    CHECK(g_start_counts[1] == 3);
    V w1_v3 = at(rt_registry_lookup(reg, vs("w1")), 0);

    // Crash #3 -> exceeds max_restarts=2 -> shuts down w0 and escalates (supervisor exits)!
    g_stop_count = 0;
    rt_send(w1_v3, tag("Crash", 0, NULL));
    rt_sleep(20);
    CHECK(rt_is_alive(sup).i == 0);
    CHECK(g_stop_count == 1 && g_stop_order[0] == 0);
    CHECK(is_tag(rt_registry_lookup(reg, vs("w0")), "None"));

    // 4. RestForOne stops later siblings in reverse order and restarts in declaration order
    memset(g_start_counts, 0, sizeof(g_start_counts));
    g_stop_count = 0;
    V re2[2] = { vi(2), reg };
    V rc0 = B_ChildSpec_permanent(vs("r0"), closure(start_rec_worker_fn, 2, re0, 0));
    V rc1 = B_ChildSpec_permanent(vs("r1"), closure(start_rec_worker_fn, 2, re1, 0));
    V rc2 = B_ChildSpec_permanent(vs("r2"), closure(start_rec_worker_fn, 2, re2, 0));
    V opts_rfo = v_record(3, skeys, (V[]){ tag("RestForOne", 0, NULL), vi(5), vd(10000) });
    V rfo_res = rt_supervisor_start(opts_rfo, v_list(3, (V[]){ rc0, rc1, rc2 }));
    CHECK(is_tag(rfo_res, "Ok"));
    V rfo_sup = at(rfo_res, 0);
    V w1_rfo = at(rt_registry_lookup(reg, vs("w1")), 0);
    rt_send(w1_rfo, tag("Crash", 0, NULL));
    rt_sleep(10);
    // w0 untouched (starts==1), w2 stopped & both w1, w2 restarted (starts==2)
    CHECK(g_start_counts[0] == 1 && g_start_counts[1] == 2 && g_start_counts[2] == 2);
    CHECK(g_stop_count == 1 && g_stop_order[0] == 2);

    // Supervisor stop drains 2 -> 1 -> 0 in strict reverse order
    g_stop_count = 0;
    rt_supervisor_stop(rfo_sup);
    CHECK(g_stop_count == 3 && g_stop_order[0] == 2 && g_stop_order[1] == 1 && g_stop_order[2] == 0);

    // 5. DynamicSupervisor
    V ds_res = rt_dynsup_start(5, 10000);
    CHECK(is_tag(ds_res, "Ok"));
    V dsup = at(ds_res, 0);
    V dc_res = rt_dynsup_start_child(dsup, closure(start_rec_worker_fn, 2, re0, 0));
    CHECK(is_tag(dc_res, "Ok"));
    CHECK(rt_is_alive(at(dc_res, 0)).i == 1);
    rt_supervisor_stop(dsup);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 7: Registry, Typed Table (Hash + Ordered + Heir + Capacity + Counter)
// ---------------------------------------------------------------------------
static V table_owner_actor(V *env, V *args) {
    (void)env;
    V heir_opt = args[0];
    V reporter = args[1];
    const char *tkeys[3] = { "kind", "heir", "max_entries" };
    V cap = vi(3);
    V topts = v_record(3, tkeys, (V[]){ tag("Ordered", 0, NULL), heir_opt, tag("Some", 1, &cap) });
    V tbl = rt_table_new(topts);
    rt_table_put(tbl, vs("b"), vi(2));
    rt_table_put(tbl, vs("a"), vi(1));
    rt_send(reporter, tbl);
    // Wait for Stop
    int sel = -1;
    (void)rt_receive(-1, NULL, NULL, &sel);
    rt_stop();
}

static V overflow_writer_actor(V *env, V *args) {
    (void)env;
    V tbl = args[0];
    // Table has 3/3 entries -> 4th insert must panic WITHOUT mutating!
    rt_table_put(tbl, vs("z"), vi(99));
    rt_stop();
}

static V closed_reader_actor(V *env, V *args) {
    (void)env;
    V tbl = args[0];
    (void)rt_table_get(tbl, vs("a"));
    rt_stop();
}

static V main_test_registry_and_table(V *env, V *args) {
    (void)env; (void)args;
    V self = rt_self();
    int sel = -1;

    // 1. Table WITH live heir (main)
    V oargs[2] = { tag("Some", 1, &self), self };
    V owner = rt_spawn(false, table_owner_actor, 2, oargs);
    V tbl = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0);

    // Owner exits -> table transfers to heir (main) and remains open!
    rt_send(owner, tag("Stop", 0, NULL));
    rt_sleep(5);
    CHECK(rt_is_alive(owner).i == 0);
    V v1 = vi(1);
    CHECK(equal(rt_table_get(tbl, vs("a")), tag("Some", 1, &v1)));
    CHECK(rt_table_update_counter(tbl, vs("c"), 10).i == 10);
    CHECK(rt_table_update_counter(tbl, vs("c"), -3).i == 7);
    CHECK(rt_table_len(tbl).i == 3);

    // Ordered keys & range & prefix search
    V ks = rt_table_keys(tbl);
    CHECK(v_list_len(ks) == 3 && strcmp(str(v_list_at(ks, 0)), "a") == 0 &&
          strcmp(str(v_list_at(ks, 1)), "b") == 0 && strcmp(str(v_list_at(ks, 2)), "c") == 0);
    V rng = rt_table_range(tbl, vs("a"), vs("b"));
    CHECK(v_list_len(rng) == 2);

    // Capacity overflow panics writer WITHOUT mutating table!
    V ow = rt_spawn(false, overflow_writer_actor, 1, &tbl);
    rt_sleep(5);
    CHECK(rt_is_alive(ow).i == 0);
    CHECK(rt_table_len(tbl).i == 3);
    CHECK(is_tag(rt_table_get(tbl, vs("z")), "None"));

    // 2. Table WITHOUT heir closes immediately when owner dies
    V oargs2[2] = { tag("None", 0, NULL), self };
    V owner2 = rt_spawn(false, table_owner_actor, 2, oargs2);
    V tbl2 = rt_receive(1000, NULL, NULL, &sel);
    rt_send(owner2, tag("Stop", 0, NULL));
    rt_sleep(5);
    // Reading closed table panics reader cleanly
    V cr = rt_spawn(false, closed_reader_actor, 1, &tbl2);
    V m = rt_monitor(cr, closure(down_tagger_fn, 0, NULL, 1));
    (void)m;
    V d = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(d, "Down") && is_tag(at(d, 0), "Panic"));

    // 3. Registry prefix match & auto-unregister
    V reg = rt_registry_new(vs("jobs"));
    V w1 = rt_spawn(false, idle_victim_actor, 0, NULL);
    V w2 = rt_spawn(false, idle_victim_actor, 0, NULL);
    CHECK(is_tag(rt_registry_register(reg, vs("job:alpha"), w1), "Ok"));
    CHECK(is_tag(rt_registry_register(reg, vs("job:beta"), w2), "Ok"));
    CHECK(is_tag(rt_registry_register(reg, vs("job:alpha"), w2), "Err"));
    V pref = rt_registry_match_prefix(reg, vs("job:"));
    CHECK(v_list_len(pref) == 2);
    rt_kill(w1);
    rt_sleep(5);
    CHECK(is_tag(rt_registry_lookup(reg, vs("job:alpha")), "None"));
    CHECK(is_tag(rt_registry_lookup(reg, vs("job:beta")), "Some"));
    rt_kill(w2);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 8: Dirty FFI Pool (Non-blocking core + Overload Saturation + FS/OS)
// ---------------------------------------------------------------------------
static void slow_blocking_c_op(void *ud) {
    int *flag = (int *)ud;
    usleep(30000); // 30ms blocking OS sleep on dirty thread
    *flag = 1;
}

static V dirty_caller_actor(V *env, V *args) {
    (void)env;
    V reporter = args[0];
    int *done = (int *)calloc(1, sizeof(int));
    bool ok = rt_dirty_run(slow_blocking_c_op, done);
    int res = (ok && *done == 1);
    free(done);
    rt_send(reporter, vb(res));
    rt_stop();
}

static V main_test_dirty_pool(V *env, V *args) {
    (void)env; (void)args;
    V self = rt_self();

    // Launch 4 blocking C jobs while dirty_workers=1, dirty_queue_cap=2 ->
    // 1 running + 2 queued + 1 rejected (overload), while ping-pong keeps flying!
    for (int i = 0; i < 4; i++) {
        (void)rt_spawn(false, dirty_caller_actor, 1, &self);
    }

    // Core scheduler stays 100% responsive during dirty blocking ops
    V pong = rt_spawn(false, pong_actor, 0, NULL);
    for (int i = 0; i < 50; i++) {
        V pf[2] = { vi(i), VUNIT };
        V r = rt_call(pong, tag("Ping", 2, pf), 1000);
        CHECK(is_tag(r, "Ok") && at(r, 0).i == i + 1);
    }
    rt_send(pong, tag("Stop", 0, NULL));

    int ok_count = 0, rej_count = 0;
    for (int i = 0; i < 4; i++) {
        int sel = -1;
        V res = rt_receive(2000, NULL, NULL, &sel);
        CHECK(sel == 0);
        if (res.i) ok_count++;
        else rej_count++;
    }
    CHECK(ok_count >= 2 && rej_count >= 1);
    CHECK(rt_stat_dirty_rejected() >= 1);

    // FS read/write round-trip through dirty pool
    char tmp_path[64];
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/instar_rt_test_io_%d.txt", (int)getpid());
    V wres = B_fs_write_file(vs(tmp_path), vs("instar-native-ok"));
    CHECK(is_tag(wres, "Ok"));
    V rres = B_fs_read_file(vs(tmp_path));
    CHECK(is_tag(rres, "Ok") && strcmp(str(at(rres, 0)), "instar-native-ok") == 0);
    unlink(tmp_path);
    return VUNIT;
}

static _Atomic int dirty_gate_entered;
static _Atomic bool dirty_gate_open;

static void gated_dirty_job(void *ud) {
    (void)ud;
    atomic_fetch_add(&dirty_gate_entered, 1);
    while (!atomic_load(&dirty_gate_open)) usleep(100);
}

static V gated_dirty_actor(V *env, V *args) {
    (void)env;
    CHECK(rt_dirty_run(gated_dirty_job, NULL));
    (void)rt_send(args[0], vb(true));
    return VUNIT;
}

static V main_test_dirty_pool_grows_on_demand(V *env, V *args) {
    (void)env; (void)args;
    CHECK(rt_dirty_worker_count() == 0);
    for (int i = 0; i < 20; i++) CHECK(rt_dirty_run(NULL, NULL));
    CHECK(rt_dirty_worker_count() == 1);

    V self = rt_self();
    atomic_store(&dirty_gate_entered, 0);
    atomic_store(&dirty_gate_open, false);
    for (int i = 0; i < 3; i++) (void)rt_spawn(false, gated_dirty_actor, 1, &self);
    for (int i = 0; i < 1000 && atomic_load(&dirty_gate_entered) < 2; i++) rt_sleep(1);
    int started = atomic_load(&dirty_gate_entered);
    atomic_store(&dirty_gate_open, true);
    CHECK(started == 2 && rt_dirty_worker_count() == 2);
    for (int i = 0; i < 3; i++) {
        int sel = -1;
        CHECK(rt_receive(1000, NULL, NULL, &sel).i == 1 && sel == 0);
    }
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 9: GC Stress Across Context Switches (lm_collect on every actor turn)
// ---------------------------------------------------------------------------
static V gc_worker_actor(V *env, V *args) {
    (void)env;
    V id = args[0];
    V reporter = args[1];
    V acc = vs("seed");
    LmFrame f = { lm_top, NULL, 0 };
    V slots[3] = { id, reporter, acc };
    f.slots = slots;
    f.count = 3;
    lm_top = &f;

    for (int i = 0; i < 40; i++) {
        V tmp = op("+", slots[2], vs("x"));
        slots[2] = tmp;
        // Force full mark-and-sweep GC while 16 other actors are suspended!
        lm_collect();
        rt_yield_slow();
    }
    CHECK(size(slots[2]) == 4 + 40);
    rt_send(slots[1], slots[0]);
    lm_top = f.prev;
    rt_stop();
}

static V main_test_gc_stress(V *env, V *args) {
    (void)env; (void)args;
    V self = rt_self();
    for (int i = 0; i < 16; i++) {
        V a[2] = { vi(i), self };
        (void)rt_spawn(false, gc_worker_actor, 2, a);
    }
    int64_t sum = 0;
    for (int i = 0; i < 16; i++) {
        int sel = -1;
        V v = rt_receive(5000, NULL, NULL, &sel);
        CHECK(sel == 0);
        sum += v.i;
    }
    CHECK(sum == (15 * 16) / 2);
    return VUNIT;
}

static V main_test_empty_objects_consume_gc_budget(V *env, V *args) {
    (void)env; (void)args;

    // A wide parent fills one mark slice. The empty lists it discovers must
    // also consume mark budget before the collector can start sweeping.
    const int empty_count = 4097;
    V roots[2] = { tag("Parent", empty_count, NULL), sequence(8192, NULL) };
    RT_GC_PUSH(frame, roots, 2);
    for (int i = 0; i < empty_count; i++)
        set_at(roots[0], i, sequence(0, NULL));
    lm_poll(); // Promote the nursery with both roots still live.

    LmHeap *heap = lm_get_heap();
    int64_t before = lm_heap_live_bytes(heap);
    roots[1] = VUNIT;
    lm_heap_collect_soon(heap);
    lm_poll(); // Start major mark.
    lm_poll(); // Visit the first 4096 child edges.
    lm_poll(); // Visit the final edge and most of the empty objects.
    lm_poll(); // Finish marking the remaining empty objects.
    CHECK(lm_heap_live_bytes(heap) == before);
    lm_poll(); // Sweep the unrooted list.
    CHECK(lm_heap_live_bytes(heap) < before);

    RT_GC_POP(frame);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 10: Two-Node Distribution (Auth, Hash-Collision Schema Verify, Split, Reconnect)
// ---------------------------------------------------------------------------
static V dist_echo_actor(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V msg = rt_receive(-1, NULL, NULL, &sel);
        if (is_tag(msg, "Hold")) {
            // Deliberately hold reply until caller disconnects
            rt_sleep(500);
            rt_reply(at(msg, 0), vi(1));
        } else if (is_tag(msg, "Echo")) {
            rt_reply(at(msg, 1), at(msg, 0));
        } else if (is_tag(msg, "Stop")) {
            rt_stop();
        }
    }
}

static V disconnector_actor(V *env, V *args) {
    (void)env;
    RtDistNode *a = (RtDistNode *)v_res_ptr(args[0]);
    RtDistNode *b = (RtDistNode *)v_res_ptr(args[1]);
    rt_sleep(20);
    rt_dist_disconnect(a, b);
    rt_stop();
}

static V main_test_distribution(V *env, V *args) {
    (void)env; (void)args;
    RtDistNode *na = rt_dist_node_create("node_a", "secret_42");
    RtDistNode *nb = rt_dist_node_create("node_b", "secret_42");

    // Wrong auth token rejected
    CHECK(!rt_dist_connect(na, nb, "wrong"));
    // Matching auth succeeds
    CHECK(rt_dist_connect(na, nb, "secret_42"));

    V echo_local = rt_spawn(false, dist_echo_actor, 0, NULL);
    const char *schema_v1 = "type EchoMsg { Echo(Int, Reply<Int>), Hold(Reply<Int>), Stop }";
    const char *schema_bad = "type EchoMsg { Echo(String, Reply<Int>), Hold(Reply<Int>), Stop }";

    // Export with forced hash 0xDEADBEEF to test hash-collision defense!
    V rpid = rt_dist_export_pid(nb, echo_local, schema_v1, 0xDEADBEEFULL);

    // 1. Matching schema succeeds and caches in bounded LRU
    V ef[2] = { vi(77), VUNIT };
    V ok77 = vi(77);
    V r1 = rt_dist_call(na, rpid, schema_v1, 0xDEADBEEFULL, tag("Echo", 2, ef), 1000);
    CHECK(equal(r1, tag("Ok", 1, &ok77)));
    CHECK(rt_dist_schema_cache_len(na, nb) == 1);

    // 2. FORCED 64-BIT HASH COLLISION with different canonical schema -> ProtocolMismatch!
    V pm = tag("ProtocolMismatch", 0, NULL);
    V r2 = rt_dist_call(na, rpid, schema_bad, 0xDEADBEEFULL, tag("Echo", 2, ef), 1000);
    CHECK(equal(r2, tag("Err", 1, &pm)));

    // 3. Local-only closure rejected across node boundary
    V fn_val = closure(down_tagger_fn, 0, NULL, 1);
    V r3 = rt_dist_send(na, rpid, schema_v1, 0xDEADBEEFULL, fn_val);
    CHECK(equal(r3, tag("Err", 1, &pm)));

    // 4. Remote monitor + disconnect AFTER admission -> NodeUnreachable & NodeDown
    (void)rt_dist_monitor(na, rpid, closure(down_tagger_fn, 0, NULL, 1));
    V dargs[2] = { v_resource(99, na), v_resource(99, nb) };
    (void)rt_spawn(false, disconnector_actor, 2, dargs);

    V hslot = VUNIT;
    V r4 = rt_dist_call(na, rpid, schema_v1, 0xDEADBEEFULL, tag("Hold", 1, &hslot), 5000);
    CHECK(is_tag(r4, "Err") && is_tag(at(r4, 0), "NodeUnreachable"));
    CHECK(rt_dist_schema_cache_len(na, nb) == 0); // LRU cleared on NodeDown!

    int sel = -1;
    V dm = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(dm, "Down") && is_tag(at(dm, 0), "NodeDown"));

    // 5. Reconnect with fresh incarnation -> old rpid is stale (NoProc/Dead), fresh export works!
    uint64_t old_inc = rt_dist_incarnation(nb);
    CHECK(rt_dist_connect(na, nb, "secret_42"));
    CHECK(rt_dist_incarnation(nb) != old_inc);

    V np = tag("NoProc", 0, NULL);
    CHECK(equal(rt_dist_call(na, rpid, schema_v1, 0xDEADBEEFULL, tag("Echo", 2, ef), 1000),
                tag("Err", 1, &np)));

    V fresh_rpid = rt_dist_export_pid(nb, echo_local, schema_v1, 0);
    CHECK(equal(rt_dist_call(na, fresh_rpid, schema_v1, 0, tag("Echo", 2, ef), 1000),
                tag("Ok", 1, &ok77)));

    rt_send(echo_local, tag("Stop", 0, NULL));
    rt_dist_node_destroy(na);
    rt_dist_node_destroy(nb);
    return VUNIT;
}

static bool dist_failed(V got, const char *why) {
    return is_tag(got, "Err") && is_tag(at(got, 0), why);
}

static V destroyer_actor(V *env, V *args) {
    (void)env;
    rt_sleep(20);
    rt_dist_node_destroy((RtDistNode *)v_res_ptr(args[0]));
    rt_stop();
}

// A program can hold a remote PID, or wait in a call, after either node is destroyed.
static V main_test_distribution_lifetimes(V *env, V *args) {
    (void)env; (void)args;
    const char *schema = "type EchoMsg { Echo(Int, Reply<Int>), Hold(Reply<Int>), Stop }";
    RtDistNode *na = rt_dist_node_create("node_a", "key");
    RtDistNode *nb = rt_dist_node_create("node_b", "key");
    RtDistNode *nc = rt_dist_node_create("node_c", "key");
    CHECK(rt_dist_connect(na, nb, "key") && rt_dist_connect(nc, nb, "key"));
    V echo = rt_spawn(false, dist_echo_actor, 0, NULL);
    V rpid = rt_dist_export_pid(nb, echo, schema, 0);

    // Closures are found in every kind of value, at any depth.
    V fn = closure(down_tagger_fn, 0, NULL, 1);
    const char *rkeys[1] = { "callback" };
    CHECK(dist_failed(rt_dist_send(na, rpid, schema, 0, record("Job", 1, rkeys, &fn, VUNIT)), "ProtocolMismatch"));
    V entry[3] = { B_Map_new(), vs("callback"), fn };
    CHECK(dist_failed(rt_dist_send(na, rpid, schema, 0, B_insert(entry[0], entry[1], entry[2])), "ProtocolMismatch"));
    V deep_fn = fn, deep = VUNIT;
    for (int i = 0; i < 50000; i++) {
        deep_fn = tag("Cons", 1, &deep_fn);
        deep = tag("Cons", 1, &deep);
    }
    CHECK(dist_failed(rt_dist_send(na, rpid, schema, 0, deep_fn), "ProtocolMismatch"));
    CHECK(is_tag(rt_dist_send(na, rpid, schema, 0, deep), "Ok"));

    // The calling side's node goes away while the call waits.
    V node = v_resource(99, na), slot = VUNIT;
    (void)rt_spawn(false, destroyer_actor, 1, &node);
    V held = rt_dist_call(na, rpid, schema, 0, tag("Hold", 1, &slot), 5000);
    CHECK(dist_failed(held, "NodeUnreachable"));
    CHECK(dist_failed(rt_dist_send(na, rpid, schema, 0, vi(1)), "Dead"));

    // The node that exported the PID goes away.
    CHECK(is_tag(rt_dist_send(nc, rpid, schema, 0, vi(1)), "Ok"));
    rt_dist_node_destroy(nb);
    CHECK(dist_failed(rt_dist_send(nc, rpid, schema, 0, vi(1)), "Dead"));
    CHECK(dist_failed(rt_dist_call(nc, rpid, schema, 0, tag("Hold", 1, &slot), 1000), "NoProc"));
    (void)rt_dist_monitor(nc, rpid, closure(down_tagger_fn, 0, NULL, 1));
    int sel = -1;
    V down = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(down, "Down") && is_tag(at(down, 0), "Custom"));

    // A new node may reuse the freed address. The old PID still finds nothing.
    RtDistNode *nd = rt_dist_node_create("node_d", "key");
    CHECK(rt_dist_connect(nc, nd, "key"));
    CHECK(dist_failed(rt_dist_send(nc, rpid, schema, 0, vi(1)), "Dead"));
    rt_dist_node_destroy(nd);
    rt_dist_node_destroy(nc);
    rt_send(echo, tag("Stop", 0, NULL));
    return VUNIT;
}

// A node keeps a record of a monitor only while the monitor is there.
static V main_test_distribution_monitors(V *env, V *args) {
    (void)env; (void)args;
    const char *schema = "type EchoMsg { Echo(Int, Reply<Int>), Hold(Reply<Int>), Stop }";
    RtDistNode *na = rt_dist_node_create("node_a", "key");
    RtDistNode *nb = rt_dist_node_create("node_b", "key");
    CHECK(rt_dist_connect(na, nb, "key"));
    V echo = rt_spawn(false, dist_echo_actor, 0, NULL);
    V rpid = rt_dist_export_pid(nb, echo, schema, 0);
    V tagger = closure(down_tagger_fn, 0, NULL, 1);
    for (int i = 0; i < 100; i++) rt_demonitor(rt_dist_monitor(na, rpid, tagger));
    CHECK(rt_dist_mon_count(na) == 0);

    // It also goes when the watched process ends.
    (void)rt_dist_monitor(na, rpid, tagger);
    CHECK(rt_dist_mon_count(na) == 1);
    rt_send(echo, tag("Stop", 0, NULL));
    int sel = -1;
    V down = rt_receive(1000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(at(down, 0), "Normal") && rt_dist_mon_count(na) == 0);

    // A removed monitor stays quiet when the nodes part.
    V other = rt_spawn(false, dist_echo_actor, 0, NULL);
    V other_rpid = rt_dist_export_pid(nb, other, schema, 0);
    rt_demonitor(rt_dist_monitor(na, other_rpid, tagger));
    (void)rt_dist_monitor(na, other_rpid, tagger);
    rt_dist_disconnect(na, nb);
    CHECK(is_tag(at(rt_receive(1000, NULL, NULL, &sel), 0), "NodeDown"));
    (void)rt_receive(50, NULL, NULL, &sel);
    CHECK(sel < 0 && rt_dist_mon_count(na) == 0);
    rt_send(other, tag("Stop", 0, NULL));
    rt_dist_node_destroy(na);
    rt_dist_node_destroy(nb);
    return VUNIT;
}

static _Atomic int g_dist_racers;

static V dist_racer(V *env, V *args) {
    (void)env;
    RtDistNode *mine = (RtDistNode *)v_res_ptr(args[0]), *peer = (RtDistNode *)v_res_ptr(args[1]);
    atomic_fetch_add(&g_dist_racers, 1);
    for (long i = 0; i < 100000000 && atomic_load(&g_dist_racers) < 2; i++) sched_yield();
    if (args[2].i) rt_dist_disconnect(mine, peer);
    rt_dist_node_destroy(mine);
    return VUNIT;
}

// Two connected nodes are destroyed at once, each by its own worker.
static V main_test_distribution_destroy_race(V *env, V *args) {
    (void)env; (void)args;
    for (int i = 0; i < 400; i++) {
        RtDistNode *na = rt_dist_node_create("node_a", "key");
        RtDistNode *nb = rt_dist_node_create("node_b", "key");
        CHECK(rt_dist_connect(na, nb, "key"));
        atomic_store(&g_dist_racers, 0);
        V a[3] = { v_resource(99, na), v_resource(99, nb), vi(0) };
        V b[3] = { a[1], a[0], vi(i % 2) };
        V first = rev_spawn_pinned(1, 0, "Reject", 0, dist_racer, 3, a);
        V second = rev_spawn_pinned(2, 0, "Reject", 0, dist_racer, 3, b);
        await_dead(first);
        await_dead(second);
    }
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 36: What an Actor Holds Is Cleaned Up Once, However It Leaves
// ---------------------------------------------------------------------------
enum { HELD_RELEASED, HELD_KEPT, HELD_OOM, HELD_PANIC, HELD_KILLED, HELD_KILLED_IN_POOL, HELD_WAYS };
static _Atomic int g_held_cleanups[HELD_WAYS];
static void held_cleanup(void *ud) { atomic_fetch_add((_Atomic int *)ud, 1); }
static void held_job(void *ud) { (void)ud; usleep(20000); }

static V held_actor(V *env, V *args) {
    (void)env;
    int way = (int)args[0].i;
    _Atomic int *cleanups = &g_held_cleanups[way];
    if (way == HELD_KILLED_IN_POOL) (void)rt_dirty_submit_owned(held_job, held_cleanup, cleanups);
    rt_hold(held_cleanup, cleanups);
    if (way == HELD_OOM) rt_oom();
    if (way == HELD_PANIC) rt_panic("held");
    if (way == HELD_KILLED) (void)rt_sleep(60000);
    if (way == HELD_KEPT) rt_keep();
    rt_release();
    rt_release(); // nothing left
    return VUNIT;
}

static V main_test_held_resources(V *env, V *args) {
    (void)env; (void)args;
    for (int way = 0; way < HELD_WAYS; way++) {
        V arg = vi(way);
        V pid = rt_spawn(false, held_actor, 1, &arg);
        rt_sleep(5);
        rt_kill(pid);
        await_dead(pid);
        for (int i = 0; i < 200 && !atomic_load(&g_held_cleanups[way]) && way != HELD_KEPT; i++) rt_sleep(1);
        CHECK(atomic_load(&g_held_cleanups[way]) == (way == HELD_KEPT ? 0 : 1));
    }
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 11: Two-Version Hot Code Upgrade (Migration, Closure Pin, Reject v3, Rollback)
// ---------------------------------------------------------------------------
static V mod_v1_handler(V *env, V *args) {
    (void)env;
    V st = args[0];
    V msg = args[1];
    if (is_tag(msg, "Step")) {
        V next = vi(st.i + 1);
        rt_reply(at(msg, 0), next);
        return tag("Next", 1, &next);
    }
    return tag("Stop", 0, NULL);
}

static V mod_v2_handler(V *env, V *args) {
    (void)env;
    V st = args[0];
    V msg = args[1];
    if (is_tag(msg, "Step")) {
        V next = vi(st.i + 100);
        rt_reply(at(msg, 0), next);
        return tag("Next", 1, &next);
    }
    return tag("Stop", 0, NULL);
}

static V migrate_v1_to_v2(V old_state, bool *ok_out) {
    *ok_out = true;
    return vi(old_state.i * 10);
}

static V migrate_fail(V old_state, bool *ok_out) {
    (void)old_state;
    *ok_out = false;
    return VUNIT;
}

static V main_test_hot_upgrade(V *env, V *args) {
    (void)env; (void)args;
    RtCodeModule *mod = rt_code_module_create("counter_mod", 1, mod_v1_handler);
    V p = rt_code_spawn(mod, vi(10));
    V slot = VUNIT;
    V step = tag("Step", 1, &slot);

    // v1: 10 + 1 = 11
    V r1 = rt_call(p, step, 1000);
    CHECK(is_tag(r1, "Ok") && at(r1, 0).i == 11);

    // Pin a retained closure from v1!
    uint64_t pin = rt_code_pin_closure(mod, 1);
    CHECK(pin != 0);

    // Load v2 (migrates state 11 -> 110, adds +100 -> 210)
    CHECK(is_tag(rt_code_load_version(mod, 2, mod_v2_handler, migrate_v1_to_v2), "Ok"));
    V r2 = rt_call(p, step, 1000);
    CHECK(is_tag(r2, "Ok") && at(r2, 0).i == 210);
    CHECK(rt_code_active_versions(mod) == 2); // v1 still pinned by closure!

    // Attempt loading v3 while v1 closure is pinned -> Err(PreviousVersionStillPinned) (no forced purge!)
    V l3 = rt_code_load_version(mod, 3, mod_v2_handler, migrate_fail);
    CHECK(is_tag(l3, "Err") && is_tag(at(l3, 0), "PreviousVersionStillPinned"));

    // Unpin v1 closure -> v1 unloads cleanly!
    rt_code_unpin_closure(mod, pin);
    CHECK(rt_code_active_versions(mod) == 1);

    // Load v3 with FAILING migration -> actor rolls back to v2 cleanly (210 + 100 = 310)!
    CHECK(is_tag(rt_code_load_version(mod, 3, mod_v1_handler, migrate_fail), "Ok"));
    V r3 = rt_call(p, step, 1000);
    CHECK(is_tag(r3, "Ok") && at(r3, 0).i == 310);

    rt_send(p, tag("Stop", 0, NULL));
    rt_sleep(5);
    rt_code_module_destroy(mod);
    return VUNIT;
}

static V main_test_code_module_lifetimes(V *env, V *args) {
    (void)env; (void)args;
    RtCodeModule *mod = rt_code_module_create("counter_mod", 1, mod_v1_handler);
    V p = rt_code_spawn(mod, vi(10)), slot = VUNIT;
    V step = tag("Step", 1, &slot);
    CHECK(at(rt_call(p, step, 1000), 0).i == 11);

    // One number for two handlers would run new code on state nobody migrated.
    V dup = rt_code_load_version(mod, 1, mod_v2_handler, migrate_fail);
    CHECK(dist_failed(dup, "VersionAlreadyLoaded"));
    CHECK(rt_code_active_versions(mod) == 1 && at(rt_call(p, step, 1000), 0).i == 12);
    uint64_t pin = rt_code_pin_closure(mod, 1);
    CHECK(is_tag(rt_code_load_version(mod, 2, mod_v2_handler, NULL), "Ok"));
    CHECK(dist_failed(rt_code_load_version(mod, 1, mod_v2_handler, NULL), "VersionAlreadyLoaded"));
    rt_code_unpin_closure(mod, pin);

    // An actor killed before its first run holds no version, and a running one keeps the module.
    rt_kill(rt_code_spawn(mod, vi(0)));
    rt_code_module_destroy(mod);
    CHECK(at(rt_call(p, step, 1000), 0).i == 112);
    rt_send(p, tag("Stop", 0, NULL));
    await_dead(p);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 12: Observability (sys::processes, sys::info, bounded trace ring)
// ---------------------------------------------------------------------------
static V main_test_observability(V *env, V *args) {
    (void)env; (void)args;
    rt_trace_enable(true, 4); // tiny cap=4 to test bounded dropping!
    V self = rt_self();
    V w = rt_spawn(false, idle_victim_actor, 0, NULL);
    for (int i = 0; i < 10; i++) {
        rt_send(w, vi(i));
    }

    V procs = rt_sys_processes();
    CHECK(v_list_len(procs) >= 2);
    V info_opt = rt_sys_info(w);
    CHECK(is_tag(info_opt, "Some"));
    V info = at(info_opt, 0);
    CHECK(field(info, "mailbox_len").i == 10);
    CHECK(equal(field(info, "pid"), w));

    int64_t dropped = 0;
    V evs = rt_trace_drain(&dropped);
    CHECK(v_list_len(evs) == 4 && dropped > 0);
    rt_kill(w);
    (void)self;
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 13: Exact Virtual-Clock Deadline Ties & INT64_MAX Duration Saturation
// ---------------------------------------------------------------------------
static V tie_reply_at_deadline_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(-1, NULL, NULL, &sel);
    // Advance clock to EXACT tie (t == deadline = 100) BEFORE caller resumes, then reply!
    rt_vclock_advance(100);
    rt_reply(at(msg, 0), vi(777));
    rt_stop();
}

static V tie_crash_at_deadline_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    (void)rt_receive(-1, NULL, NULL, &sel);
    // Advance clock to EXACT tie (t == deadline) BEFORE caller resumes, then crash!
    rt_vclock_advance(100);
    rt_panic("tie_crash");
}

static V reply_just_before_deadline_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(-1, NULL, NULL, &sel);
    // Reply at t == 99 (1ms BEFORE deadline), THEN clock reaches 100 before caller resumes!
    rt_vclock_advance(99);
    rt_reply(at(msg, 0), vi(888));
    rt_vclock_advance(1);
    rt_stop();
}

static V fast_reply_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(INT64_MAX, NULL, NULL, &sel);
    CHECK(sel == 0);
    rt_reply(at(msg, 0), vi(42));
    rt_stop();
}

static V main_test_deadline_ties_and_saturation(V *env, V *args) {
    (void)env; (void)args;
    V slot = VUNIT;
    V req = tag("Ask", 1, &slot);
    V to = tag("Timeout", 0, NULL);

    // 1. Reply at exact t == deadline BEFORE caller resumes -> Timeout MUST win!
    V p1 = rt_spawn(false, tie_reply_at_deadline_actor, 0, NULL);
    CHECK(equal(rt_call(p1, req, 100), tag("Err", 1, &to)));

    // 2. Crash at exact t == deadline BEFORE caller resumes -> Timeout MUST win!
    V p2 = rt_spawn(false, tie_crash_at_deadline_actor, 0, NULL);
    CHECK(equal(rt_call(p2, req, 100), tag("Err", 1, &to)));

    // 3. Reply at t == deadline - 1, then clock advances to deadline before resume -> Ok(888) wins!
    V p3 = rt_spawn(false, reply_just_before_deadline_actor, 0, NULL);
    V ok888 = vi(888);
    CHECK(equal(rt_call(p3, req, 100), tag("Ok", 1, &ok888)));

    // 4. INT64_MAX duration saturation (must NOT wrap negative or fire prematurely!)
    rt_vclock_advance(10000);
    V p4 = rt_spawn(false, fast_reply_actor, 0, NULL);
    V ok42 = vi(42);
    CHECK(equal(rt_call(p4, req, INT64_MAX), tag("Ok", 1, &ok42)));
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 14: Embedded NUL Bytes & Kill Mid-Dirty-FFI Safety
// ---------------------------------------------------------------------------
static V kill_mid_dirty_actor(V *env, V *args) {
    (void)env; (void)args;
    // Run a slow subprocess via dirty pool; parent will kill us mid-wait!
    (void)B_os_capture(vs("/bin/sleep"), v_list(1, (V[]){ vs("0.05") }));
    rt_stop();
}

static V main_test_nul_and_dirty_kill(V *env, V *args) {
    (void)env; (void)args;
    // 1. Embedded NUL in strings: "a\0b" != "a\0c"
    V s1 = literal("a\0b", 3);
    V s2 = literal("a\0c", 3);
    V s3 = literal("a\0b", 3);
    CHECK(rt_equal_chunked(s1, s3));
    CHECK(!rt_equal_chunked(s1, s2));

    // Table scan_prefix with embedded NUL
    const char *tkeys[3] = { "kind", "heir", "max_entries" };
    V tbl = rt_table_new(v_record(3, tkeys, (V[]){ tag("Hash", 0, NULL), tag("None", 0, NULL), tag("None", 0, NULL) }));
    rt_table_put(tbl, s1, vi(1));
    rt_table_put(tbl, s2, vi(2));
    V m1 = rt_table_scan_prefix(tbl, literal("a\0b", 3));
    CHECK(v_list_len(m1) == 1 && equal(v_list_at(m1, 0), s1));
    V m2 = rt_table_scan_prefix(tbl, literal("a\0", 2));
    CHECK(v_list_len(m2) == 2);

    // Registry match_prefix with embedded NUL
    V reg = rt_registry_new(vs("nul_reg"));
    V w1 = rt_spawn(false, idle_victim_actor, 0, NULL);
    V w2 = rt_spawn(false, idle_victim_actor, 0, NULL);
    CHECK(is_tag(rt_registry_register(reg, s1, w1), "Ok"));
    CHECK(is_tag(rt_registry_register(reg, s2, w2), "Ok"));
    V rp = rt_registry_match_prefix(reg, literal("a\0c", 3));
    CHECK(v_list_len(rp) == 1 && equal(v_list_at(rp, 0), s2));
    rt_kill(w1);
    rt_kill(w2);

    // 2. Kill actor mid-dirty-FFI job (must detach cleanly without UAF!)
    V dk = rt_spawn(false, kill_mid_dirty_actor, 0, NULL);
    rt_sleep(10);
    rt_kill(dk);
    rt_sleep(80); // let dirty thread finish & free detached DirtyTask cleanly!
    CHECK(rt_is_alive(dk).i == 0);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 15: Non-Tail Stack Overflow Terminates ONLY That Actor with Panic("stack too deep")
// ---------------------------------------------------------------------------
static __attribute__((noinline)) void touch_buf(volatile char *buf, int64_t depth) {
    buf[0] = (char)(depth & 0x7F);
    buf[4095] = (char)((depth + 1) & 0x7F);
}

static __attribute__((noinline)) int64_t deep_recurse(int64_t depth) {
    volatile char frame[4096];
    touch_buf(frame, depth);
    rt_check_stack(65536);
    if (depth <= 0) return frame[0];
    int64_t sub = deep_recurse(depth - 1);
    return (sub * 3) ^ frame[4095];
}

static V stack_blow_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(-1, NULL, NULL, &sel);
    (void)msg;
    int64_t v = deep_recurse(1000);
    rt_reply(at(msg, 0), vi(v));
    rt_stop();
}

static V main_test_stack_overflow(V *env, V *args) {
    (void)env; (void)args;
    V survivor = rt_spawn(false, pong_actor, 0, NULL);
    V blower = rt_spawn(false, stack_blow_actor, 0, NULL);

    V slot = VUNIT;
    V res = rt_call(blower, tag("Go", 1, &slot), 5000);
    V reason_txt = vs("stack too deep");
    V panic_r = tag("Panic", 1, &reason_txt);
    V ex = tag("Exited", 1, &panic_r);
    CHECK(equal(res, tag("Err", 1, &ex)));
    CHECK(rt_is_alive(blower).i == 0);

    // Survivor actor and root node remain completely healthy!
    V pf[2] = { vi(10), VUNIT };
    V ok11 = vi(11);
    CHECK(equal(rt_call(survivor, tag("Ping", 2, pf), 1000), tag("Ok", 1, &ok11)));
    rt_send(survivor, tag("Stop", 0, NULL));
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 16: Dirty FFI Completion Race With No Active Timers (No False Deadlock)
// ---------------------------------------------------------------------------
static void tiny_dirty_job(void *ud) {
    int *v = (int *)ud;
    int spins = ((*v) % 128) * 200;
    for (volatile int k = 0; k < spins; k++) {}
    (*v)++;
}

static void zero_spin_dirty_job(void *ud) {
    (void)ud;
}

static V fire_and_forget_dirty_actor(V *env, V *args) {
    (void)env; (void)args;
    CHECK(rt_dirty_run(zero_spin_dirty_job, NULL));
    rt_stop();
}

static V fast_dirty_exit_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V msg = rt_receive(-1, NULL, NULL, &sel);
    rt_send(rt_self(), vs("spurious"));
    CHECK(rt_dirty_run(zero_spin_dirty_job, NULL));
    rt_reply(at(msg, 0), vi(1));
    rt_stop();
}

static V main_test_dirty_completion_no_false_deadlock(V *env, V *args) {
    (void)env; (void)args;
    int count = 0;
    for (int i = 0; i < 4000; i++) {
        // Mirror open_store(): spawn a fresh actor (on runq, parks with no timer)
        // right before submitting a fast dirty FFI job!
        V parked = rt_spawn(false, idle_victim_actor, 0, NULL);
        CHECK(rt_dirty_run(tiny_dirty_job, &count));
        rt_kill(parked);
    }
    CHECK(count == 4000);

    // Short-lived actors doing 0-spin dirty FFI then immediately exiting
    // (covers fast completion before yield + spurious send + immediate rt_finish_exit free).
    V slot = VUNIT;
    V req = tag("Go", 1, &slot);
    V ok1 = vi(1);
    for (int i = 0; i < 1000; i++) {
        V ff = rt_spawn(false, fire_and_forget_dirty_actor, 0, NULL);
        if ((i & 1) == 0) rt_send(ff, vs("spurious"));
        V p = rt_spawn(false, fast_dirty_exit_actor, 0, NULL);
        CHECK(equal(rt_call(p, req, 5000), tag("Ok", 1, &ok1)));
    }
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 17: Cryptography Official RFC Vectors (SHA-256/512, HMAC, HKDF,
//          ChaCha20-Poly1305 RFC 8439, X25519 RFC 7748, Ed25519 RFC 8032)
// ---------------------------------------------------------------------------
extern V instar_crypto_random_bytes(int n, V *args);
extern V instar_crypto_secure_eq(int n, V *args);
extern V instar_crypto_hex_encode(int n, V *args);
extern V instar_crypto_hex_decode(int n, V *args);
extern V instar_crypto_base64url_encode(int n, V *args);
extern V instar_crypto_base64url_decode(int n, V *args);
extern V instar_crypto_sha256(int n, V *args);
extern V instar_crypto_sha512(int n, V *args);
extern V instar_crypto_hmac_sha256(int n, V *args);
extern V instar_crypto_hkdf_sha256(int n, V *args);
extern V instar_crypto_aead_seal(int n, V *args);
extern V instar_crypto_aead_open(int n, V *args);
extern V instar_crypto_aes256_gcm_seal(int n, V *args);
extern V instar_crypto_aes256_gcm_open(int n, V *args);
extern V instar_crypto_x25519_public(int n, V *args);
extern V instar_crypto_x25519_shared(int n, V *args);
extern V instar_crypto_ed25519_from_seed(int n, V *args);
extern V instar_crypto_ed25519_sign(int n, V *args);
extern V instar_crypto_ed25519_verify(int n, V *args);

static V hex_must(const char *h) {
    V s = vs(h);
    V r = instar_crypto_hex_decode(1, &s);
    CHECK(is_tag(r, "Ok"));
    return at(r, 0);
}

static bool hex_eq(V bytes_v, const char *expected_hex) {
    V enc = instar_crypto_hex_encode(1, &bytes_v);
    return strcmp(str(enc), expected_hex) == 0;
}

static V main_test_aes256_gcm(V *env, V *args) {
    (void)env; (void)args;
    V key = hex_must("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
    V nonce = hex_must("cafebabefacedbaddecaf888");
    V aad = hex_must("feedfacedeadbeeffeedfacedeadbeefabaddad2");
    V plain = hex_must("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                  "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
    V expected = hex_must("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
                     "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662"
                     "76fc6ece0f4e1768cddf8853bb2d551b");
    V sealed = instar_crypto_aes256_gcm_seal(4, (V[]){key, nonce, aad, plain});
    CHECK(is_tag(sealed, "Ok") && equal(at(sealed, 0), expected));
    V opened = instar_crypto_aes256_gcm_open(4, (V[]){key, nonce, aad, expected});
    CHECK(is_tag(opened, "Ok") && equal(at(opened, 0), plain));
    uint8_t tampered[76];
    CHECK(v_bytes_len(expected) == sizeof(tampered));
    memcpy(tampered, v_bytes_ptr(expected), sizeof(tampered));
    tampered[0] ^= 1;
    CHECK(is_tag(instar_crypto_aes256_gcm_open(4, (V[]){key, nonce, aad, v_bytes(tampered, sizeof(tampered))}), "Err"));

    // The AEAD buffer also crosses the dirty-pool boundary on large payloads.
    uint8_t block[8192] = {0x42};
    plain = v_bytes(block, sizeof(block));
    nonce = hex_must("000102030405060708090a0b");
    sealed = instar_crypto_aes256_gcm_seal(4, (V[]){key, nonce, aad, plain});
    CHECK(is_tag(sealed, "Ok"));
    opened = instar_crypto_aes256_gcm_open(4, (V[]){key, nonce, aad, at(sealed, 0)});
    CHECK(is_tag(opened, "Ok") && equal(at(opened, 0), plain));
    return VUNIT;
}

static V main_test_crypto_rfcs(V *env, V *args) {
    (void)env; (void)args;

    // 1. SHA-256 RFC 6234 ("", "abc", and 16 KiB offloaded to dirty pool)
    V empty = v_bytes((const uint8_t *)"", 0);
    V abc = v_bytes((const uint8_t *)"abc", 3);
    CHECK(hex_eq(instar_crypto_sha256(1, &empty),
                 "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK(hex_eq(instar_crypto_sha256(1, &abc),
                 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    uint8_t *big = (uint8_t *)malloc(16384);
    memset(big, 'a', 16384);
    V big_v = v_bytes(big, 16384);
    free(big);
    V big_h = instar_crypto_sha256(1, &big_v);
    CHECK(v_bytes_len(big_h) == 32);

    // 2. SHA-512 FIPS 180-4 ("abc")
    CHECK(hex_eq(instar_crypto_sha512(1, &abc),
                 "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                 "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"));

    // 3. HMAC-SHA256 RFC 4231 Test Case 2
    V hk[2] = {v_bytes((const uint8_t *)"Jefe", 4),
               v_bytes((const uint8_t *)"what do ya want for nothing?", 28)};
    CHECK(hex_eq(instar_crypto_hmac_sha256(2, hk),
                 "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));

    // 4. HKDF-SHA256 RFC 5869 Test Case 1
    V hkdf_a[4] = {
        hex_must("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b"),
        hex_must("000102030405060708090a0b0c"),
        hex_must("f0f1f2f3f4f5f6f7f8f9"),
        vi(42),
    };
    V okm = instar_crypto_hkdf_sha256(4, hkdf_a);
    CHECK(is_tag(okm, "Ok"));
    CHECK(hex_eq(at(okm, 0),
                 "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
                 "34007208d5b887185865"));

    // Any long input goes to the pool, not only the main one, and the answer stays the same:
    // T(1) = HMAC(HMAC(salt, ikm), info | 1).
    enum { LONG = 8192 };
    uint8_t long_bytes[LONG + 1];
    memset(long_bytes, 'i', LONG);
    long_bytes[LONG] = 1;
    V long_v = v_bytes(long_bytes, LONG);
    int64_t ops = rt_stat_dirty_ops();
    V prk = instar_crypto_hmac_sha256(2, (V[]){long_v, abc});
    CHECK(rt_stat_dirty_ops() == ops + 1);
    V t1 = instar_crypto_hmac_sha256(2, (V[]){prk, v_bytes(long_bytes, LONG + 1)});
    CHECK(rt_stat_dirty_ops() == ops + 2);
    CHECK(equal(prk, instar_crypto_hmac_sha256(2, (V[]){instar_crypto_sha256(1, &long_v), abc})));
    ops = rt_stat_dirty_ops();
    okm = instar_crypto_hkdf_sha256(4, (V[]){abc, long_v, long_v, vi(32)});
    CHECK(rt_stat_dirty_ops() == ops + 1 && is_tag(okm, "Ok") && equal(at(okm, 0), t1));
    // The time that hkdf takes also grows with the length of its output.
    CHECK(is_tag(instar_crypto_hkdf_sha256(4, (V[]){abc, abc, abc, vi(8160)}), "Ok"));
    CHECK(rt_stat_dirty_ops() == ops + 2);
    uint8_t *too_long;
    V over = lm_bytes_sized(16U * 1024U * 1024U + 1, &too_long);
    memset(too_long, 0, 16U * 1024U * 1024U + 1);
    for (int i = 0; i < 3; i++) {
        V in[4] = {abc, abc, abc, vi(32)};
        in[i] = over;
        CHECK(is_tag(instar_crypto_hkdf_sha256(4, in), "Err"));
    }

    // 5. ChaCha20-Poly1305 RFC 8439 §2.8.2 official test vector
    const char *pt_s = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    V aead_in[4] = {
        hex_must("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f"),
        hex_must("070000004041424344454647"),
        hex_must("50515253c0c1c2c3c4c5c6c7"),
        v_bytes((const uint8_t *)pt_s, strlen(pt_s)),
    };
    V sealed = instar_crypto_aead_seal(4, aead_in);
    CHECK(is_tag(sealed, "Ok"));
    CHECK(hex_eq(at(sealed, 0),
                 "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
                 "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
                 "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
                 "3ff4def08e4b7a9de576d26586cec64b6116"
                 "1ae10b594f09e26a7e902ecbd0600691"));
    V open_in[4] = {aead_in[0], aead_in[1], aead_in[2], at(sealed, 0)};
    V opened = instar_crypto_aead_open(4, open_in);
    CHECK(is_tag(opened, "Ok") && equal(at(opened, 0), aead_in[3]));
    // Long associated data takes as long to read as long text
    ops = rt_stat_dirty_ops();
    V bound = instar_crypto_aead_seal(4, (V[]){aead_in[0], aead_in[1], long_v, abc});
    CHECK(is_tag(bound, "Ok") && rt_stat_dirty_ops() == ops + 1);
    opened = instar_crypto_aead_open(4, (V[]){aead_in[0], aead_in[1], long_v, at(bound, 0)});
    CHECK(is_tag(opened, "Ok") && equal(at(opened, 0), abc) && rt_stat_dirty_ops() == ops + 2);
    // Flip 1 bit of ciphertext tag -> MUST fail authentication
    uint8_t bad_ct[160];
    size_t clen = v_bytes_len(at(sealed, 0));
    memcpy(bad_ct, v_bytes_ptr(at(sealed, 0)), clen);
    bad_ct[clen - 1] ^= 0x01;
    open_in[3] = v_bytes(bad_ct, clen);
    CHECK(is_tag(instar_crypto_aead_open(4, open_in), "Err"));

    // 6. X25519 RFC 7748 §6.1 official Alice/Bob test vector + low-order key rejection
    V alice_sk = hex_must("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    V bob_sk   = hex_must("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    V alice_pk = instar_crypto_x25519_public(1, &alice_sk);
    V bob_pk   = instar_crypto_x25519_public(1, &bob_sk);
    CHECK(is_tag(alice_pk, "Ok") && hex_eq(at(alice_pk, 0),
                 "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"));
    CHECK(is_tag(bob_pk, "Ok") && hex_eq(at(bob_pk, 0),
                 "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"));
    V dh1_a[2] = {alice_sk, at(bob_pk, 0)};
    V dh2_a[2] = {bob_sk, at(alice_pk, 0)};
    V dh1 = instar_crypto_x25519_shared(2, dh1_a);
    V dh2 = instar_crypto_x25519_shared(2, dh2_a);
    CHECK(is_tag(dh1, "Ok") && is_tag(dh2, "Ok"));
    CHECK(hex_eq(at(dh1, 0), "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"));
    CHECK(equal(at(dh1, 0), at(dh2, 0)));
    uint8_t zero32[32] = {0};
    V low_order[2] = {alice_sk, v_bytes(zero32, 32)};
    CHECK(is_tag(instar_crypto_x25519_shared(2, low_order), "Err"));

    // 7. Ed25519 RFC 8032 §7.1 Tests 1, 2, 3 + non-canonical s >= L rejection
    V seed2 = hex_must("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb");
    V kp2 = instar_crypto_ed25519_from_seed(1, &seed2);
    CHECK(is_tag(kp2, "Ok"));
    const uint8_t *kp2_p = v_bytes_ptr(at(kp2, 0));
    V pk2 = v_bytes(kp2_p, 32);
    V sk2 = v_bytes(kp2_p + 32, 64);
    CHECK(hex_eq(pk2, "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c"));
    V msg2 = hex_must("72");
    V s2_a[2] = {sk2, msg2};
    V sig2 = instar_crypto_ed25519_sign(2, s2_a);
    CHECK(is_tag(sig2, "Ok"));
    CHECK(hex_eq(at(sig2, 0),
                 "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                 "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"));
    CHECK(equal(sig2, instar_crypto_ed25519_sign(2, (V[]){seed2, msg2})));
    V v2_a[3] = {pk2, msg2, at(sig2, 0)};
    CHECK(instar_crypto_ed25519_verify(3, v2_a).i == 1);
    CHECK(instar_crypto_ed25519_verify(3, (V[]){v_bytes(zero32, 32), msg2, at(sig2, 0)}).i == 0);
    // Reject non-canonical s >= L (all 0xFF in upper 32 bytes)
    uint8_t bad_sig[64];
    memcpy(bad_sig, v_bytes_ptr(at(sig2, 0)), 64);
    memset(bad_sig + 32, 0xFF, 32);
    v2_a[2] = v_bytes(bad_sig, 64);
    CHECK(instar_crypto_ed25519_verify(3, v2_a).i == 0);

    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 18: In-Process SQLite3 WAL, Parameterized Queries, Transactions,
//          Concurrent Dirty Reads, Readonly, Use-After-Close & External Driver
// ---------------------------------------------------------------------------
extern V instar_sql_open(int n, V *args);
extern V instar_sql_open_readonly(int n, V *args);
extern V instar_sql_close(int n, V *args);
extern V instar_sql_exec(int n, V *args);
extern V instar_sql_exec_batch(int n, V *args);
extern V instar_sql_query(int n, V *args);
extern V instar_sql_begin(int n, V *args);
extern V instar_sql_commit(int n, V *args);
extern V instar_sql_rollback(int n, V *args);
extern V instar_sql_last_insert_rowid(int n, V *args);

typedef struct InstarSqlDriver {
    const char *scheme;
    int (*open_fn)(const char *uri, bool readonly, void **handle_out, char *err, size_t err_cap);
    void (*close_fn)(void *handle);
    int (*exec_fn)(void *handle, const char *sql, const char *params_json, int64_t *changes_out,
                   char *err, size_t err_cap);
    int (*query_fn)(void *handle, const char *sql, const char *params_json, char **rows_json_out,
                    char *err, size_t err_cap);
} InstarSqlDriver;
extern bool instar_sql_register_driver(const InstarSqlDriver *drv);

static int dummy_drv_open(const char *uri, bool ro, void **out, char *err, size_t cap) {
    (void)uri; (void)ro; (void)err; (void)cap;
    *out = (void *)(uintptr_t)0x1234;
    return 0;
}
static void dummy_drv_close(void *h) { (void)h; }
static int dummy_drv_exec(void *h, const char *sql, const char *pj, int64_t *ch, char *err, size_t cap) {
    (void)h; (void)sql; (void)pj; (void)err; (void)cap;
    *ch = 7;
    return 0;
}
static int dummy_drv_query(void *h, const char *sql, const char *pj, char **out, char *err, size_t cap) {
    (void)h; (void)sql; (void)pj; (void)err; (void)cap;
    *out = strdup("[{\"driver\":\"ext\",\"n\":99}]");
    return 0;
}

static V main_test_sql_runtime(V *env, V *args) {
    (void)env; (void)args;

    char path[256];
    snprintf(path, sizeof(path), "/tmp/instar_rt_sql_test_%d.db", (int)getpid());
    unlink(path);
    char wal[272], shm[272];
    snprintf(wal, sizeof(wal), "%s-wal", path);
    snprintf(shm, sizeof(shm), "%s-shm", path);
    unlink(wal); unlink(shm);

    V p_arg = vs(path);
    V open_r = instar_sql_open(1, &p_arg);
    CHECK(is_tag(open_r, "Ok"));
    V db = at(open_r, 0);

    V ddl[2] = {db, vs("CREATE TABLE kv(id INTEGER PRIMARY KEY AUTOINCREMENT, k TEXT, v BLOB);")};
    CHECK(is_tag(instar_sql_exec_batch(2, ddl), "Ok"));

    V k_s = vs("alpha");
    V b_v = v_bytes((const uint8_t *)"\x01\x02\x03", 3);
    V ins_params = sequence(2, (V[]){tag("Text", 1, &k_s), b_v});
    V ins_a[3] = {db, vs("INSERT INTO kv(k, v) VALUES (?, ?)"), ins_params};
    V ins_r = instar_sql_exec(3, ins_a);
    CHECK(is_tag(ins_r, "Ok") && at(ins_r, 0).i == 1);
    V rid = instar_sql_last_insert_rowid(1, &db);
    CHECK(is_tag(rid, "Ok") && at(rid, 0).i == 1);

    // Transaction rollback
    CHECK(is_tag(instar_sql_begin(1, &db), "Ok"));
    CHECK(is_tag(instar_sql_exec(3, ins_a), "Ok"));
    CHECK(is_tag(instar_sql_rollback(1, &db), "Ok"));

    // Query returns exactly 1 row (BLOB base64-encoded as "AQID")
    V qa[3] = {db, vs("SELECT id, k, v FROM kv"), sequence(0, NULL)};
    V qr = instar_sql_query(3, qa);
    CHECK(is_tag(qr, "Ok") && size(at(qr, 0)) == 1);

    // Readonly handle allows SELECT, rejects INSERT
    V ro_r = instar_sql_open_readonly(1, &p_arg);
    CHECK(is_tag(ro_r, "Ok"));
    V ro_db = at(ro_r, 0);
    V ro_q[3] = {ro_db, vs("SELECT COUNT(*) AS c FROM kv"), sequence(0, NULL)};
    CHECK(is_tag(instar_sql_query(3, ro_q), "Ok"));
    V ro_w[3] = {ro_db, vs("INSERT INTO kv(k, v) VALUES ('x', 'y')"), sequence(0, NULL)};
    CHECK(is_tag(instar_sql_exec(3, ro_w), "Err"));
    CHECK(is_tag(instar_sql_close(1, &ro_db), "Ok"));

    // Close & verify use-after-close fails safely
    CHECK(is_tag(instar_sql_close(1, &db), "Ok"));
    CHECK(is_tag(instar_sql_query(3, qa), "Err"));
    unlink(path); unlink(wal); unlink(shm);

    // External C-ABI driver hook
    InstarSqlDriver ext = {"memext://", dummy_drv_open, dummy_drv_close, dummy_drv_exec, dummy_drv_query};
    CHECK(instar_sql_register_driver(&ext));
    V uri = vs("memext://demo");
    V er = instar_sql_open(1, &uri);
    CHECK(is_tag(er, "Ok"));
    V edb = at(er, 0);
    V eq[3] = {edb, vs("SELECT 1"), sequence(0, NULL)};
    V eqr = instar_sql_query(3, eq);
    CHECK(is_tag(eqr, "Ok") && size(at(eqr, 0)) == 1);
    CHECK(is_tag(instar_sql_close(1, &edb), "Ok"));
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 19: ETF v131, TCP Listener Close Wakeup, HTTP/1.1 & WebSocket Full-Duplex
// ---------------------------------------------------------------------------
extern V instar_etf_encode(int n, V *args);
extern V instar_etf_decode(int n, V *args);
extern V instar_etf_encode_phoenix(int n, V *args);
extern V instar_etf_decode_phoenix(int n, V *args);
extern V instar_etf_encode_phoenix_binary(int n, V *args);
extern V instar_net_listen(int n, V *args);
extern V instar_net_local_port(int n, V *args);
extern V instar_net_accept(int n, V *args);
extern V instar_net_connect(int n, V *args);
extern V instar_net_read(int n, V *args);
extern V instar_net_write(int n, V *args);
extern V instar_net_close(int n, V *args);
extern V instar_http_read_request(int n, V *args);
extern V instar_http_client_request(int n, V *args);

static V https_request(const char *host, const char *port_var, const char *path, int timeout) {
    const char *port = getenv(port_var);
    CHECK(port != NULL);
    char url[256];
    snprintf(url, sizeof(url), "https://%s:%s%s", host, port, path);
    V args[] = {vs("GET"), vs(url), B_Map_new(), vs(""), vi(timeout)};
    return instar_http_client_request(5, args);
}

static V main_test_https_client(V *env, V *args) {
    (void)env; (void)args;
    const char *trusted = "INSTAR_TEST_HTTPS_PORT";
    V res = https_request("localhost", trusted, "/", 5000);
    CHECK(is_tag(res, "Ok"));
    V fields = at(at(res, 0), 0);
    bool json_body = false;
    for (int i = 0; i < size(fields); i += 2) {
        if (strcmp(str(at(fields, i)), "body") == 0)
            json_body = strcmp(str(at(at(fields, i + 1), 0)), "{\"ok\":true}") == 0;
    }
    CHECK(json_body);
    res = https_request("127.0.0.1", trusted, "/", 5000);
    CHECK(is_tag(res, "Err") && strstr(str(at(res, 0)), "IP address mismatch"));
    res = https_request("127.0.0.1", "INSTAR_TEST_HTTPS_IP_PORT", "/", 5000);
    CHECK(is_tag(res, "Ok"));
    res = https_request("localhost", "INSTAR_TEST_HTTPS_IP_PORT", "/", 5000);
    CHECK(is_tag(res, "Err") && strstr(str(at(res, 0)), "hostname mismatch"));
    res = https_request("localhost", "INSTAR_TEST_HTTPS_UNTRUSTED_PORT", "/", 5000);
    CHECK(is_tag(res, "Err") && strstr(str(at(res, 0)), "certificate verification failed"));
    res = https_request("localhost", "INSTAR_TEST_HTTPS_STALL_PORT", "/", 250);
    CHECK(is_tag(res, "Err") && strcmp(str(at(res, 0)), "TLS handshake timeout") == 0);
    res = https_request("localhost", trusted, "/stall", 250);
    CHECK(is_tag(res, "Err") && strcmp(str(at(res, 0)), "timeout") == 0);
    return VUNIT;
}

extern V instar_ws_accept(int n, V *args);
extern V instar_ws_connect(int n, V *args);
extern V instar_ws_recv(int n, V *args);
extern V instar_ws_send_binary(int n, V *args);

static V accept_and_report_actor(V *env, V *args) {
    (void)env;
    V lst = args[0], reply_to = args[1];
    V aa[2] = {lst, vi(-1)};
    V r = instar_net_accept(2, aa);
    (void)rt_send(reply_to, is_tag(r, "Err") ? vs("woken_closed") : vs("accepted"));
    return VUNIT;
}

static V ws_echo_server_actor(V *env, V *args) {
    (void)env;
    V lst = args[0];
    V aa[2] = {lst, vi(5000)};
    V acc = instar_net_accept(2, aa);
    if (!is_tag(acc, "Ok") || !is_tag(at(acc, 0), "Some")) return VUNIT;
    V conn = at(at(acc, 0), 0);
    V ra[2] = {conn, vi(5000)};
    V req = instar_http_read_request(2, ra);
    if (!is_tag(req, "Ok") || !is_tag(at(req, 0), "Some")) { (void)instar_net_close(1, &conn); return VUNIT; }
    V jreq = at(at(req, 0), 0);
    // Extract sec-websocket-key from headers Object
    V hdrs = at(jreq, 0);
    V key = vs("");
    for (int i = 0; i < size(hdrs); i += 2) {
        if (strcmp(str(at(hdrs, i)), "headers") == 0) {
            V hmap = lm_map_pairs(at(at(hdrs, i + 1), 0));
            for (int j = 0; j < size(hmap); j += 2) {
                if (strcmp(str(at(hmap, j)), "sec-websocket-key") == 0) {
                    key = at(at(hmap, j + 1), 0);
                }
            }
        }
    }
    V wa[2] = {conn, key};
    (void)instar_ws_accept(2, wa);
    V fr = instar_ws_recv(2, ra);
    if (is_tag(fr, "Ok") && is_tag(at(fr, 0), "WsBinary")) {
        V sb[2] = {conn, at(at(fr, 0), 0)};
        (void)instar_ws_send_binary(2, sb);
    }
    (void)instar_net_close(1, &conn);
    return VUNIT;
}

static V main_test_etf_limits(V *env, V *args) {
    (void)env; (void)args;
    // ETF v131 + BINARY_EXT + 4-byte length take six bytes.
    enum { LIMIT = 16 * 1024 * 1024, TEXT_LEN = LIMIT - 6 };
    V roots[4] = {0};
    LmFrame frame = {lm_top, roots, 4};
    lm_top = &frame;
    char *text = NULL;
    roots[0] = lm_text_sized(TEXT_LEN, &text);
    memset(text, 'a', TEXT_LEN);
    roots[1] = tag("Text", 1, roots);
    V encoded = instar_etf_encode(1, &roots[1]);
    CHECK(is_tag(encoded, "Ok"));
    roots[2] = at(encoded, 0);
    CHECK(v_bytes_len(roots[2]) == LIMIT);
    V decoded = instar_etf_decode(1, &roots[2]);
    CHECK(is_tag(decoded, "Ok") && equal(at(decoded, 0), roots[1]));

    V map = lm_map_from(sequence(2, (V[]){vs("data"), roots[1]}));
    roots[3] = tag("Object", 1, &map);
    V phoenix[] = {VUNIT, VUNIT, vs("t"), vs("e"), roots[3]};
    CHECK(is_tag(instar_etf_encode_phoenix(5, phoenix), "Err"));
    roots[0] = literal(text, 5 * 1024 * 1024);
    roots[1] = tag("Text", 1, roots);
    map = lm_map_from(sequence(2, (V[]){vs("data"), roots[1]}));
    roots[3] = tag("Object", 1, &map);
    phoenix[4] = roots[3];
    encoded = instar_etf_encode_phoenix(5, phoenix);
    CHECK(is_tag(encoded, "Ok"));
    roots[2] = at(encoded, 0);
    CHECK(v_bytes_len(roots[2]) > 4 * 1024 * 1024);
    decoded = instar_etf_decode_phoenix(1, &roots[2]);
    CHECK(is_tag(decoded, "Ok") && equal(lm_json_member(at(decoded, 0), "payload"), roots[3]));

    roots[0] = literal(NULL, TEXT_LEN + 1);
    roots[1] = tag("Text", 1, roots);
    CHECK(is_tag(instar_etf_encode(1, &roots[1]), "Err"));
    roots[2] = v_bytes(NULL, LIMIT + 1);
    V oversize = instar_etf_decode(1, &roots[2]);
    CHECK(is_tag(oversize, "Err") && !strcmp(str(at(oversize, 0)), "ETF payload empty or exceeds 16 MiB"));
    oversize = instar_etf_decode_phoenix(1, &roots[2]);
    CHECK(is_tag(oversize, "Err") && !strcmp(str(at(oversize, 0)), "Phoenix ETF payload empty or exceeds 16 MiB"));
    phoenix[4] = roots[2];
    CHECK(is_tag(instar_etf_encode_phoenix_binary(5, phoenix), "Err"));
    return lm_return(&frame, VUNIT);
}

static V main_test_net_and_etf(V *env, V *args) {
    (void)env; (void)args;

    // 1. ETF v131 roundtrip with 64-bit int, negative int, float 1.0, bool, null, UTF-8, array/map
    V j = lm_json_decode(vs("{\"big\":9007199254740993,\"neg\":-5000000000,\"f\":1.0,\"ok\":true,\"n\":null,\"xs\":[1,2]}"));
    CHECK(is_tag(j, "Ok"));
    V jv = at(j, 0);
    V enc = instar_etf_encode(1, &jv);
    CHECK(is_tag(enc, "Ok"));
    V dec = instar_etf_decode(1, (V[]){at(enc, 0)});
    CHECK(is_tag(dec, "Ok") && equal(at(dec, 0), jv));

    // Reject trailing bytes after ETF term
    size_t elen = v_bytes_len(at(enc, 0));
    uint8_t *bad = (uint8_t *)malloc(elen + 1);
    memcpy(bad, v_bytes_ptr(at(enc, 0)), elen);
    bad[elen] = 0xAA;
    V bad_b = v_bytes(bad, elen + 1);
    free(bad);
    CHECK(is_tag(instar_etf_decode(1, &bad_b), "Err"));

    // 2. Listener close immediately wakes blocked net_accept (0 ms teardown)
    V la[2] = {vs("127.0.0.1"), vi(0)};
    V lr = instar_net_listen(2, la);
    CHECK(is_tag(lr, "Ok"));
    V lst = at(lr, 0);
    V aa_args[2] = {lst, rt_self()};
    (void)rt_spawn(false, accept_and_report_actor, 2, aa_args);
    rt_sleep(10); // let worker enter poll()
    CHECK(is_tag(instar_net_close(1, &lst), "Ok"));
    int sel = -1;
    V woken = rt_receive(2000, NULL, NULL, &sel);
    CHECK(sel == 0 && strcmp(str(woken), "woken_closed") == 0);

    // 3. RFC 6455 WebSocket binary ETF echo roundtrip (client masks, server unmasks)
    V lr2 = instar_net_listen(2, la);
    CHECK(is_tag(lr2, "Ok"));
    V lst2 = at(lr2, 0);
    V port_r = instar_net_local_port(1, &lst2);
    CHECK(is_tag(port_r, "Ok") && at(port_r, 0).i > 0);
    (void)rt_spawn(false, ws_echo_server_actor, 1, &lst2);

    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/api/socket/websocket", (long long)at(port_r, 0).i);
    V empty_map = B_Map_new();
    V ca[3] = {vs(url), empty_map, vi(5000)};
    V cr = instar_ws_connect(3, ca);
    CHECK(is_tag(cr, "Ok"));
    V ws_c = at(cr, 0);

    enum { LIMIT = 16 * 1024 * 1024 };
    V sb[2] = {ws_c, VUNIT};
    LmFrame frame = {lm_top, sb, 2};
    lm_top = &frame;
    sb[1] = v_bytes(NULL, LIMIT + 1);
    V refused = instar_ws_send_binary(2, sb);
    CHECK(is_tag(refused, "Err") && !strcmp(str(at(refused, 0)), "WebSocket frame exceeds 16 MiB"));

    uint8_t *payload = NULL;
    sb[1] = lm_bytes_sized(LIMIT, &payload);
    payload[0] = 0xff;
    payload[LIMIT - 1] = 0xaa;
    CHECK(is_tag(instar_ws_send_binary(2, sb), "Ok"));

    V rv_a[2] = {ws_c, vi(5000)};
    V echoed = instar_ws_recv(2, rv_a);
    CHECK(is_tag(echoed, "Ok") && is_tag(at(echoed, 0), "WsBinary"));
    CHECK(equal(at(at(echoed, 0), 0), sb[1]));
    lm_top = frame.prev;

    (void)instar_net_close(1, &ws_c);
    (void)instar_net_close(1, &lst2);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 20: Generic Monitored Async Tasks (Fast, Slow, Crash Isolation, Timeout)
// ---------------------------------------------------------------------------
extern V instar_task_cores(int n, V *args);
extern V instar_task_async(int n, V *args);
extern V instar_task_await(int n, V *args);

static V task_fast_fn(V *env, V *args) { (void)env; (void)args; return vi(123); }
static V task_panic_fn(V *env, V *args) { (void)env; (void)args; rt_panic("kaboom"); }
static V task_slow_fn(V *env, V *args) { (void)env; (void)args; rt_sleep(5000); return vi(9); }

static V main_test_tasks(V *env, V *args) {
    (void)env; (void)args;
    CHECK(instar_task_cores(0, NULL).i >= 1);

    V f1 = closure(task_fast_fn, 0, NULL, 0);
    V h1 = instar_task_async(1, &f1);
    rt_sleep(10); // worker finishes BEFORE await (tests control-lane Down(Normal) vs user_q TaskDone ordering!)
    V a1[2] = {h1, vd(5000)};
    V r1 = instar_task_await(2, a1);
    CHECK(is_tag(r1, "Ok") && at(r1, 0).i == 123);

    V f2 = closure(task_panic_fn, 0, NULL, 0);
    V h2 = instar_task_async(1, &f2);
    V a2[2] = {h2, vd(5000)};
    V r2 = instar_task_await(2, a2);
    CHECK(is_tag(r2, "Err") && strstr(str(at(r2, 0)), "kaboom") != NULL);

    V f3 = closure(task_slow_fn, 0, NULL, 0);
    V h3 = instar_task_async(1, &f3);
    V a3[2] = {h3, vd(25)};
    V r3 = instar_task_await(2, a3);
    CHECK(is_tag(r3, "Err") && strcmp(str(at(r3, 0)), "task timeout") == 0);

    return VUNIT;
}

static V timed_echo_actor(V *env, V *args) {
    (void)env;
    rt_send(args[0], tag("Ready", 0, NULL));
    int sel = -1;
    V request = rt_receive(args[1].i, NULL, NULL, &sel);
    CHECK(sel == 0);
    rt_reply(at(request, 0), vi(17));
    return VUNIT;
}

static V main_test_timer_cancel_and_pid_reuse(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    V actor_args[] = {rt_self(), vi(10)};
    V old = rt_spawn(false, timed_echo_actor, 2, actor_args);
    V ready = rt_receive(100, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(ready, "Ready"));
    rt_monitor(old, closure(down_tagger_fn, 0, NULL, 1));
    rt_kill(old);
    V down = rt_receive(100, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(down, "Down"));

    actor_args[1] = vi(50);
    V replacement = rt_spawn(false, timed_echo_actor, 2, actor_args);
    ready = rt_receive(100, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(ready, "Ready"));
    rt_vclock_advance(10);

    V slot = VUNIT;
    V request = tag("Echo", 1, &slot);
    V absent = tag("NoProc", 0, NULL);
    V answer = vi(17);
    CHECK(equal(rt_call(old, request, 100), tag("Err", 1, &absent)));
    CHECK(equal(rt_call(replacement, request, 100), tag("Ok", 1, &answer)));
    return VUNIT;
}

static V ephemeral_child_actor(V *env, V *args) {
    (void)env;
    rt_send(args[0], vi(1));
    rt_stop();
}

static V main_test_child_exit_zero_root_leak_and_table_gc(V *env, V *args) {
    (void)env; (void)args;
    V self = rt_self();
    int64_t root_before = lm_heap_live_bytes(lm_root_heap());
    for (int i = 0; i < 1000; i++) {
        (void)rt_spawn(false, ephemeral_child_actor, 1, &self);
        int sel = -1;
        V ack = rt_receive(1000, NULL, NULL, &sel);
        CHECK(sel == 0 && ack.i == 1);
    }
    int64_t root_after = lm_heap_live_bytes(lm_root_heap());
    CHECK(root_after == root_before);

    // 16,384 overwrites of a 1 KiB string in a 1-entry table (~16.8 MiB churned)
    const char *tkeys[3] = { "kind", "heir", "max_entries" };
    V tvals[3] = { tag("Hash", 0, NULL), tag("None", 0, NULL), tag("None", 0, NULL) };
    V tbl = rt_table_new(v_record(3, tkeys, tvals));
    char buf[1025];
    memset(buf, 'a', 1024);
    buf[1024] = '\0';
    V k = vs("only_key");
    LmFrame f = { lm_top, NULL, 0 };
    V roots[2] = { tbl, k };
    f.slots = roots;
    f.count = 2;
    lm_top = &f;
    for (int i = 0; i < 16384; i++) {
        buf[0] = (char)('a' + (i % 26));
        V val = literal(buf, 1024);
        (void)rt_table_put(roots[0], roots[1], val);
        if ((i & 255) == 0)
            lm_poll();
    }
    V got = rt_table_get(roots[0], roots[1]);
    CHECK(is_tag(got, "Some") && size(at(got, 0)) == 1024);
    lm_top = f.prev;
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 23: Sliced Cross-Actor Copy Fairness, Mid-Copy Target GC & Abort Safety
// ---------------------------------------------------------------------------
static int g_copy_fair_ticks = 0;
static int g_copy_recv_mid_gcs = 0;

static V copy_fair_ticker_actor(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        g_copy_fair_ticks++;
        rt_yield_slow();
    }
    return VUNIT;
}

// Spins running full lm_collect() on its own heap across mid-copy yields until a
// message lands in user_q, forcing promotion + write-barrier stress on in-flight copies!
static V copy_gc_receiver_actor(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V msg = rt_receive(0, NULL, NULL, &sel);
        if (sel < 0) {
            lm_collect();
            g_copy_recv_mid_gcs++;
            rt_yield_slow();
            continue;
        }
        if (is_tag(msg, "CheckStrings")) {
            V xs = at(msg, 0);
            LmFrame f = { lm_top, &xs, 1 };
            lm_top = &f;
            lm_collect();
            CHECK(size(xs) == 40000);
            CHECK(strcmp(str(at(xs, 0)), "item-0") == 0);
            CHECK(strcmp(str(at(xs, 20000)), "item-20000") == 0);
            CHECK(strcmp(str(at(xs, 39999)), "item-39999") == 0);
            lm_top = f.prev;
        } else if (is_tag(msg, "EchoCall")) {
            V xs = at(msg, 0);
            V tok = at(msg, 1);
            rt_reply(tok, xs);
        } else if (is_tag(msg, "PingDone")) {
            rt_reply(at(msg, 0), vi(size(msg)));
            rt_stop();
        }
    }
}

static V copy_exit_first_slice_actor(V *env, V *args) {
    (void)env; (void)args;
    rt_stop();
}

static V copy_doomed_sender_actor(V *env, V *args) {
    (void)env;
    V target = args[0];
    V *items = (V *)malloc(40000 * sizeof(V));
    for (int i = 0; i < 40000; i++)
        items[i] = vi(i);
    V list = v_list(40000, items);
    free(items);
    LmFrame f = { lm_top, &list, 1 };
    lm_top = &f;
    V wrapped = tag("NeverArrives", 1, &list);
    (void)rt_send(target, wrapped);
    lm_top = f.prev;
    return VUNIT;
}

static V copy_killer_actor(V *env, V *args) {
    (void)env;
    rt_kill(args[0]);
    rt_stop();
}

static V main_test_sliced_copy_fairness_gc_and_abort(V *env, V *args) {
    (void)env; (void)args;
    g_copy_fair_ticks = 0;
    g_copy_recv_mid_gcs = 0;

    V recv_pid = rt_spawn(false, copy_gc_receiver_actor, 0, NULL);
    V tick_pid = rt_spawn(false, copy_fair_ticker_actor, 0, NULL);

    // Build 40,000 distinct heap strings (40,001 copy steps = 625 reductions -> >= 3 slices at 200 red/slice)
    V *items = (V *)malloc(40000 * sizeof(V));
    V list = VUNIT;
    V roots[2] = { recv_pid, VUNIT };
    LmFrame f = { lm_top, roots, 2 };
    lm_top = &f;
    char buf[32];
    for (int i = 0; i < 40000; i++) {
        snprintf(buf, sizeof(buf), "item-%d", i);
        items[i] = vs(buf);
    }
    roots[1] = v_list(40000, items);
    free(items);
    list = roots[1];

    // 0. Non-yielding lm_copy_to_heap (spawn arg > 64 elements) must copy in one pass
    V sp_check = rt_spawn(false, copy_exit_first_slice_actor, 1, &roots[1]);
    while (rt_is_alive(sp_check).i)
        rt_yield_slow();

    // 1. rt_send must yield mid-copy while receiver runs full GCs across partial destination graph
    int t0 = g_copy_fair_ticks;
    int g0 = g_copy_recv_mid_gcs;
    V send_msg = tag("CheckStrings", 1, &roots[1]);
    V sres = rt_send(recv_pid, send_msg);
    CHECK(is_tag(sres, "Ok"));
    CHECK(g_copy_fair_ticks >= t0 + 3);
    CHECK(g_copy_recv_mid_gcs >= g0 + 3);

    // 2. rt_call + rt_reply must yield mid-copy in both directions and preserve all 40,000 strings
    int t1 = g_copy_fair_ticks;
    V call_fields[2] = { roots[1], VUNIT };
    V call_req = tag("EchoCall", 2, call_fields);
    V cres = rt_call(recv_pid, call_req, 5000);
    CHECK(is_tag(cres, "Ok"));
    CHECK(g_copy_fair_ticks >= t1 + 6);
    V echoed = at(cres, 0);
    CHECK(size(echoed) == 40000);
    CHECK(strcmp(str(at(echoed, 0)), "item-0") == 0);
    CHECK(strcmp(str(at(echoed, 39999)), "item-39999") == 0);

    // 3. Target exiting during mid-copy yield must abort cleanly without touching reaped heap
    V dying1 = rt_spawn(false, copy_exit_first_slice_actor, 0, NULL);
    V dead_send = rt_send(dying1, tag("CheckStrings", 1, &roots[1]));
    CHECK(is_tag(dead_send, "Err") && is_tag(at(dead_send, 0), "Dead"));

    V dying2 = rt_spawn(false, copy_exit_first_slice_actor, 0, NULL);
    V dead_call = rt_call(dying2, tag("EchoCall", 2, call_fields), 5000);
    CHECK(is_tag(dead_call, "Err") && is_tag(at(dead_call, 0), "Exited") &&
          is_tag(at(at(dead_call, 0), 0), "Normal"));

    // 4. Sender killed during mid-copy yield must detach RtIncomingCopy cleanly
    V doomed = rt_spawn(false, copy_doomed_sender_actor, 1, &recv_pid);
    rt_yield_slow(); // let doomed start rt_send and yield mid-copy
    (void)rt_spawn(false, copy_killer_actor, 1, &doomed);
    while (rt_is_alive(doomed).i)
        rt_yield_slow();

    // Receiver must still run GC & respond without any NeverArrives message or dangling root
    V slot = VUNIT;
    V done = rt_call(recv_pid, tag("PingDone", 1, &slot), 5000);
    CHECK(is_tag(done, "Ok"));

    rt_kill(tick_pid);
    lm_top = f.prev;
    (void)list;
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 24: Global In-Flight Sliced-Copy Cap, DFS Work Depth & Waiter Aborts
// ---------------------------------------------------------------------------
static int g_wait_target_dead_err = 0;
static int g_wait_call_timeout_err = 0;

static V build_nested_pairs_list(int n, V shared_pair) {
    V *outer = (V *)malloc((size_t)n * sizeof(V));
    V roots[2] = { shared_pair, VUNIT };
    LmFrame f = { lm_top, roots, 2 };
    lm_top = &f;
    for (int i = 0; i < n; i++) {
        if ((i == 0 || i == n - 1) && roots[0].kind == V_LIST) {
            outer[i] = roots[0];
        } else {
            V pair[2] = { vi(i), vi(i + 1) };
            outer[i] = v_list(2, pair);
        }
    }
    V res = v_list(n, outer);
    free(outer);
    lm_top = f.prev;
    return res;
}

static V cap_sink_actor(V *env, V *args) {
    (void)env; (void)args;
    int64_t total = 0;
    int64_t shared_hits = 0;
    for (;;) {
        int sel = -1;
        V msg = rt_receive(30000, NULL, NULL, &sel);
        if (sel < 0)
            rt_stop();
        if (is_tag(msg, "Load")) {
            V xs = at(msg, 0);
            int n = size(xs);
            if (n >= 2 && at(xs, 0).ptr && at(xs, 0).ptr == at(xs, n - 1).ptr)
                shared_hits++;
            total += n;
        } else if (is_tag(msg, "MixedLoad")) {
            V flat = at(msg, 0);
            V rows = at(msg, 1);
            int fn = size(flat);
            int rn = size(rows);
            CHECK(fn == 20000 && at(flat, 19999).i == 20004);
            CHECK(rn == 16000 && at(rows, 0).ptr == at(rows, 15999).ptr &&
                  at(at(rows, 15999), 1).i == 88 && at(at(rows, 15998), 1).i == 15999);
            total += fn + rn;
        } else if (is_tag(msg, "BigCall")) {
            V xs = at(msg, 0);
            total += size(xs);
            rt_reply(at(msg, 1), vi(total));
        } else if (is_tag(msg, "EchoVal")) {
            rt_reply(at(msg, 1), at(msg, 0));
        } else if (is_tag(msg, "EchoValStraddle")) {
            instar_red = 1;
            rt_reply(at(msg, 1), at(msg, 0));
        } else if (is_tag(msg, "EchoValStraddle10")) {
            instar_red = 10;
            rt_reply(at(msg, 1), at(msg, 0));
        } else if (is_tag(msg, "ForceGC")) {
            V rtok = at(msg, 0);
            lm_collect();
            rt_reply(rtok, vi(lm_heap_live_bytes(lm_get_heap())));
        } else if (is_tag(msg, "FastTotal")) {
            V pair[2] = { vi(total), vi(shared_hits) };
            rt_reply(at(msg, 0), v_list(2, pair));
        } else if (is_tag(msg, "StopSink")) {
            rt_reply(at(msg, 0), vi(total));
            rt_stop();
        }
    }
}

static V cap_big_sender_actor(V *env, V *args) {
    (void)env;
    V target = args[0];
    int n = (int)args[1].i;
    V roots[2] = { target, VUNIT };
    LmFrame f = { lm_top, roots, 2 };
    lm_top = &f;
    V sp[2] = { vi(99), vi(100) };
    roots[1] = v_list(2, sp);
    roots[1] = build_nested_pairs_list(n, roots[1]);
    // Pause once after building so all concurrent senders enter rt_send together
    rt_yield_slow();
    V msg = tag("Load", 1, &roots[1]);
    V res = rt_send(roots[0], msg);
    CHECK(is_tag(res, "Ok"));
    lm_top = f.prev;
    rt_stop();
}

static V cap_parked_target_actor(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    (void)rt_receive(60000, NULL, NULL, &sel);
    rt_stop();
}

static V cap_hold_permit_actor(V *env, V *args) {
    (void)env;
    V parent = args[0];
    InstarProc *self = rt_sched->current;
    bool exiting = false;
    CHECK(rt_copy_slot_acquire(self, (uint64_t)parent.i, NULL, VUNIT, &exiting));
    CHECK(is_tag(rt_send(parent, vi(1)), "Ok"));
    CHECK(rt_receive(5000, NULL, NULL, NULL).i == 1);
    rt_copy_slot_release(self);
    return VUNIT;
}

static V copy_boundary_permit_holder(V *env, V *args) {
    (void)env; (void)args;
    InstarProc *self = rt_sched->current;
    CHECK(rt_copy_slot_try_acquire(self));
    CHECK(rt_receive(5000, NULL, NULL, NULL).i == 1);
    rt_copy_slot_release(self);
    return VUNIT;
}

static V copy_boundary_echo_actor(V *env, V *args) {
    (void)env; (void)args;
    V payload = rt_receive(1000, NULL, NULL, NULL);
    LmFrame frame = { lm_top, &payload, 1 };
    lm_top = &frame;
    CHECK(is_tag(payload, "Boundary"));
    V request = rt_receive(1000, NULL, NULL, NULL);
    CHECK(is_tag(request, "Echo"));
    instar_red = rt_sched->cfg.reductions_per_slice;
    rt_reply(at(request, 0), payload);
    CHECK(instar_red == 0);
    lm_top = frame.prev;
    return VUNIT;
}

static V main_test_copy_finishes_at_slice_boundary(V *env, V *args) {
    (void)env; (void)args;
    V holders[2] = {
        rt_spawn(false, copy_boundary_permit_holder, 0, NULL),
        rt_spawn(false, copy_boundary_permit_holder, 0, NULL),
    };
    rt_yield_slow();
    int inflight = 0, waiting = 0;
    rt_copy_stats(&inflight, NULL, &waiting);
    CHECK(inflight == 2 && waiting == 0);

    V echo = rt_spawn(false, copy_boundary_echo_actor, 0, NULL);
    // The tag and list take two steps. Each pair adds three, for 200 batches of 64.
    const int pair_count = 4266;
    V rows = build_nested_pairs_list(pair_count, VUNIT);
    V payload = tag("Boundary", 1, &rows);
    instar_red = rt_sched->cfg.reductions_per_slice;
    CHECK(is_tag(rt_send(echo, payload), "Ok"));
    CHECK(instar_red == 0);

    V slot = VUNIT;
    V reply = rt_call(echo, tag("Echo", 1, &slot), 1000);
    CHECK(is_tag(reply, "Ok"));
    V returned_rows = at(at(reply, 0), 0);
    CHECK(size(returned_rows) == pair_count);
    CHECK(at(at(returned_rows, pair_count - 1), 1).i == pair_count);
    rt_copy_stats(&inflight, NULL, &waiting);
    CHECK(inflight == 2 && waiting == 0);
    CHECK(is_tag(rt_send(holders[0], vi(1)), "Ok"));
    CHECK(is_tag(rt_send(holders[1], vi(1)), "Ok"));
    return VUNIT;
}

static V cap_wait_target_dies_actor(V *env, V *args) {
    (void)env;
    V target = args[0];
    V payload = args[1];
    V roots[2] = { target, payload };
    LmFrame f = { lm_top, roots, 2 };
    lm_top = &f;
    V msg = tag("Load", 1, &roots[1]);
    V res = rt_send(roots[0], msg);
    if (is_tag(res, "Err") && is_tag(at(res, 0), "Dead"))
        g_wait_target_dead_err++;
    lm_top = f.prev;
    rt_stop();
}

static V cap_wait_mixed_actor(V *env, V *args) {
    (void)env;
    V target = args[0];
    V flat = args[1];
    V rows = args[2];
    V roots[3] = { target, flat, rows };
    LmFrame f = { lm_top, roots, 3 };
    lm_top = &f;
    V mfields[2] = { roots[1], roots[2] };
    V msg = tag("MixedLoad", 2, mfields);
    (void)rt_send(roots[0], msg);
    lm_top = f.prev;
    rt_stop();
}

static V cap_wait_call_timeout_actor(V *env, V *args) {
    (void)env;
    V target = args[0];
    V payload = args[1];
    V roots[2] = { target, payload };
    LmFrame f = { lm_top, roots, 2 };
    lm_top = &f;
    V fields[2] = { roots[1], VUNIT };
    V req = tag("BigCall", 2, fields);
    V res = rt_call(roots[0], req, 10);
    if (is_tag(res, "Err") && is_tag(at(res, 0), "Timeout"))
        g_wait_call_timeout_err++;
    lm_top = f.prev;
    rt_stop();
}

static V main_test_sliced_copy_cap_dfs_and_wait_aborts(V *env, V *args) {
    (void)env; (void)args;
    g_wait_target_dead_err = 0;
    g_wait_call_timeout_err = 0;

    V sink_a = rt_spawn(false, cap_sink_actor, 0, NULL);
    V sink_b = rt_spawn(false, cap_sink_actor, 0, NULL);
    V echo_sink = rt_spawn(false, cap_sink_actor, 0, NULL);
    V roots[11] = {
        sink_a, sink_b, VUNIT, VUNIT, VUNIT,
        VUNIT, echo_sink, VUNIT, VUNIT, VUNIT, VUNIT
    };
    LmFrame f = { lm_top, roots, 11 };
    lm_top = &f;

    // 1. DFS work-stack bound + DAG sharing preservation + >16 depth spill
    V sp[2] = { vi(77), vi(88) };
    roots[2] = v_list(2, sp);
    roots[3] = build_nested_pairs_list(10000, roots[2]);
    V load_msg = tag("Load", 1, &roots[3]);
    CHECK(is_tag(rt_send(sink_a, load_msg), "Ok"));
    // Load(1) -> outer List(10000) -> inner List(2): non-tail container depth is 2 (never 10000!)
    CHECK(lm_copy_last_peak_work() <= 3);

    V slot = VUNIT;
    V st_res = rt_call(sink_a, tag("FastTotal", 1, &slot), 5000);
    CHECK(is_tag(st_res, "Ok"));
    CHECK(at(at(st_res, 0), 0).i == 10000);
    CHECK(at(at(st_res, 0), 1).i == 1); // shared_pair pointer identity preserved!

    // Tail-linked chain of depth 4,000: tail-slot compaction keeps peak work == 2 (not 4,000!)
    roots[4] = tag("Nil", 0, NULL);
    for (int i = 0; i < 4000; i++) {
        V cfields[2] = { vi(i), roots[4] };
        roots[4] = tag("Cons", 2, cfields);
    }
    V echo_fields[2] = { roots[4], VUNIT };
    V tail_res = rt_call(sink_a, tag("EchoVal", 2, echo_fields), 5000);
    CHECK(is_tag(tail_res, "Ok"));
    CHECK(lm_copy_last_peak_work() == 2);

    // Non-tail left-leaning tree of depth 48 (> LM_COPY_WORK_INLINE = 16): exercises heap spill & free
    roots[5] = tag("Leaf", 0, NULL);
    for (int d = 0; d < 48; d++) {
        V rleaf[2] = { vi(d), vi(d + 1) };
        V bfields[2] = { roots[5], v_list(2, rleaf) };
        roots[5] = tag("Branch", 2, bfields);
    }
    V deep_fields[2] = { roots[5], VUNIT };
    V deep_res = rt_call(sink_a, tag("EchoVal", 2, deep_fields), 5000);
    CHECK(is_tag(deep_res, "Ok"));
    CHECK(lm_copy_last_peak_work() >= 48 && lm_copy_last_peak_work() <= 50);

    // Prebuild medium (>16 steps), heap-spilled short (>16 containers, <1 slice),
    // and multi-slice inline (20,000 flat Ints, >12,800 steps/slice, 0 B heap CopyCtx) payloads
    V med_arr[100];
    for (int i = 0; i < 100; i++) med_arr[i] = vi(i * 3);
    roots[7] = v_list(100, med_arr);
    roots[8] = build_nested_pairs_list(40, roots[2]);
    V *flat_arr = (V *)malloc(20000 * sizeof(V));
    for (int i = 0; i < 20000; i++) flat_arr[i] = vi(i + 5);
    roots[9] = v_list(20000, flat_arr);
    V flat_2k = v_list(2000, flat_arr);
    free(flat_arr);
    V ms_pair[2] = { flat_2k, roots[8] };
    roots[10] = tag("MixedShort", 2, ms_pair);

    // 2. Global cap = 2 across 8 concurrent big senders targeting 2 distinct receivers
    V senders[8];
    for (int i = 0; i < 8; i++) {
        V sargs[2] = { (i % 2 == 0) ? sink_a : sink_b, vi(32000) };
        senders[i] = rt_spawn(false, cap_big_sender_actor, 2, sargs);
    }

    int max_waiting = 0;
    int saw_copy_waiting_status = 0;
    int medium_calls_while_saturated = 0;
    int inline_sliced_while_saturated = 0;
    for (;;) {
        bool any_alive = false;
        for (int i = 0; i < 8; i++) {
            if (rt_is_alive(senders[i]).i) {
                any_alive = true;
                V info = rt_sys_info(senders[i]);
                if (is_tag(info, "Some") &&
                    strcmp(str(field(at(info, 0), "status")), "copy_waiting") == 0) {
                    saw_copy_waiting_status++;
                }
            }
        }
        int inflight = 0, peak = 0, waiting = 0;
        rt_copy_stats(&inflight, &peak, &waiting);
        CHECK(inflight >= 0 && inflight <= 2);
        if (waiting > max_waiting)
            max_waiting = waiting;
        if (inflight == 2 && waiting >= 5 && medium_calls_while_saturated == 0) {
            // 100-Int call+reply (>16 steps) and 40-container call+reply (spills htab, <1 slice)
            // must both return immediately without waiting for the queued big copies to drain!
            V mfields[2] = { roots[7], VUNIT };
            V mres = rt_call(roots[6], tag("EchoVal", 2, mfields), 5000);
            CHECK(is_tag(mres, "Ok") && size(at(mres, 0)) == 100 && at(at(mres, 0), 99).i == 297);

            V rfields[2] = { roots[8], VUNIT };
            V rres = rt_call(roots[6], tag("EchoVal", 2, rfields), 5000);
            CHECK(is_tag(rres, "Ok") && size(at(rres, 0)) == 40);

            // Budget-straddle check on BOTH send and reply: force instar_red = 1 so the 40-row
            // copy (~122 steps, spills htab) hits instar_red == 0 before charging a full slice.
            // Both directions must finish in place without queuing behind the parked 18k senders!
            V sfields[2] = { roots[8], VUNIT };
            V smsg = tag("EchoValStraddle", 2, sfields);
            instar_red = 1;
            V sres = rt_call(roots[6], smsg, 5000);
            CHECK(is_tag(sres, "Ok") && size(at(sres, 0)) == 40);

            // Flat-prefix straddle check on send-only and reply-only: MixedShort(2k flat Ints, 40 rows)
            // is ~33 reductions (<< 200-reduction slice), and instar_red = 10 expires inside the 2k flat
            // prefix (before CopyCtx spills on the 17th container). Neither direction may switch early
            // and park at spill_edge!
            V ms1_fields[2] = { roots[10], VUNIT };
            V ms1_msg = tag("EchoVal", 2, ms1_fields);
            instar_red = 10;
            V ms1_res = rt_call(roots[6], ms1_msg, 5000);
            CHECK(is_tag(ms1_res, "Ok") && size(at(at(ms1_res, 0), 0)) == 2000 &&
                  size(at(at(ms1_res, 0), 1)) == 40);
            int w_after_ms1 = 0;
            rt_copy_stats(&inflight, &peak, &w_after_ms1);
            CHECK(w_after_ms1 >= 3);

            V ms2_fields[2] = { roots[10], VUNIT };
            V ms2_msg = tag("EchoValStraddle10", 2, ms2_fields);
            V ms2_res = rt_call(roots[6], ms2_msg, 5000);
            CHECK(is_tag(ms2_res, "Ok") && size(at(at(ms2_res, 0), 0)) == 2000 &&
                  size(at(at(ms2_res, 0), 1)) == 40);

            int w_after = 0;
            rt_copy_stats(&inflight, &peak, &w_after);
            CHECK(w_after >= 3);
            CHECK(peak == 2);
            medium_calls_while_saturated = 1;
        }
        if (inflight == 2 && waiting >= 3 && medium_calls_while_saturated == 1 &&
            inline_sliced_while_saturated == 0) {
            // 20,000-Int flat List switches mid-copy on send & reply (>12,800 steps at reds=200),
            // yet CopyCtx stays inline (0 B heap) so it never touches the copy gate either!
            V bfields[2] = { roots[9], VUNIT };
            V bres = rt_call(roots[6], tag("EchoVal", 2, bfields), 5000);
            CHECK(is_tag(bres, "Ok") && size(at(bres, 0)) == 20000 && at(at(bres, 0), 19999).i == 20004);

            int w_after_flat = 0;
            rt_copy_stats(&inflight, &peak, &w_after_flat);
            CHECK(w_after_flat >= 1);
            CHECK(peak == 2);
            inline_sliced_while_saturated = 1;
        }
        if (!any_alive)
            break;
        rt_yield_slow();
    }

    int inflight = -1, peak = -1, waiting = -1;
    rt_copy_stats(&inflight, &peak, &waiting);
    CHECK(inflight == 0 && waiting == 0);
    CHECK(peak == 2);
    CHECK(max_waiting >= 4);
    CHECK(saw_copy_waiting_status > 0);
    CHECK(medium_calls_while_saturated == 1);
    CHECK(inline_sliced_while_saturated == 1);

    // 3. Waiter aborts (killed waiter, target death, call timeout) while saturated must leak 0 slots
    roots[3] = build_nested_pairs_list(16000, roots[2]);
    V hargs_a[2] = { sink_a, vi(32000) };
    V hargs_b[2] = { sink_b, vi(32000) };
    V h1 = rt_spawn(false, cap_big_sender_actor, 2, hargs_a);
    V h2 = rt_spawn(false, cap_big_sender_actor, 2, hargs_b);
    while (rt_is_alive(h1).i && rt_is_alive(h2).i) {
        rt_copy_stats(&inflight, NULL, NULL);
        if (inflight == 2)
            break;
        rt_yield_slow();
    }
    CHECK(inflight == 2);

    V mixed_target = rt_spawn(false, cap_sink_actor, 0, NULL);
    V roots_mt[1] = { mixed_target };
    LmFrame f_mt = { lm_top, roots_mt, 1 };
    lm_top = &f_mt;

    V eph_target = rt_spawn(false, cap_parked_target_actor, 0, NULL);
    V w1_args[2] = { sink_a, roots[3] };
    V w2_args[2] = { eph_target, roots[3] };
    V w3_args[2] = { sink_b, roots[3] };
    V wm_args[3] = { roots_mt[0], roots[9], roots[3] };
    V wmk_args[3] = { sink_a, roots[9], roots[3] };
    V w_kill = rt_spawn(false, cap_wait_target_dies_actor, 2, w1_args);
    V w_tdie = rt_spawn(false, cap_wait_target_dies_actor, 2, w2_args);
    V w_tout = rt_spawn(false, cap_wait_call_timeout_actor, 2, w3_args);
    V w_mixed = rt_spawn(false, cap_wait_mixed_actor, 3, wm_args);
    V w_mixed_kill = rt_spawn(false, cap_wait_mixed_actor, 3, wmk_args);
    // Slice 1: w_kill/w_tdie/w_tout park at 0 B; w_mixed/w_mixed_kill switch inline inside 20k flat list.
    // Slice 2: w_mixed/w_mixed_kill spill CopyCtx on the 17th container and park immediately at spill_edge.
    rt_yield_slow();
    rt_yield_slow();

    rt_copy_stats(&inflight, NULL, &waiting);
    CHECK(inflight == 2 && waiting == 5);
    // w_tdie ran one slice into eph_target, then rolled back and parked at 0 B
    V eph_info = rt_sys_info(eph_target);
    CHECK(is_tag(eph_info, "Some") && field(at(eph_info, 0), "heap_bytes").i == 0);

    // w_mixed parked right at the spill batch (20k flat + 16k outer + 14 pairs = ~577 KB, NOT ~833 KB at next switch),
    // and kept ic.root live so a full GC on mixed_target while parked neither collects nor invalidates it!
    V wm_info = rt_sys_info(w_mixed);
    CHECK(is_tag(wm_info, "Some") && strcmp(str(field(at(wm_info, 0), "status")), "copy_waiting") == 0);
    V mt_info = rt_sys_info(roots_mt[0]);
    CHECK(is_tag(mt_info, "Some"));
    int64_t mt_parked_bytes = field(at(mt_info, 0), "heap_bytes").i;
    CHECK(mt_parked_bytes > 550000 && mt_parked_bytes < 610000);
    V gc_slot = VUNIT;
    V gc_res = rt_call(roots_mt[0], tag("ForceGC", 1, &gc_slot), 5000);
    CHECK(is_tag(gc_res, "Ok") && at(gc_res, 0).i == mt_parked_bytes);
    wm_info = rt_sys_info(w_mixed);
    CHECK(is_tag(wm_info, "Some") && strcmp(str(field(at(wm_info, 0), "status")), "copy_waiting") == 0);

    rt_kill(w_kill);
    rt_kill(w_mixed_kill);
    rt_kill(eph_target);
    rt_vclock_advance(20);

    while (rt_is_alive(w_kill).i || rt_is_alive(w_tdie).i || rt_is_alive(w_tout).i ||
           rt_is_alive(w_mixed).i || rt_is_alive(w_mixed_kill).i ||
           rt_is_alive(h1).i || rt_is_alive(h2).i) {
        rt_copy_stats(&inflight, NULL, NULL);
        CHECK(inflight >= 0 && inflight <= 2);
        rt_yield_slow();
    }
    CHECK(g_wait_target_dead_err == 1);
    CHECK(g_wait_call_timeout_err == 1);
    rt_copy_stats(&inflight, NULL, &waiting);
    CHECK(inflight == 0 && waiting == 0);

    V mt_slot = VUNIT;
    V mt_tot = rt_call(roots_mt[0], tag("StopSink", 1, &mt_slot), 5000);
    CHECK(is_tag(mt_tot, "Ok") && at(mt_tot, 0).i == 36000);
    lm_top = f_mt.prev;

    // 4. Subsequent concurrent wave proves both copy permits remain usable after aborts
    V post_senders[4];
    for (int i = 0; i < 4; i++) {
        V pargs[2] = { (i % 2 == 0) ? sink_a : sink_b, vi(8000) };
        post_senders[i] = rt_spawn(false, cap_big_sender_actor, 2, pargs);
    }
    for (;;) {
        bool any = false;
        for (int i = 0; i < 4; i++)
            if (rt_is_alive(post_senders[i]).i) any = true;
        if (!any) break;
        rt_yield_slow();
    }
    rt_copy_stats(&inflight, NULL, &waiting);
    CHECK(inflight == 0 && waiting == 0);

    V sa_slot = VUNIT, sb_slot = VUNIT, ec_slot = VUNIT;
    V sa_tot = rt_call(sink_a, tag("StopSink", 1, &sa_slot), 5000);
    V sb_tot = rt_call(sink_b, tag("StopSink", 1, &sb_slot), 5000);
    V ec_tot = rt_call(roots[6], tag("StopSink", 1, &ec_slot), 5000);
    CHECK(is_tag(ec_tot, "Ok") && at(ec_tot, 0).i == 0);
    CHECK(is_tag(sa_tot, "Ok") && at(sa_tot, 0).i == 10000 + 4 * 32000 + 32000 + 2 * 8000);
    CHECK(is_tag(sb_tot, "Ok") && at(sb_tot, 0).i == 4 * 32000 + 32000 + 2 * 8000);

    lm_top = f.prev;
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 25: Lock-Free Round-Robin Multi-Worker Boxes, SPSC Mesh, Transit DAG/Blob Splice & Heavy-Ctx Cap
// ---------------------------------------------------------------------------
static V mw_probe_actor(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V msg = rt_receive(30000, NULL, NULL, &sel);
        if (sel < 0)
            rt_stop();
        if (is_tag(msg, "Where")) {
            rt_reply(at(msg, 0), vi(rt_current_worker_id()));
        } else if (is_tag(msg, "VerifyDagBlob")) {
            V rows = at(msg, 0);
            V blob = at(msg, 1);
            int n = size(rows);
            bool dag_ok = (n >= 2 && at(rows, 0).ptr != NULL && at(rows, 0).ptr == at(rows, n - 1).ptr);
            uintptr_t bptr = (uintptr_t)str(blob);
            V out_pair[2] = { vb(dag_ok), vi((int64_t)bptr) };
            rt_reply(at(msg, 2), v_list(2, out_pair));
        } else if (is_tag(msg, "EchoMed")) {
            rt_reply(at(msg, 1), at(msg, 0));
        } else if (is_tag(msg, "RegAndCrash")) {
            V reg = at(msg, 0);
            V key = at(msg, 1);
            (void)rt_registry_register(reg, key, rt_self());
            rt_reply(at(msg, 2), vi(rt_current_worker_id()));
            int s2 = -1;
            (void)rt_receive(30000, NULL, NULL, &s2);
            rt_panic("mw_boom");
        } else if (is_tag(msg, "Stop")) {
            rt_stop();
        }
    }
}

static V mw_fanin_sender(V *env, V *args) {
    (void)env;
    V sink = args[0];
    int count = (int)args[1].i;
    int wid = rt_current_worker_id();
    for (int i = 0; i < count; i++) {
        V fields[2] = { vi(wid), vi(i + 1) };
        V res = rt_send(sink, tag("Tick", 2, fields));
        CHECK(is_tag(res, "Ok"));
    }
    rt_stop();
}

static V mw_churn_noop_actor(V *env, V *args) {
    (void)env;
    (void)rt_send(args[0], vi(1));
    rt_stop();
}

static V mw_down_tagger(V *env, V *args) {
    (void)env;
    return tag("MwDown", 1, &args[0]);
}

static V mw_spawn_on_worker(int wid, InstarFn fn, int n, V *args) {
    const char *okeys[4] = { "mailbox_limit", "overflow", "max_heap_bytes", "worker" };
    V wv = vi(wid);
    V ovals[4] = { tag("None", 0, NULL), tag("Reject", 0, NULL), tag("None", 0, NULL), tag("Some", 1, &wv) };
    V opts = v_record(4, okeys, ovals);
    return rt_spawn_with(false, opts, fn, n, args);
}

static V main_test_multi_worker_mesh(V *env, V *args) {
    (void)env; (void)args;
    int W = rt_worker_count();
    CHECK(W >= 4);
    CHECK(rt_sys_workers().i == W);
    CHECK(rt_current_worker_id() == 0);

    // 1. Round-robin worker box assignment + explicit SpawnOpts.worker pinning
    V rr_pids[16];
    CHECK(2 * W <= 16);
    for (int i = 0; i < 2 * W; i++) {
        rr_pids[i] = rt_spawn(false, mw_probe_actor, 0, NULL);
        V slot = VUNIT;
        V r = rt_call(rr_pids[i], tag("Where", 1, &slot), 5000);
        CHECK(is_tag(r, "Ok") && at(r, 0).i == ((i + 1) % W));
        V info = rt_sys_info(rr_pids[i]);
        CHECK(is_tag(info, "Some") && field(at(info, 0), "worker").i == ((i + 1) % W));
    }
    for (int w = 0; w < W; w++) {
        V pinned = mw_spawn_on_worker(w + W, mw_probe_actor, 0, NULL);
        V slot = VUNIT;
        V r = rt_call(pinned, tag("Where", 1, &slot), 5000);
        CHECK(is_tag(r, "Ok") && at(r, 0).i == w);
        (void)rt_send(pinned, tag("Stop", 0, NULL));
    }

    // 2. Cross-worker transit-heap O(1) page splice preserves DAG identity & zero-copy >=64B ArcBlob
    char raw_blob[4096];
    memset(raw_blob, 'Z', sizeof(raw_blob));
    V roots[6] = { VUNIT, VUNIT, VUNIT, VUNIT, VUNIT, VUNIT };
    LmFrame f = { lm_top, roots, 6 };
    lm_top = &f;

    roots[0] = literal(raw_blob, sizeof(raw_blob));
    uintptr_t orig_blob_ptr = (uintptr_t)str(roots[0]);
    V sp[2] = { vi(314), vi(159) };
    roots[1] = v_list(2, sp);
    roots[2] = build_nested_pairs_list(2048, roots[1]);

    // Target rr_pids[0] lives on Worker 1 (distinct from Worker 0)
    V vfields[3] = { roots[2], roots[0], VUNIT };
    V vres = rt_call(rr_pids[0], tag("VerifyDagBlob", 3, vfields), 5000);
    CHECK(is_tag(vres, "Ok"));
    CHECK(at(at(vres, 0), 0).i == 1); // DAG shared_pair pointer identity preserved across transit splice!
    CHECK((uintptr_t)at(at(vres, 0), 1).i == orig_blob_ptr); // 4 KiB ArcBlob shared zero-copy across worker heaps!

    for (int i = 0; i < 2 * W; i++)
        (void)rt_send(rr_pids[i], tag("Stop", 0, NULL));

    // 3. Concurrent cross-worker fan-in across all W worker boxes (W * 1,500 inline-tag messages)
    V self = rt_self();
    const int PER_W = 1500;
    for (int w = 0; w < W; w++) {
        V fargs[2] = { self, vi(PER_W) };
        (void)mw_spawn_on_worker(w, mw_fanin_sender, 2, fargs);
    }
    int64_t sum = 0;
    for (int i = 0; i < W * PER_W; i++) {
        int sel = -1;
        V m = rt_receive(10000, NULL, NULL, &sel);
        CHECK(sel == 0 && is_tag(m, "Tick"));
        sum += at(m, 1).i;
    }
    int64_t expected_sum = (int64_t)W * ((int64_t)PER_W * (PER_W + 1) / 2);
    CHECK(sum == expected_sum);

    // 3b. Sequential cross-worker spawn/exit churn with timeout=-1 (no timers):
    //     exercises overlapping is_idle hand-over-hand deadlock-detector invariant!
    for (int i = 0; i < 4000; i++) {
        (void)rt_spawn(false, mw_churn_noop_actor, 1, &self);
        int csel = -1;
        V cm = rt_receive(-1, NULL, NULL, &csel);
        CHECK(csel == 0 && cm.i == 1);
    }

    // 4. Cross-worker exit-hook cleanup happens BEFORE monitor Down / Call Exited wakes remote core
    roots[3] = rt_registry_new(vs("mw_exit_order_reg"));
    V remote_crasher = mw_spawn_on_worker(W - 1, mw_probe_actor, 0, NULL);
    V mtag = closure(mw_down_tagger, 0, NULL, 1);
    (void)rt_monitor(remote_crasher, mtag);
    V rc_fields[3] = { roots[3], vs("active_worker"), VUNIT };
    V rc_ok = rt_call(remote_crasher, tag("RegAndCrash", 3, rc_fields), 5000);
    CHECK(is_tag(rc_ok, "Ok") && at(rc_ok, 0).i == (W - 1));
    CHECK(is_tag(rt_registry_lookup(roots[3], vs("active_worker")), "Some"));

    // Trigger remote panic via call: caller must observe !is_alive AND Registry==None immediately!
    V slot_boom = VUNIT;
    V boom_res = rt_call(remote_crasher, tag("Trigger", 1, &slot_boom), 5000);
    CHECK(is_tag(boom_res, "Err") && is_tag(at(boom_res, 0), "Exited"));
    CHECK(rt_is_alive(remote_crasher).i == 0);
    CHECK(is_tag(rt_registry_lookup(roots[3], vs("active_worker")), "None"));
    int dsel = -1;
    V dmsg = rt_receive(5000, NULL, NULL, &dsel);
    CHECK(dsel == 0 && is_tag(dmsg, "MwDown") && is_tag(at(dmsg, 0), "Panic"));

    // 5. Multi-worker CopyCtx heavy-unslotted first-slice cap (LM_COPY_HEAVY_CONTAINERS = 32768):
    //    At default reductions_per_slice = 4,000 (256,000 copy steps/slice), a 34,000-row nested list
    //    (~102,000 steps) fits inside ONE slice yet exceeds 32,768 containers. When both global copy
    //    permits (2) are held, Worker 3's 34k-row first slice must hit
    //    ctx_heavy, roll back to 0 B, and queue on the ticket gate instead of multiplying unslotted
    //    CopyCtx memory by W workers — while medium cross-worker calls still fly past immediately!
    V sink_w1 = mw_spawn_on_worker(1, cap_sink_actor, 0, NULL);
    V sink_w2 = mw_spawn_on_worker(2, cap_sink_actor, 0, NULL);
    V echo_w3 = mw_spawn_on_worker(3, mw_probe_actor, 0, NULL);
    V parked_w0 = mw_spawn_on_worker(0, cap_parked_target_actor, 0, NULL);
    roots[4] = build_nested_pairs_list(34000, roots[1]); // > 32,768 containers in slice 1!
    roots[5] = build_nested_pairs_list(40, roots[1]);    // medium 40-container payload

    // Hold the permits until the waiter is observed. A real copy could finish
    // before the test worker finishes constructing and spawning the waiter.
    V parent = rt_self();
    V holders[2];
    for (int i = 0; i < 2; i++)
        holders[i] = mw_spawn_on_worker(i + 1, cap_hold_permit_actor, 1, &parent);
    for (int i = 0; i < 2; i++)
        CHECK(rt_receive(5000, NULL, NULL, NULL).i == 1);
    int inflight = 0, peak = 0, waiting = 0;
    rt_copy_stats(&inflight, NULL, NULL);
    CHECK(inflight == 2);

    // Now launch w_heavy on Worker 3 targeting parked_w0 on Worker 0 with 34,000 containers (< 1 slice!)
    V wh_args[2] = { parked_w0, roots[4] };
    V w_heavy = mw_spawn_on_worker(3, cap_wait_target_dies_actor, 2, wh_args);
    bool saw_heavy_parked = false;
    for (int spin = 0; spin < 500000; spin++) {
        V hinfo = rt_sys_info(w_heavy);
        if (is_tag(hinfo, "Some") &&
            strcmp(str(field(at(hinfo, 0), "status")), "copy_waiting") == 0) {
            saw_heavy_parked = true;
            break;
        }
        rt_yield_slow();
    }
    CHECK(saw_heavy_parked);

    // Target parked_w0 must observe 0 B (first-slice ctx_heavy rolled back cleanly!)
    V p0_info = rt_sys_info(parked_w0);
    CHECK(is_tag(p0_info, "Some") && field(at(p0_info, 0), "heap_bytes").i == 0);

    // Meanwhile, medium cross-worker call (40 nested containers) to Worker 3 completes without waiting!
    V em_fields[2] = { roots[5], VUNIT };
    V em_res = rt_call(echo_w3, tag("EchoMed", 2, em_fields), 5000);
    CHECK(is_tag(em_res, "Ok") && size(at(em_res, 0)) == 40);

    // Kill parked_w0 so w_heavy aborts cleanly on target death without leaking any permit
    rt_kill(parked_w0);
    int64_t deadline = rt_now_ms() + 5000;
    while (rt_is_alive(w_heavy).i) {
        CHECK(rt_now_ms() < deadline);
        rt_yield_slow();
    }
    rt_copy_stats(&inflight, NULL, &waiting);
    CHECK(inflight == 2 && waiting == 0);
    for (int i = 0; i < 2; i++)
        CHECK(is_tag(rt_send(holders[i], vi(1)), "Ok"));

    // Exercise real multi-slice copies through the gate after aborting the waiter.
    V hogs[4];
    for (int i = 0; i < 4; i++) {
        V hargs[2] = { (i % 2 == 0) ? sink_w1 : sink_w2, vi(160000) };
        hogs[i] = mw_spawn_on_worker((i + 1) % W, cap_big_sender_actor, 2, hargs);
    }
    for (;;) {
        bool any = rt_is_alive(holders[0]).i || rt_is_alive(holders[1]).i;
        for (int i = 0; i < 4; i++)
            if (rt_is_alive(hogs[i]).i) any = true;
        rt_copy_stats(&inflight, &peak, NULL);
        CHECK(inflight >= 0 && inflight <= 2);
        if (!any) break;
        rt_yield_slow();
    }
    rt_copy_stats(&inflight, &peak, &waiting);
    CHECK(inflight == 0 && waiting == 0 && peak == 2);

    // Wait for cross-worker envelopes from all 4 hogs to drain at sink_w1 & sink_w2 before StopSink
    for (int spin = 0; spin < 100000; spin++) {
        V q1 = VUNIT, q2 = VUNIT;
        V f1 = rt_call(sink_w1, tag("FastTotal", 1, &q1), 5000);
        V f2 = rt_call(sink_w2, tag("FastTotal", 1, &q2), 5000);
        if (is_tag(f1, "Ok") && is_tag(f2, "Ok") &&
            at(at(f1, 0), 0).i == 2 * 160000 && at(at(f2, 0), 0).i == 2 * 160000)
            break;
        rt_yield_slow();
    }
    V s1_slot = VUNIT, s2_slot = VUNIT;
    V t1 = rt_call(sink_w1, tag("StopSink", 1, &s1_slot), 10000);
    V t2 = rt_call(sink_w2, tag("StopSink", 1, &s2_slot), 10000);
    CHECK(is_tag(t1, "Ok") && at(t1, 0).i == 2 * 160000);
    CHECK(is_tag(t2, "Ok") && at(t2, 0).i == 2 * 160000);
    (void)rt_send(echo_w3, tag("Stop", 0, NULL));

    lm_top = f.prev;
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 26: Regression suite for all 10 multi-worker review findings (088)
// ---------------------------------------------------------------------------
static V rev_spawn_pinned(int wid, int64_t mlimit, const char *ov_name, int64_t max_heap,
                          InstarFn fn, int n, V *args) {
    const char *keys[4] = { "mailbox_limit", "overflow", "max_heap_bytes", "worker" };
    V ml = mlimit > 0 ? rt_some(vi(mlimit)) : rt_none();
    V ov = tag(ov_name ? ov_name : "Reject", 0, NULL);
    V mh = max_heap > 0 ? rt_some(vi(max_heap)) : rt_none();
    V wk = rt_some(vi(wid));
    V vals[4] = { ml, ov, mh, wk };
    return rt_spawn_with(false, v_record(4, keys, vals), fn, n, args);
}

static V rev_oom_table_reader(V *env, V *args) {
    (void)env;
    int mode = (int)args[2].i;
    if (mode == 0) {
        (void)rt_table_get(args[0], vs("big"));
    } else if (mode == 1) {
        (void)rt_table_keys(args[0]);
    } else {
        (void)rt_registry_list(args[1]);
    }
    rt_stop();
}

static V rev_oom_table_owner(V *env, V *args) {
    (void)env;
    const char *tkeys[3] = { "kind", "heir", "max_entries" };
    V tvals[3] = { tag("Hash", 0, NULL), rt_some(args[0]), rt_none() };
    V got[5] = { VUNIT, args[0], VUNIT, VUNIT, VUNIT };
    RT_GC_PUSH(gf, got, 5);
    got[0] = rt_table_new(v_record(3, tkeys, tvals));
    char buf[1500];
    memset(buf, 'Z', sizeof(buf));
    (void)rt_table_put(got[0], vs("k"), literal(buf, sizeof(buf)));
    (void)rt_send(got[1], got[0]);
    // Repeated rooted copies back into our 4.5 KiB capped heap trigger OOM on the table owner!
    got[2] = rt_table_get(got[0], vs("k"));
    got[3] = rt_table_get(got[0], vs("k"));
    got[4] = rt_table_get(got[0], vs("k"));
    RT_GC_POP(gf);
    rt_stop();
}

static V rev_short_owner(V *env, V *args) {
    (void)env;
    if (args[0].i > 0) rt_sleep(args[0].i);
    rt_stop();
}

static _Atomic bool g_rev_p3_stop = false;

static V rev_p3_sink(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V m = rt_receive(5000, NULL, NULL, &sel);
        if (sel < 0 || is_tag(m, "Stop")) rt_stop();
        lm_poll(); // Collect each large list before the next one arrives.
    }
}

// Wait until this worker frees `index`, then make it the next slot to be allocated.
// Another actor may exit after its last owner, so it need not be first in the list.
static void rev_reuse_slot_next(uint32_t index) {
    for (int i = 0;; i++) {
        uint32_t *link = &rt_sched->free_head;
        while (*link && *link != index)
            link = &rt_slot_lookup_raw(rt_sched->worker_id, *link)->next_free;
        if (*link) {
            RtSlot *slot = rt_slot_lookup_raw(rt_sched->worker_id, index);
            *link = slot->next_free;
            slot->next_free = rt_sched->free_head;
            rt_sched->free_head = index;
            return;
        }
        CHECK(i < 10000);
        rt_sleep(1);
    }
}

static V rev_p3_never_recv(V *env, V *args) {
    (void)env; (void)args;
    rt_sleep(10000);
    rt_stop();
}

static V rev_build_nested_list(int n) {
    V *items = (V *)malloc((size_t)n * sizeof(V));
    LmFrame f = { lm_top, items, 0 };
    lm_top = &f;
    for (int i = 0; i < n; i++) {
        V pair[2] = { vi(i), vi(i * 3) };
        items[i] = v_list(2, pair);
        f.count = i + 1;
    }
    V res = v_list(n, items);
    lm_top = f.prev;
    free(items);
    return res;
}

static V rev_p3_hog(V *env, V *args) {
    (void)env;
    V huge = rev_build_nested_list(120000);
    while (!atomic_load_explicit(&g_rev_p3_stop, memory_order_relaxed))
        (void)rt_send(args[0], huge);
    rt_stop();
}

static V rev_p3_sender(V *env, V *args) {
    (void)env;
    V big = rev_build_nested_list(40000);
    (void)rt_send(args[0], big);
    rt_stop();
}

static _Atomic uintptr_t g_rev_p4_tok = 0;
static _Atomic bool g_rev_p4_stop = false;

static V rev_p4_replier(V *env, V *args) {
    (void)env; (void)args;
    V payload = vs("STALE_LEAKED_REPLY_0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    uintptr_t last = 0;
    while (!atomic_load_explicit(&g_rev_p4_stop, memory_order_relaxed)) {
        uintptr_t t = atomic_load_explicit(&g_rev_p4_tok, memory_order_acquire);
        if (t != 0 && t != last) {
            last = t;
            rt_reply(v_reply_make((void *)t), payload);
        }
        rt_poll();
    }
    rt_stop();
}

static V rev_p4_echo(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V m = rt_receive(5000, NULL, NULL, &sel);
        if (sel < 0 || is_tag(m, "Stop")) rt_stop();
        if (is_tag(m, "Echo")) rt_reply(at(m, 1), at(m, 0));
    }
}

static V rev_p4_builder(V *env, V *args) {
    V full_sink = env[0];
    int spin = (int)env[1].i;
    V tok = args[0];
    (void)rt_send(full_sink, vi(1));
    atomic_store_explicit(&g_rev_p4_tok, (uintptr_t)tok.ptr, memory_order_release);
    for (volatile int d = 0; d < spin; d++) {}
    return tag("Ping", 1, &tok);
}

static V main_test_review_deadlocks_and_slot_races(V *env, V *args) {
    (void)env; (void)args;
    V roots[4] = { VUNIT, VUNIT, VUNIT, VUNIT };
    RT_GC_PUSH(fr, roots, 4);

    // 1. p1_table_oom: reader & scan OOM + owner OOM never deadlock t->busy or r->busy
    const char *tkeys[3] = { "kind", "heir", "max_entries" };
    V tvals[3] = { tag("Ordered", 0, NULL), rt_none(), rt_none() };
    roots[0] = rt_table_new(v_record(3, tkeys, tvals));
    roots[1] = rt_registry_new(vs("rev_reg"));

    char bigbuf[4096];
    memset(bigbuf, 'A', sizeof(bigbuf));
    roots[2] = literal(bigbuf, sizeof(bigbuf));
    (void)rt_table_put(roots[0], roots[2], roots[2]);
    (void)rt_table_put(roots[0], vs("big"), roots[2]);
    CHECK(is_tag(rt_registry_register(roots[1], roots[2], rt_self()), "Ok"));

    for (int mode = 0; mode < 3; mode++) {
        V rargs[3] = { roots[0], roots[1], vi(mode) };
        V rdr = rev_spawn_pinned(1 + mode, 0, "Reject", 1024, rev_oom_table_reader, 3, rargs);
        while (rt_is_alive(rdr).i) rt_sleep(1);
    }
    CHECK(rt_table_len(roots[0]).i == 2);
    CHECK(size(rt_registry_list(roots[1])) == 1);

    V self_pid = rt_self();
    V own = rev_spawn_pinned(2, 0, "Reject", 4608, rev_oom_table_owner, 1, &self_pid);
    int sel = -1;
    roots[3] = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && roots[3].kind == V_RESOURCE);
    while (rt_is_alive(own).i) rt_sleep(1);
    CHECK(rt_table_len(roots[3]).i == 1);

    // 2. p2_sys_deadlock: remote owner dying mid-spawn / mid-watch never self-deadlocks g_sys_mu
    V cmd = vs("/bin/echo");
    V argv_empty = v_list(0, NULL);
    V cwd_empty = vs("");
    V env_empty = v_list(0, NULL);
    for (int i = 0; i < 24; i++) {
        V d = vi(i % 2);
        V owner = rev_spawn_pinned(1, 0, "Reject", 0, rev_short_owner, 1, &d);
        V sargs[6] = { cmd, argv_empty, cwd_empty, env_empty, VUNIT, owner };
        (void)instar_sys_proc_spawn(6, sargs);

        V owner2 = rev_spawn_pinned(2, 0, "Reject", 0, rev_short_owner, 1, &d);
        V wargs[3] = { vs("/tmp"), VUNIT, owner2 };
        V wr = instar_sys_watch_start(3, wargs);
        if (is_tag(wr, "Ok")) {
            V wid = field(at(wr, 0), "id");
            (void)instar_sys_watch_stop(1, &wid);
        }
    }

    // 3. p3_slot_mbox: recycled RtSlot preserves mailbox_limit=1 under stale PROC_COPY_WAITING aborts
    atomic_store_explicit(&g_rev_p3_stop, false, memory_order_release);
    V hog_sink = rev_spawn_pinned(6, 0, "Reject", 0, rev_p3_sink, 0, NULL);
    V h1 = rev_spawn_pinned(4, 0, "Reject", 0, rev_p3_hog, 1, &hog_sink);
    V h2 = rev_spawn_pinned(5, 0, "Reject", 0, rev_p3_hog, 1, &hog_sink);
    V h3 = rev_spawn_pinned(7, 0, "Reject", 0, rev_p3_hog, 1, &hog_sink);

    int inf = 0, pk = 0, wt = 0;
    while (inf < 2 || wt < 1) {
        rt_copy_stats(&inf, &pk, &wt);
        rt_yield_slow();
    }

    V victim = rev_spawn_pinned(1, 10, "Reject", 0, rev_p3_sink, 0, NULL);
    uint64_t vpacked = (uint64_t)victim.i;
    uint32_t v_local_idx = (uint32_t)(vpacked & rt_engine->slot_idx_mask);
    RtSlot *victim_st = rt_slot_lookup_live(vpacked);

    V senders[4];
    for (int i = 0; i < 4; i++)
        senders[i] = rev_spawn_pinned(2 + (i & 1), 0, "Reject", 0, rev_p3_sender, 1, &victim);

    for (int spin = 0; spin < 400000; spin++) {
        int parked = 0;
        for (int i = 0; i < 4; i++) {
            V info = rt_sys_info(senders[i]);
            if (is_tag(info, "Some") && strcmp(str(field(at(info, 0), "status")), "copy_waiting") == 0)
                parked++;
        }
        if (parked == 4) break;
        rt_yield_slow();
    }

    rt_kill(victim);
    rev_reuse_slot_next(v_local_idx);
    V succ = rev_spawn_pinned(1, 1, "Reject", 0, rev_p3_never_recv, 0, NULL);
    RtSlot *succ_st = rt_slot_lookup_live((uint64_t)succ.i);
    CHECK(victim_st == succ_st);

    for (int i = 0; i < 4; i++)
        while (rt_is_alive(senders[i]).i) rt_sleep(1);

    int64_t raw_mbox = rt_slot_read_mbox(succ_st, rt_pid_gen24((uint64_t)succ.i));
    CHECK(raw_mbox == 0);
    int accepted = 0;
    for (int k = 0; k < 6; k++)
        if (is_tag(rt_send(succ, vi(k)), "Ok")) accepted++;
    CHECK(accepted == 1);

    atomic_store_explicit(&g_rev_p3_stop, true, memory_order_release);
    rt_kill(succ);
    while (rt_is_alive(h1).i || rt_is_alive(h2).i || rt_is_alive(h3).i) rt_sleep(1);
    (void)rt_send(hog_sink, tag("Stop", 0, NULL));

    // 4. p4_call_release: atomic close from CALL_OPEN prevents stale overwrite & transit leaks
    atomic_store_explicit(&g_rev_p4_tok, 0, memory_order_release);
    atomic_store_explicit(&g_rev_p4_stop, false, memory_order_release);
    V r1 = rev_spawn_pinned(1, 0, "Reject", 0, rev_p4_replier, 0, NULL);
    V r2 = rev_spawn_pinned(2, 0, "Reject", 0, rev_p4_replier, 0, NULL);
    V r3 = rev_spawn_pinned(3, 0, "Reject", 0, rev_p4_replier, 0, NULL);
    V echoer = rev_spawn_pinned(4, 0, "Reject", 0, rev_p4_echo, 0, NULL);

    V full_sinks[32];
    for (int k = 0; k < 32; k++)
        full_sinks[k] = rev_spawn_pinned(0, 1, "Reject", 0, rev_p3_never_recv, 0, NULL);

    int stale = 0;
    for (int i = 0; i < 4000; i++) {
        int si = i & 31;
        if (si == 0 && i > 0) {
            for (int k = 0; k < 32; k++) {
                rt_kill(full_sinks[k]);
                full_sinks[k] = rev_spawn_pinned(0, 1, "Reject", 0, rev_p3_never_recv, 0, NULL);
            }
        }
        V benv[2] = { full_sinks[si], vi((i % 128) * 16) };
        V builder = closure(rev_p4_builder, 2, benv, 1);
        (void)rt_call(full_sinks[si], builder, 50);

        uint32_t fidx = rt_sched->call_free_head;
        if (fidx > 0 && fidx < 256) {
            RtCallL2 *t2 = atomic_load_explicit(&rt_sched->call_l1[0], memory_order_acquire);
            RtCallSlot *ch = t2 ? atomic_load_explicit(&t2->chunks[0], memory_order_acquire) : NULL;
            if (ch && (atomic_load_explicit(&ch[fidx].gen_state, memory_order_acquire) & 0xFFU) != CALL_INACTIVE)
                stale++;
        }
        V ef[2] = { vi(200000 + i), VUNIT };
        V er = rt_call(echoer, tag("Echo", 2, ef), 1000);
        CHECK(is_tag(er, "Ok") && at(er, 0).i == 200000 + i);
    }
    CHECK(stale == 0);

    for (int k = 0; k < 32; k++) rt_kill(full_sinks[k]);
    atomic_store_explicit(&g_rev_p4_stop, true, memory_order_release);
    (void)rt_send(echoer, tag("Stop", 0, NULL));
    while (rt_is_alive(r1).i || rt_is_alive(r2).i || rt_is_alive(r3).i) rt_sleep(1);
    // A late reply counts as in flight until it is refused, so look once nobody sends any more.
    RtSlot *self_st = rt_slot_lookup_live((uint64_t)rt_self().i);
    CHECK(self_st && rt_slot_read_inflight(self_st, rt_pid_gen24((uint64_t)rt_self().i)) == 0);

    RT_GC_POP(fr);
    return VUNIT;
}

static V rev_p7_noop(V *env, V *args) { (void)env; (void)args; rt_stop(); }
static V rev_p7_down(V *env, V *args) { (void)env; return tag("Down", 1, &args[0]); }

static V rev_p8_replier(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V m = rt_receive(5000, NULL, NULL, &sel);
        if (sel < 0 || is_tag(m, "Stop")) rt_stop();
        if (is_tag(m, "ReplyNow")) {
            V big = rev_build_nested_list(2000);
            rt_reply(at(m, 0), big);
        }
    }
}

static V rev_p8_builder(V *env, V *args) {
    V tok = args[0];
    (void)rt_send(env[0], tag("ReplyNow", 1, &tok));
    rt_sleep(10);
    lm_collect();
    return tag("Ping", 1, &tok);
}

static V rev_p8c_nested_builder(V *env, V *args) {
    V ef[2] = { vi(123), VUNIT };
    V inner = rt_call(env[0], tag("Echo", 2, ef), 5000);
    CHECK(is_tag(inner, "Ok") && at(inner, 0).i == 123);
    V fields[2] = { at(inner, 0), args[0] };
    return tag("OuterReq", 2, fields);
}

static V rev_p8c_server(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        int sel = -1;
        V m = rt_receive(5000, NULL, NULL, &sel);
        if (sel < 0 || is_tag(m, "Stop")) rt_stop();
        if (is_tag(m, "OuterReq")) {
            rt_sleep(60);
            rt_reply(at(m, 1), vi(999));
        }
    }
}

static V rev_p8c_caller(V *env, V *args) {
    (void)env;
    V benv[1] = { args[0] };
    (void)rt_call(args[1], closure(rev_p8c_nested_builder, 1, benv, 1), 5000);
    rt_stop();
}

typedef struct {
    uint64_t target_packed;
    int count;
} RevExtSenderArg;

static void *rev_ext_pthread_sender(void *ud) {
    RevExtSenderArg *a = (RevExtSenderArg *)ud;
    // rt_sched is NULL on this raw OS pthread; exercises the wake_mu ext_inbox MPSC lane!
    for (int i = 0; i < a->count; i++) {
        (void)rt_send(v_pid_make(a->target_packed), vi(1000 + i));
    }
    lm_thread_cleanup();
    return NULL;
}

static V rev_timer_pulse_actor(V *env, V *args) {
    (void)env;
    for (int i = 0; i < 8; i++)
        rt_sleep(1);
    (void)rt_send(args[0], vi(1));
    rt_stop();
}

static V main_test_review_gc_monitors_and_races(V *env, V *args) {
    (void)env; (void)args;
    V roots[4] = { VUNIT, VUNIT, VUNIT, VUNIT };
    RT_GC_PUSH(fr, roots, 4);

    // 1. p7_monitor_leak: 4,000 fired monitors without demonitor() stay inside 1 chunk (256 slots)
    roots[0] = closure(rev_p7_down, 0, NULL, 1);
    for (int i = 0; i < 4000; i++) {
        V p = rev_spawn_pinned(1 + (i % 3), 0, "Reject", 0, rev_p7_noop, 0, NULL);
        (void)rt_monitor(p, roots[0]);
        int sel = -1;
        V m = rt_receive(5000, NULL, NULL, &sel);
        CHECK(sel == 0 && is_tag(m, "Down"));
    }
    // Also verify post-Down demonitor() flushes unread Down even after slot was recycled!
    V p_ephem = rev_spawn_pinned(1, 0, "Reject", 0, rev_p7_noop, 0, NULL);
    V mref = rt_monitor(p_ephem, roots[0]);
    while (rt_is_alive(p_ephem).i) rt_sleep(1);
    rt_sleep(5);
    rt_demonitor(mref);
    int dsel = -1;
    (void)rt_receive(0, NULL, NULL, &dsel);
    CHECK(dsel < 0);
    CHECK(rt_engine->workers[0].mon_high_water == 256);

    // 2. p8_foreign_gc: cross-worker outcome_heap is NOT stamped OBJ_MINOR_MARK, while same-worker reply stays rooted
    roots[1] = rev_spawn_pinned(1, 0, "Reject", 0, rev_p8_replier, 0, NULL);
    roots[2] = rev_spawn_pinned(2, 0, "Reject", 0, rev_p8_replier, 0, NULL);
    V benv[1] = { roots[1] };
    roots[3] = closure(rev_p8_builder, 1, benv, 1);

    lm_collect();
    int64_t before = lm_heap_live_bytes(rt_sched->current->heap);
    V res = rt_call(roots[2], roots[3], 5000);
    CHECK(is_tag(res, "Ok") && size(at(res, 0)) == 2000);
    res = VUNIT;
    for (int i = 0; i < 6000; i++)
        (void)vs("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    lm_poll();
    int64_t after_minor = lm_heap_live_bytes(rt_sched->current->heap);
    CHECK(after_minor <= before + 4096);

    // Same-worker early reply inside builder survives lm_collect() cleanly!
    V same_replier = rev_spawn_pinned(0, 0, "Reject", 0, rev_p8_replier, 0, NULL);
    V sbenv[1] = { same_replier };
    V sres = rt_call(roots[2], closure(rev_p8_builder, 1, sbenv, 1), 5000);
    CHECK(is_tag(sres, "Ok") && size(at(sres, 0)) == 2000 && at(at(at(sres, 0), 1999), 1).i == 1999 * 3);
    sres = VUNIT;
    (void)rt_send(same_replier, tag("Stop", 0, NULL));
    (void)rt_send(roots[1], tag("Stop", 0, NULL));
    (void)rt_send(roots[2], tag("Stop", 0, NULL));

    // 3. p8c_nested_call: nested call inside builder preserves outer active_call stack
    V echoer = rev_spawn_pinned(1, 0, "Reject", 0, rev_p4_echo, 0, NULL);
    V server = rev_spawn_pinned(0, 0, "Reject", 0, rev_p8c_server, 0, NULL);
    V cargs[2] = { echoer, server };
    V caller = rev_spawn_pinned(0, 0, "Reject", 0, rev_p8c_caller, 2, cargs);
    rt_sleep(15);
    InstarProc *cp = rt_lookup_local(caller);
    CHECK(cp && cp->state == PROC_CALL_WAITING && cp->active_call != NULL);
    rt_kill(caller);
    while (rt_is_alive(caller).i) rt_sleep(1);
    (void)rt_send(echoer, tag("Stop", 0, NULL));
    (void)rt_send(server, tag("Stop", 0, NULL));

    // 4. Short-timer multi-worker wakeups + concurrent trace toggle + external non-worker pthread sends
    V self_pid = rt_self();
    for (int k = 0; k < 16; k++) {
        rt_trace_enable((k & 1) == 0, 256);
        (void)rev_spawn_pinned(k % 4, 0, "Reject", 0, rev_timer_pulse_actor, 1, &self_pid);
    }
    for (int k = 0; k < 16; k++) {
        int psel = -1;
        V pm = rt_receive(5000, NULL, NULL, &psel);
        CHECK(psel == 0 && pm.i == 1);
        int64_t dropped = 0;
        (void)rt_trace_drain(&dropped);
    }
    rt_trace_enable(false, 0);

    RevExtSenderArg ext_arg = { .target_packed = (uint64_t)self_pid.i, .count = 32 };
    pthread_t ext_th;
    CHECK(pthread_create(&ext_th, NULL, rev_ext_pthread_sender, &ext_arg) == 0);
    for (int i = 0; i < 32; i++) {
        int esel = -1;
        V em = rt_receive(5000, NULL, NULL, &esel);
        CHECK(esel == 0 && em.i == 1000 + i);
    }
    pthread_join(ext_th, NULL);

    RT_GC_POP(fr);
    return VUNIT;
}

static V rev_p6_child(V *env, V *args) {
    (void)env; (void)args;
    int sel = -1;
    (void)rt_receive(-1, NULL, NULL, &sel);
    rt_stop();
}

static V rev_p6_trap_tag(V *env, V *args) {
    (void)env;
    return tag("Trapped", 1, &args[0]);
}

static V rev_p6_trapper(V *env, V *args) {
    (void)env; (void)args;
    rt_trap_exit(closure(rev_p6_trap_tag, 0, NULL, 1));
    int sel = -1;
    V m = rt_receive(-1, NULL, NULL, &sel);
    if (is_tag(m, "Trapped")) {
        V payload = vs("leaked_spawn_arg_payload_0123456789abcdef");
        (void)rev_spawn_pinned(1, 0, "Reject", 0, rev_p6_child, 1, &payload);
    }
    rt_stop();
}

static V rev_p6_lazy_chain(V *env, V *args) {
    (void)env; (void)args;
    // Lazily start Worker 2 from Worker 3 right as Worker 0 begins shutdown!
    (void)rev_spawn_pinned(2, 0, "Reject", 0, rev_p7_noop, 0, NULL);
    rt_stop();
}

static V main_test_review_shutdown_spawn_and_join(V *env, V *args) {
    (void)env; (void)args;
    (void)rev_spawn_pinned(0, 0, "Reject", 0, rev_p6_trapper, 0, NULL);
    rt_yield_slow();
    rt_yield_slow();
    (void)rev_spawn_pinned(3, 0, "Reject", 0, rev_p6_lazy_chain, 0, NULL);
    return VUNIT;
}

static _Atomic bool g_rev26d_ready = false;
static _Atomic bool g_rev26d_go = false;
static _Atomic bool g_rev26d_in_spawn = false;
static int g_rev26d_spin = 0;

static V rev26d_trap_flooder(V *env, V *args) {
    (void)env; (void)args;
    rt_trap_exit(closure(rev_p6_trap_tag, 0, NULL, 1));
    int sel = -1;
    V m = rt_receive(-1, NULL, NULL, &sel);
    if (is_tag(m, "Trapped")) {
        V payload = vs("shutdown_trap_overflow_payload_0123456789");
        V child = rev_spawn_pinned(3, 0, "Reject", 0, rev_p6_child, 1, &payload);
        for (int i = 0; i < 600; i++)
            (void)rt_send(child, vi(i));
    }
    rt_stop();
}

static V rev26d_worker1_racer(V *env, V *args) {
    (void)env; (void)args;
    rt_trap_exit(closure(rev_p6_trap_tag, 0, NULL, 1));
    atomic_store_explicit(&g_rev26d_ready, true, memory_order_release);
    while (!atomic_load_explicit(&g_rev26d_go, memory_order_acquire))
        sched_yield();
    atomic_store_explicit(&g_rev26d_in_spawn, true, memory_order_release);
    V arr[256];
    for (int i = 0; i < 256; i++)
        arr[i] = vs("padding_string_for_spawn_arg_window_0123456789");
    V payload = v_list(256, arr);
    V child = rev_spawn_pinned(2, 0, "Reject", 0, rev_p6_child, 1, &payload);
    for (int i = 0; i < 600; i++)
        (void)rt_send(child, vi(i));
    rt_stop();
}

static V main_test_review_shutdown_barrier_deadlock(V *env, V *args) {
    (void)env; (void)args;
    atomic_store_explicit(&g_rev26d_ready, false, memory_order_relaxed);
    atomic_store_explicit(&g_rev26d_go, false, memory_order_relaxed);
    atomic_store_explicit(&g_rev26d_in_spawn, false, memory_order_relaxed);
    (void)rev_spawn_pinned(0, 0, "Reject", 0, rev26d_trap_flooder, 0, NULL);
    (void)rev_spawn_pinned(1, 0, "Reject", 0, rev26d_worker1_racer, 0, NULL);
    while (!atomic_load_explicit(&g_rev26d_ready, memory_order_acquire))
        rt_yield_slow();
    atomic_store_explicit(&g_rev26d_go, true, memory_order_release);
    while (!atomic_load_explicit(&g_rev26d_in_spawn, memory_order_acquire))
        sched_yield();
    for (volatile int s = 0; s < g_rev26d_spin; s++) {}
    return VUNIT;
}

static _Atomic bool g_rev26e_stop = false;
static _Atomic int g_rev26e_done = 0;
static _Atomic int g_rev26e_emitter_done = 0;
static _Atomic int g_rev26e_oob = 0;

static V rev26e_trace_emitter(V *env, V *args) {
    (void)env; (void)args;
    uint64_t self_p = rt_sched->current->packed_pid;
    while (!atomic_load_explicit(&g_rev26e_stop, memory_order_acquire)) {
        for (int i = 0; i < 32; i++)
            rt_trace_emit("probe", self_p, 0, "emit");
        int64_t dropped = 0;
        (void)rt_trace_drain(&dropped);
        rt_yield_slow();
    }
    atomic_fetch_add_explicit(&g_rev26e_emitter_done, 1, memory_order_acq_rel);
    rt_stop();
}

static V rev26e_trace_resizer(V *env, V *args) {
    (void)env;
    int cap_a = (int)args[0].i;
    int cap_b = (int)args[1].i;
    for (int i = 0; i < 800; i++) {
        rt_trace_enable(true, (i & 1) ? cap_a : cap_b);
        if ((i & 31) == 31)
            rt_yield_slow();
    }
    atomic_fetch_add_explicit(&g_rev26e_done, 1, memory_order_acq_rel);
    rt_stop();
}

static void *rev26e_trace_probe_pthread(void *ud) {
    int base_cap = (int)(intptr_t)ud;
    int iter = 0;
    while (!atomic_load_explicit(&g_rev26e_stop, memory_order_acquire)) {
        rt_trace_emit("ext", 1, 0, "x");
        if ((++iter & 63) == 0)
            rt_trace_enable(true, base_cap + (iter & 1));
        RtTraceBuf *tb = atomic_load_explicit(&rt_engine->trace_buf, memory_order_acquire);
        if (tb) {
            uint32_t ac = tb->alloc_cap;
            uint32_t lc = atomic_load_explicit(&tb->cap, memory_order_acquire);
            if (ac < 4096U || (ac & (ac - 1U)) != 0U || lc > ac)
                atomic_fetch_add_explicit(&g_rev26e_oob, 1, memory_order_relaxed);
        }
    }
    lm_thread_cleanup();
    return NULL;
}

static V rev26e_foreign_watcher(V *env, V *args) {
    (void)env;
    V parent = args[0];
    V target = args[1];
    V mref = rt_monitor(target, closure(rev_p7_down, 0, NULL, 1));
    (void)rt_send(parent, mref);
    int sel = -1;
    V msg = rt_receive(5000, NULL, NULL, &sel);
    if (sel == 0 && is_tag(msg, "Down"))
        (void)rt_send(parent, vi(777));
    rt_stop();
}

static V main_test_review_trace_resize_and_link_guards(V *env, V *args) {
    (void)env; (void)args;
    // 1. Concurrent rt_trace_enable resize storm + raw pthread emitters: 0 OOB, <= 4 retired bufs, 0 leaks
    atomic_store_explicit(&g_rev26e_stop, false, memory_order_relaxed);
    atomic_store_explicit(&g_rev26e_done, 0, memory_order_relaxed);
    atomic_store_explicit(&g_rev26e_emitter_done, 0, memory_order_relaxed);
    atomic_store_explicit(&g_rev26e_oob, 0, memory_order_relaxed);

    rt_trace_enable(true, 1);
    (void)rev_spawn_pinned(1, 0, "Reject", 0, rev26e_trace_emitter, 0, NULL);
    V ta1[2] = { vi(1), vi(65536) };
    V ta2[2] = { vi(65536), vi(16) };
    (void)rev_spawn_pinned(2, 0, "Reject", 0, rev26e_trace_resizer, 2, ta1);
    (void)rev_spawn_pinned(3, 0, "Reject", 0, rev26e_trace_resizer, 2, ta2);

    pthread_t pth1, pth2;
    CHECK(pthread_create(&pth1, NULL, rev26e_trace_probe_pthread, (void *)(intptr_t)1) == 0);
    CHECK(pthread_create(&pth2, NULL, rev26e_trace_probe_pthread, (void *)(intptr_t)4096) == 0);

    while (atomic_load_explicit(&g_rev26e_done, memory_order_acquire) < 2)
        rt_yield_slow();
    atomic_store_explicit(&g_rev26e_stop, true, memory_order_release);
    pthread_join(pth1, NULL);
    pthread_join(pth2, NULL);
    while (atomic_load_explicit(&g_rev26e_emitter_done, memory_order_acquire) < 1)
        rt_yield_slow();

    CHECK(atomic_load_explicit(&g_rev26e_oob, memory_order_acquire) == 0);
    int retired_cnt = 0;
    for (RtTraceBuf *rb = rt_engine->retired_trace_bufs; rb; rb = rb->retired_next)
        retired_cnt++;
    CHECK(retired_cnt <= 4);
    rt_trace_enable(false, 0);

    // 2. rt_link on recycled RtSlot delivers noproc without linking to new occupant
    rt_trap_exit(closure(rev_p6_trap_tag, 0, NULL, 1));
    V victim = rev_spawn_pinned(0, 0, "Reject", 0, rev_p3_never_recv, 0, NULL);
    uint64_t vpacked = (uint64_t)victim.i;
    uint32_t v_local_idx = (uint32_t)(vpacked & rt_engine->slot_idx_mask);
    RtSlot *victim_st = rt_slot_lookup_live(vpacked);
    CHECK(victim_st != NULL);
    rt_kill(victim);
    rev_reuse_slot_next(v_local_idx);
    V succ = rev_spawn_pinned(0, 0, "Reject", 0, rev_p3_never_recv, 0, NULL);
    CHECK(rt_slot_lookup_live((uint64_t)succ.i) == victim_st);

    rt_link(victim);
    int lsel = -1;
    V lmsg = rt_receive(5000, NULL, NULL, &lsel);
    CHECK(lsel == 0 && is_tag(lmsg, "Trapped") && is_tag(at(lmsg, 0), "Custom") &&
          strcmp(str(at(at(lmsg, 0), 0)), "noproc") == 0);
    V sinfo = rt_sys_info(succ);
    CHECK(is_tag(sinfo, "Some") && field(at(sinfo, 0), "links").i == 0);

    // 3. Foreign same-worker rt_demonitor cannot corrupt owner's monitors_out or drop owner's Down
    V wargs[2] = { rt_self(), succ };
    V watcher_b = rev_spawn_pinned(0, 0, "Reject", 0, rev26e_foreign_watcher, 2, wargs);
    int msel = -1;
    V foreign_mref = rt_receive(5000, NULL, NULL, &msel);
    CHECK(msel == 0 && foreign_mref.kind == V_RESOURCE);
    rt_demonitor(foreign_mref);
    V wb_info = rt_sys_info(watcher_b);
    CHECK(is_tag(wb_info, "Some") && field(at(wb_info, 0), "monitors").i == 1);
    rt_kill(succ);
    int dsel = -1;
    V dack = rt_receive(5000, NULL, NULL, &dsel);
    CHECK(dsel == 0 && dack.i == 777);
    return VUNIT;
}

static V drain_stall_echo(V *env, V *args) {
    (void)env;
    V parent = args[0];
    int sel = -1;
    V msg = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && msg.kind == V_INT && msg.i == 111);
    CHECK(is_tag(rt_send(parent, msg), "Ok"));
    return VUNIT;
}

static V drain_stall_actor(V *env, V *args) {
    (void)env;
    _Atomic bool *queued = v_res_ptr(args[1]);
    CHECK(is_tag(rt_send(args[0], VUNIT), "Ok"));
    V normal = rt_exit_normal();
    RT_GC_PUSH(frame, &normal, 1);
    InstarProc *p = rt_sched->current;
    while (p->max_heap_bytes - p->heap_bytes > 40)
        (void)vs("ab");
    // Keep worker 1 on this stack while the test queues the entire batch.
    while (!atomic_load_explicit(queued, memory_order_acquire))
        sched_yield();
    int sel = -1;
    V msg = rt_receive(0, NULL, NULL, &sel);
    CHECK(sel == 0 && msg.kind == V_INT && msg.i == 33);
    RT_GC_POP(frame);
    rt_stop_reason(normal);
}

static void drain_stall_exit_hook(void *unused, V pid, V reason) {
    (void)unused; (void)pid; (void)reason;
    CHECK(!rt_in_actor());
}

static int select_pong(V msg, V *env) {
    (void)env;
    return msg.kind == V_INT && msg.i == 111 ? 0 : -1;
}

static V main_test_drain_stall(V *env, V *args) {
    (void)env; (void)args;
    V dead = rev_spawn_pinned(1, 0, "Reject", 0, rev_p7_noop, 0, NULL);
    int64_t deadline = rt_now_ms() + 5000;
    while (rt_is_alive(dead).i) {
        CHECK(rt_now_ms() < deadline);
        rt_yield_slow();
    }

    V parent = rt_self();
    V echo = rev_spawn_pinned(1, 0, "Reject", 0, drain_stall_echo, 1, &parent);
    _Atomic bool queued = false;
    V hargs[2] = { parent, v_resource(99, &queued) };
    V limited = rev_spawn_pinned(1, 0, "Reject", 64 * 1024, drain_stall_actor, 2, hargs);
    (void)rt_monitor(limited, closure(down_tagger_fn, 0, NULL, 1));
    int sel = -1;
    (void)rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0);

    // Reproduce a monitor request that arrived after its target exited.
    RtEnvelope late_monitor = {
        .op = ENV_MON_REQ, .src_worker = rt_sched->worker_id,
        .target_pid = (uint64_t)dead.i, .aux_u64 = (uint64_t)parent.i, .val1 = vi(0),
    };
    RtEnvelope late_hook = {
        .op = ENV_ADD_HOOK, .src_worker = rt_sched->worker_id,
        .target_pid = (uint64_t)dead.i,
        .val1 = { V_INT, .ptr = (void *)(uintptr_t)drain_stall_exit_hook },
    };
    rt_mesh_send(1, &late_monitor);
    rt_mesh_send(1, &late_hook);
    CHECK(is_tag(rt_send(limited, vi(33)), "Ok"));
    CHECK(is_tag(rt_send(echo, vi(111)), "Ok"));
    atomic_store_explicit(&queued, true, memory_order_release);

    V pong = rt_receive(1500, select_pong, NULL, &sel);
    CHECK(sel == 0 && pong.i == 111);
    V down = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(down, "Down") && is_tag(at(down, 0), "Normal"));
    return VUNIT;
}

static int64_t heap_drift(InstarProc *p) {
    return p->heap_bytes - lm_heap_live_bytes(p->heap);
}

static V heap_drift_receiver(V *env, V *args) {
    (void)env;
    V parent = args[0];
    CHECK(is_tag(rt_send(parent, VUNIT), "Ok"));
    InstarProc *p = rt_sched->current;
    int64_t initial_drift = heap_drift(p);
    for (;;) {
        int sel = -1;
        (void)rt_receive(0, NULL, NULL, &sel);
        if (sel == 0) break;
        rt_yield_slow();
    }
    CHECK(is_tag(rt_send(parent, vi(heap_drift(p) - initial_drift)), "Ok"));
    return VUNIT;
}

static V heap_drift_dist_watcher(V *env, V *args) {
    (void)env;
    V parent = args[0];
    RtDistNode *from = v_res_ptr(args[1]);
    (void)rt_dist_monitor(from, args[2], closure(down_tagger_fn, 0, NULL, 1));
    CHECK(is_tag(rt_send(parent, VUNIT), "Ok"));
    int sel = -1;
    V down = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && is_tag(down, "Down") && is_tag(at(down, 0), "NodeDown"));
    CHECK(is_tag(rt_send(parent, VUNIT), "Ok"));
    return VUNIT;
}

static V main_test_heap_bytes_drift(V *env, V *args) {
    (void)env; (void)args;
    V parent = rt_self();
    V receiver = rev_spawn_pinned(1, 0, "Reject", 0, heap_drift_receiver, 1, &parent);
    int sel = -1;
    (void)rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0);
    V tagger = closure(down_tagger_fn, 0, NULL, 1);
    RT_GC_PUSH(frame, &tagger, 1);
    for (int batch = 0; batch < 256; batch++) {
        for (int i = 0; i < 64; i++) {
            lm_poll();
            V target = rev_spawn_pinned(1, 0, "Reject", 0, rev_p7_noop, 0, NULL);
            (void)rt_monitor(target, tagger);
        }
        for (int i = 0; i < 64; i++) {
            V down = rt_receive(5000, NULL, NULL, &sel);
            CHECK(sel == 0 && is_tag(down, "Down"));
            V reason = at(down, 0);
            CHECK(is_tag(reason, "Normal") ||
                  (is_tag(reason, "Custom") && strcmp(str(at(reason, 0)), "noproc") == 0));
        }
    }
    RT_GC_POP(frame);
    CHECK(is_tag(rt_send(receiver, VUNIT), "Ok"));
    V drift = rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0 && drift.kind == V_INT && drift.i == 0);

    RtDistNode *from = rt_dist_node_create("drift_from", "test");
    RtDistNode *to = rt_dist_node_create("drift_to", "test");
    CHECK(rt_dist_connect(from, to, "test"));
    V watcher_args[3] = { parent, v_resource(99, from), rt_dist_export_pid(to, parent, "Unit", 0) };
    (void)rev_spawn_pinned(1, 0, "Reject", 0, heap_drift_dist_watcher, 3, watcher_args);
    (void)rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0);
    InstarProc *p = rt_sched->current;
    int64_t before = heap_drift(p);
    rt_dist_disconnect(from, to);
    CHECK(heap_drift(p) == before);
    (void)rt_receive(5000, NULL, NULL, &sel);
    CHECK(sel == 0);
    rt_dist_node_destroy(from);
    rt_dist_node_destroy(to);
    return VUNIT;
}

static V delegated_reply_worker(V *env, V *args) {
    (void)env; (void)args;
    V request = rt_receive(5000, NULL, NULL, NULL);
    CHECK(is_tag(request, "Delegate"));
    rt_reply(at(request, 0), vi(42));
    CHECK(is_tag(rt_send(at(request, 1), VUNIT), "Ok"));
    return VUNIT;
}

static V delegated_reply_target(V *env, V *args) {
    (void)env;
    V request = rt_receive(5000, NULL, NULL, NULL);
    CHECK(is_tag(request, "Request"));
    CHECK(rt_sched->current->call_watches != NULL);
    V fields[] = { at(request, 0), rt_self() };
    CHECK(is_tag(rt_send(args[0], tag("Delegate", 2, fields)), "Ok"));
    int selected = -1;
    (void)rt_receive(5000, NULL, NULL, &selected);
    CHECK(selected == 0 && rt_sched->current->call_watches == NULL);
    CHECK(is_tag(rt_send(args[1], vi(1)), "Ok"));
    return VUNIT;
}

static V main_test_delegated_reply_watch(V *env, V *args) {
    (void)env; (void)args;
    for (int remote = 0; remote <= 1; remote++) {
        V replier = rev_spawn_pinned(remote * 2, 0, "Reject", 0, delegated_reply_worker, 0, NULL);
        V target_args[] = { replier, rt_self() };
        V target = rev_spawn_pinned(remote, 0, "Reject", 0, delegated_reply_target, 2, target_args);
        V reply = rt_call(target, tag("Request", 0, NULL), 5000);
        CHECK(is_tag(reply, "Ok") && at(reply, 0).i == 42);
        V done = rt_receive(5000, NULL, NULL, NULL);
        CHECK(done.kind == V_INT && done.i == 1);
    }
    return VUNIT;
}

static V main_test_pid_generation_exhaustion(V *env, V *args) {
    (void)env; (void)args;
    V first = rt_spawn_on_self(false, rev_p7_noop, 0, NULL);
    rt_yield_slow();
    CHECK(!rt_is_alive(first).i);
    uint32_t index = rt_sched->free_head;
    // Drive the real spawn/exit path starting at the generation boundary.
    RtSlot *slot = rt_slot_lookup_raw(rt_sched->worker_id, index);
    CHECK(slot && slot->gen == 2);
    slot->gen = 0xFFFFFFU;
    V last = rt_spawn_on_self(false, rev_p7_noop, 0, NULL);
    CHECK(rt_pid_gen24((uint64_t)last.i) == 0xFFFFFFU &&
          rt_slot_lookup_any((uint64_t)last.i) == slot);
    rt_yield_slow();
    V replacement = rt_spawn_on_self(false, rev_p7_noop, 0, NULL);
    CHECK(replacement.i != first.i && replacement.i != last.i);
    CHECK(!rt_is_alive(first).i && is_tag(at(rt_send(first, vi(42)), 0), "Dead"));
    CHECK(!rt_is_alive(last).i && is_tag(at(rt_send(last, vi(42)), 0), "Dead"));
    return VUNIT;
}

static V inbox_resume_peer(V *env, V *args) {
    (void)env;
    *(bool *)v_res_ptr(args[0]) = true;
    return VUNIT;
}

static V main_test_inbox_resume_order(V *env, V *args) {
    (void)env; (void)args;
    bool ran = false;
    V peer_arg = v_resource(99, &ran);
    V peer = rt_spawn_on_self(false, inbox_resume_peer, 1, &peer_arg);
    RtEnvelope msg = { .op = ENV_USER_MSG, .target_pid = (uint64_t)rt_self().i, .val1 = vi(42) };
    rt_mesh_send(rt_sched->worker_id, &msg);
    CHECK(rt_receive(0, NULL, NULL, NULL).i == 42 && !ran);
    instar_red = 1;
    rt_mesh_send(rt_sched->worker_id, &msg);
    CHECK(rt_receive(0, NULL, NULL, NULL).i == 42 && ran && !rt_is_alive(peer).i);
    return VUNIT;
}

static V snapshot_exit_tagger(V *env, V *args) {
    (void)env;
    CHECK(is_tag(rt_send(rt_self(), vi(42)), "Ok"));
    return args[0];
}

static int select_late_snapshot_message(V msg, V *env) {
    if (msg.kind != V_INT) return -1;
    if (msg.i == 7) env[0] = vb(true);
    return msg.i == 42 ? 0 : -1;
}

static V main_test_zero_timeout_signal_snapshot(V *env, V *args) {
    (void)env; (void)args;
    rt_trap_exit(closure(snapshot_exit_tagger, 0, NULL, 1));
    rt_deliver_exit_local(rt_sched->current, vi(7), false);

    V saw_old_signal = vb(false);
    int selected = 0;
    (void)rt_receive(0, select_late_snapshot_message, &saw_old_signal, &selected);
    CHECK(saw_old_signal.i);
    CHECK(selected == -1);
    CHECK(rt_receive(0, NULL, NULL, NULL).i == 7);
    CHECK(rt_receive(0, NULL, NULL, NULL).i == 42);
    return VUNIT;
}

// The first event's tagger sends to its own actor before it returns.
static V sending_tagger(V *env, V *args) {
    (void)env;
    if (args[0].i == 1) (void)rt_send(rt_self(), vi(10));
    return args[0];
}

static V drop_oldest_owner(V *env, V *args) {
    (void)env;
    InstarProc *self = rt_sched->current;
    RtSlot *slot = rt_slot_lookup_raw(self->creator_worker, self->local_slot_id);
    int64_t limit = args[0].i;
    V tagger = closure(sending_tagger, 0, NULL, 1);
    for (int64_t i = 1; i <= limit; i++)
        rt_queue_event(self, tagger, vi(i));
    rt_drain_signals(self);
    // The message was there before any event had one, so it is the oldest and made room.
    CHECK(self->user_q.len == limit && self->pending_events == 0);
    CHECK(rt_slot_read_mbox(slot, self->gen) == limit);
    for (int64_t i = 1; i <= limit; i++)
        CHECK(rt_receive(0, NULL, NULL, NULL).i == i);
    CHECK(rt_slot_read_mbox(slot, self->gen) == 0);
    CHECK(is_tag(rt_send(args[1], vi(limit)), "Ok"));
    return VUNIT;
}

static V main_test_tagger_sends_to_its_full_mailbox(V *env, V *args) {
    (void)env; (void)args;
    for (int64_t limit = 1; limit <= 3; limit++) {
        V owner_args[] = { vi(limit), rt_self() };
        (void)rev_spawn_pinned(0, limit, "DropOldest", 0, drop_oldest_owner, 2, owner_args);
        CHECK(rt_receive(5000, NULL, NULL, NULL).i == limit);
    }
    return VUNIT;
}

// Each item is a list of one text. Its length says nothing about the megabyte behind it.
static V main_test_long_items_end_the_turn(V *env, V *args) {
    (void)env; (void)args;
    enum { ITEMS = 8, LONG = 1 << 20 };
    V roots[] = { sequence(ITEMS + 1, NULL) };
    RT_GC_PUSH(frame, roots, 1);
    for (int i = 0; i <= ITEMS; i++) {
        char *text;
        V long_text = lm_text_sized(LONG, &text);
        memset(text, 'a', LONG);
        text[LONG - 1] = (char)('z' - i);
        lm_list_store(roots[0], i, sequence(1, &long_text));
    }
    V last = at(roots[0], ITEMS), items = roots[0];
    InstarProc *self = rt_sched->current;
    int64_t before = self->total_yields;
    (void)lm_list_sort(items, items);
    CHECK(self->total_yields - before >= ITEMS);
    before = self->total_yields;
    (void)instar_list_tally(1, &items);
    CHECK(self->total_yields - before >= ITEMS);
    before = self->total_yields;
    CHECK(B_List_contains(items, last).i);
    CHECK(self->total_yields - before >= ITEMS);
    // One comparison or one hash runs to its end, but then the turn is over.
    bool ok;
    instar_red = INSTAR_DEFAULT_REDUCTIONS;
    CHECK(!equal(at(items, 0), last) && instar_red <= 0);
    instar_red = INSTAR_DEFAULT_REDUCTIONS;
    CHECK(v_cmp(at(items, 0), last, &ok) > 0 && instar_red <= 0);
    instar_red = INSTAR_DEFAULT_REDUCTIONS;
    CHECK(v_hash(last, &ok) != 0 && instar_red <= 0);
    // Texts that differ at once are cheap, however long they are.
    instar_red = INSTAR_DEFAULT_REDUCTIONS;
    char *text;
    V other = lm_text_sized(LONG, &text);
    CHECK(!equal(other, at(last, 0)) && instar_red > INSTAR_DEFAULT_REDUCTIONS / 2);
    RT_GC_POP(frame);
    return VUNIT;
}

// Two(x, x) of Two(y, y) and so on: a small value that takes twice as long to read at each level.
static V shared_pairs(int levels) {
    V root = vi(1);
    RT_GC_PUSH(frame, &root, 1);
    while (levels-- > 0) {
        V pair[] = { root, root };
        root = tag("Two", 2, pair);
    }
    RT_GC_POP(frame);
    return root;
}

static bool g_compared_to_the_end;
static V compares_until_killed(V *env, V *args) {
    (void)env; (void)args;
    V roots[] = { shared_pairs(22), VUNIT };
    RT_GC_PUSH(frame, roots, 2);
    roots[1] = shared_pairs(22);
    (void)lm_same(roots[0], roots[1]);
    g_compared_to_the_end = true;
    RT_GC_POP(frame);
    return VUNIT;
}

static V main_test_one_long_comparison_takes_turns(V *env, V *args) {
    (void)env; (void)args;
    V roots[] = { shared_pairs(20), VUNIT, VUNIT };
    RT_GC_PUSH(frame, roots, 3);
    roots[1] = shared_pairs(20);
    V pair[] = { roots[0], roots[1] };
    roots[2] = sequence(2, pair);
    InstarProc *self = rt_sched->current;
    int64_t before = self->total_yields;
    CHECK(lm_same(roots[0], roots[1]) && self->total_yields - before >= 8);
    before = self->total_yields;
    (void)lm_list_sort(roots[2], roots[2]);
    CHECK(self->total_yields - before >= 8);
    before = self->total_yields;
    CHECK(size(instar_list_tally(1, &roots[2])) == 2 && self->total_yields - before >= 8);
    // A receive guard compares inside the mailbox scan, where no other actor may run.
    before = self->total_yields;
    CHECK(op("==", roots[0], roots[1]).i && !op("!=", roots[0], roots[1]).i);
    CHECK(self->total_yields == before && instar_red <= 0);
    g_compared_to_the_end = false;
    V pid = rev_spawn_pinned(0, 0, "Reject", 0, compares_until_killed, 0, NULL);
    rt_yield_slow();
    (void)rt_kill(pid);
    await_dead(pid);
    CHECK(!g_compared_to_the_end);
    RT_GC_POP(frame);
    return VUNIT;
}

static V dist_big_reply_actor(V *env, V *args) {
    (void)env; (void)args;
    for (;;) {
        V msg = rt_receive(-1, NULL, NULL, NULL);
        if (is_tag(msg, "Big")) {
            char *buf = NULL;
            V s = lm_text_sized(262144, &buf);
            memset(buf, 'd', 262144);
            rt_reply(at(msg, 0), s);
        } else if (is_tag(msg, "Stop")) {
            rt_stop();
        }
    }
}

static V dist_limited_caller(V *env, V *args) {
    (void)env;
    RtDistNode *na = (RtDistNode *)v_res_ptr(args[0]);
    V rpid = args[1];
    V report = args[2];
    int64_t keep_live = args[3].i;
    const char *schema = "type BigMsg { Big(Reply<String>), Stop }";

    // Create 320 KiB of dead garbage before the remote call.
    {
        char *buf = NULL;
        V dead = lm_text_sized(327680, &buf);
        memset(buf, 'g', 327680);
        (void)dead;
    }
    V live = VUNIT;
    if (keep_live > 0) {
        char *buf = NULL;
        live = lm_text_sized((size_t)keep_live, &buf);
        memset(buf, 'l', (size_t)keep_live);
    }
    V roots[2] = { live, report };
    RT_GC_PUSH(frame, roots, 2);
    V reply_slot = VUNIT;
    V res = rt_dist_call(na, rpid, schema, 0, tag("Big", 1, &reply_slot), 5000);
    int64_t got = (is_tag(res, "Ok") && size(res) >= 1) ? size(at(res, 0)) : -1;
    V out = tag("Got", 1, (V[]){ vi(got) });
    (void)rt_send(roots[1], out);
    RT_GC_POP(frame);
    rt_stop();
}

static V main_test_dist_call_memory_limit(V *env, V *args) {
    (void)env; (void)args;
    RtDistNode *na = rt_dist_node_create("lim_a", "tok_lim");
    RtDistNode *nb = rt_dist_node_create("lim_b", "tok_lim");
    CHECK(rt_dist_connect(na, nb, "tok_lim"));
    const char *schema = "type BigMsg { Big(Reply<String>), Stop }";

    V srv = rt_spawn(false, dist_big_reply_actor, 0, NULL);
    V rpid = rt_dist_export_pid(nb, srv, schema, 0);
    V self_pid = rt_self();
    V na_res = v_resource(0, na);

    // 1. 512 KiB caller with 320 KiB dead garbage + 256 KiB remote reply -> collects and succeeds.
    V c1_args[4] = { na_res, rpid, self_pid, vi(0) };
    V c1 = rev_spawn_pinned(0, 0, "Reject", 524288, dist_limited_caller, 4, c1_args);
    V m1 = rt_receive(5000, NULL, NULL, NULL);
    CHECK(is_tag(m1, "Got") && size(m1) == 1 && at(m1, 0).i == 262144);
    await_dead(c1);

    // 2. 512 KiB caller holding 320 KiB live + 256 KiB remote reply -> exits with OutOfMemory.
    V c2_args[4] = { na_res, rpid, self_pid, vi(327680) };
    V c2 = rev_spawn_pinned(0, 0, "Reject", 524288, dist_limited_caller, 4, c2_args);
    V mref = rt_monitor(c2, closure(down_tagger_fn, 0, NULL, 1));
    (void)mref;
    V down = rt_receive(5000, NULL, NULL, NULL);
    CHECK(is_tag(down, "Down") && is_tag(at(down, 0), "OutOfMemory"));

    (void)rt_send(srv, tag("Stop", 0, NULL));
    await_dead(srv);
    rt_dist_node_destroy(na);
    rt_dist_node_destroy(nb);
    return VUNIT;
}

static void run_case_shutdown_sweep(const char *label) {
    RtConfig cfg = {
        .virtual_clock = false,
        .reductions_per_slice = 200,
        .actor_stack_bytes = 64 * 1024,
        .workers = 4,
        .dirty_workers = 2,
        .dirty_queue_cap = 16,
        .max_inflight_copies = 2,
    };
    for (int attempt = 0; attempt < 12; attempt++) {
        g_rev26d_spin = attempt * 400;
        int rc = rt_run_with(main_test_review_shutdown_barrier_deadlock, &cfg);
        lm_cleanup();
        if (rc != 0) {
            fprintf(stderr, "FAIL test '%s' (attempt %d) exited with %d\n", label, attempt, rc);
            exit(1);
        }
    }
    g_tests_passed++;
    printf("  PASS  %s\n", label);
}

static void run_case_workers(const char *label, InstarFn fn, int workers) {
    RtConfig cfg = {
        .virtual_clock = false,
        .workers = workers,
        .dirty_workers = 2,
        .dirty_queue_cap = 16,
        .max_inflight_copies = 2,
    };
    int rc = rt_run_with(fn, &cfg);
    lm_cleanup();
    if (rc != 0) {
        fprintf(stderr, "FAIL test '%s' exited with %d\n", label, rc);
        exit(1);
    }
    g_tests_passed++;
    printf("  PASS  %s\n", label);
}

static void run_case(const char *label, InstarFn fn, bool vclock, int dirty_w, int dirty_cap) {
    RtConfig cfg = {
        .virtual_clock = vclock,
        .dirty_workers = dirty_w,
        .dirty_queue_cap = dirty_cap,
    };
    int rc = rt_run_with(fn, &cfg);
    lm_cleanup();
    if (rc != 0) {
        fprintf(stderr, "FAIL test '%s' exited with %d\n", label, rc);
        exit(1);
    }
    g_tests_passed++;
    printf("  PASS  %s\n", label);
}

static void run_case_sliced(const char *label, InstarFn fn, int32_t reds) {
    RtConfig cfg = {
        .virtual_clock = true,
        .dirty_workers = 2,
        .dirty_queue_cap = 16,
        .reductions_per_slice = reds,
    };
    int rc = rt_run_with(fn, &cfg);
    lm_cleanup();
    if (rc != 0) {
        fprintf(stderr, "FAIL test '%s' exited with %d\n", label, rc);
        exit(1);
    }
    g_tests_passed++;
    printf("  PASS  %s\n", label);
}

// ---------------------------------------------------------------------------
// Test 41: Random bytes come from the system or not at all
// ---------------------------------------------------------------------------
extern V instar_crypto_random_bytes(int n, V *args);
extern V instar_crypto_x25519_keypair(int n, V *args);
extern V instar_crypto_ed25519_keypair(int n, V *args);
extern V instar_net_accept(int n, V *args);
extern V instar_net_connect(int n, V *args);
extern V instar_net_read(int n, V *args);
extern V instar_net_read_exact(int n, V *args);
extern V instar_net_write(int n, V *args);
extern V instar_ws_send_text(int n, V *args);
extern V instar_ws_send_close(int n, V *args);

// One end is a socket of the runtime. The test plays the peer on the other, which it gets in `peer`.
static V net_test_slot(bool is_client_ws, int *peer) {
    int fds[2];
    char err[256];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    *peer = fds[1];
    int64_t h = net_alloc_slot(fds[0], false, is_client_ws, 0, err, sizeof(err));
    CHECK(h > 0);
    return vi(h);
}

static void net_test_done(V handle, int peer) {
    (void)instar_net_close(1, &handle);
    close(peer);
}

static void peer_sends(int peer, const void *bytes, size_t n) {
    CHECK(write(peer, bytes, n) == (ssize_t)n);
}

static bool err_is(V got, const char *msg) {
    return is_tag(got, "Err") && strcmp(str(at(got, 0)), msg) == 0;
}

#ifdef __linux__
// The runtime links against this one instead of the C library's.
static _Atomic int g_getrandom_mode; // 0 = normal, 1 = interrupted and short, 2 = failing
static _Atomic int g_getrandom_calls;
ssize_t getrandom(void *buf, size_t len, unsigned flags) {
    int call = atomic_fetch_add(&g_getrandom_calls, 1);
    int mode = atomic_load(&g_getrandom_mode);
    if (mode == 2) { errno = ENOSYS; return -1; }
    if (mode == 1 && call % 2 == 0) { errno = EINTR; return -1; }
    if (mode == 1 && len > 3) len = 3;
    return syscall(SYS_getrandom, buf, len, flags);
}

extern V instar_sys_rand_int(int n, V *args);
extern V instar_sys_rand_float(int n, V *args);
extern V instar_sys_rand_bool(int n, V *args);
extern V instar_sys_rand_bytes(int n, V *args);
extern V instar_sys_rand_shuffle(int n, V *args);

static V main_test_randomness_fails_closed(V *env, V *args) {
    (void)env; (void)args;
    int peer;
    V ws = net_test_slot(true, &peer);
    V send[2] = {ws, vs("hello")};
    uint8_t got[64];

    // Interrupted and short reads still fill the whole buffer.
    atomic_store(&g_getrandom_calls, 0);
    atomic_store(&g_getrandom_mode, 1);
    uint8_t some[32] = {0}, zero[8] = {0};
    CHECK(rt_csprng_fill(some, sizeof(some)));
    CHECK(atomic_load(&g_getrandom_calls) == 22);
    for (int i = 0; i < 32; i += 8) CHECK(memcmp(some + i, zero, 8) != 0);
    CHECK(is_tag(instar_ws_send_text(2, send), "Ok"));
    CHECK(read(peer, got, sizeof(got)) == 11 && got[0] == 0x81 && got[1] == (0x80 | 5));
    for (int i = 0; i < 5; i++) CHECK((got[6 + i] ^ got[2 + (i & 3)]) == "hello"[i]);

    // A client with no OS randomness must send neither a frame nor a handshake.
    atomic_store(&g_getrandom_mode, 2);
    CHECK(!rt_csprng_fill(some, sizeof(some)));
    V range[] = {vi(-5), vi(10)};
    V count = vi(32);
    V items = v_list(2, range);
    CHECK(err_is(instar_sys_rand_int(2, range), "random source unavailable"));
    CHECK(err_is(instar_sys_rand_float(0, NULL), "random source unavailable"));
    CHECK(err_is(instar_sys_rand_bool(0, NULL), "random source unavailable"));
    CHECK(err_is(instar_sys_rand_bytes(1, &count), "random source unavailable"));
    CHECK(err_is(instar_sys_rand_shuffle(1, &items), "random source unavailable"));
    CHECK(err_is(instar_ws_send_text(2, send), "csprng unavailable"));
    CHECK(recv(peer, got, sizeof(got), MSG_DONTWAIT) < 0);
    V url[3] = {vs("ws://127.0.0.1:1/"), B_Map_new(), vi(1000)};
    CHECK(err_is(instar_ws_connect(3, url), "csprng unavailable"));

    atomic_store(&g_getrandom_mode, 0);
    CHECK(is_tag(instar_ws_send_text(2, send), "Ok"));
    net_test_done(ws, peer);
    return VUNIT;
}
#endif

static V main_test_crypto_random_and_compare(V *env, V *args) {
    (void)env; (void)args;
    V random = instar_crypto_random_bytes(1, (V[]){vi(32)});
    CHECK(is_tag(random, "Ok") && v_bytes_len(at(random, 0)) == 32);

    const uint8_t same[] = {'a', 'b', 0}, different[] = {'a', 'c'};
    V ab = v_bytes(same, 2);
    CHECK(instar_crypto_secure_eq(2, (V[]){ab, v_bytes(same, 2)}).i == 1);
    CHECK(instar_crypto_secure_eq(2, (V[]){ab, v_bytes(same, sizeof(same))}).i == 0);
    CHECK(instar_crypto_secure_eq(2, (V[]){ab, v_bytes(different, sizeof(different))}).i == 0);

    V xpair = instar_crypto_x25519_keypair(0, NULL);
    CHECK(is_tag(xpair, "Ok") && v_bytes_len(at(xpair, 0)) == 64);
    const uint8_t *xbytes = v_bytes_ptr(at(xpair, 0));
    V xpublic = instar_crypto_x25519_public(1, (V[]){v_bytes(xbytes + 32, 32)});
    CHECK(is_tag(xpublic, "Ok") && equal(at(xpublic, 0), v_bytes(xbytes, 32)));

    V edpair = instar_crypto_ed25519_keypair(0, NULL);
    CHECK(is_tag(edpair, "Ok") && v_bytes_len(at(edpair, 0)) == 96);
    const uint8_t *edbytes = v_bytes_ptr(at(edpair, 0));
    V sig = instar_crypto_ed25519_sign(2, (V[]){v_bytes(edbytes + 32, 64), ab});
    CHECK(is_tag(sig, "Ok"));
    CHECK(instar_crypto_ed25519_verify(3, (V[]){v_bytes(edbytes, 32), ab, at(sig, 0)}).i == 1);
    return VUNIT;
}

// ---------------------------------------------------------------------------
// Test 42: Sockets keep their deadlines, and refused messages end the stream
// ---------------------------------------------------------------------------
static V main_test_net_deadlines(V *env, V *args) {
    (void)env; (void)args;
    enum { BIG = 4 << 20 };
    int peer;

    // The peer never reads. This used to block in send() for as long as the peer liked.
    V h = net_test_slot(false, &peer);
    RtNetSlot *s = net_acquire(h.i);
    uint8_t *big = (uint8_t *)calloc(1, BIG);
    int64_t start = rt_now_ms();
    CHECK(!net_write_all(s, big, BIG, net_make_deadline(100)));
    CHECK(rt_now_ms() - start < 5000);
    free(big);
    net_release(s);
    net_test_done(h, peer);

    // A read that times out leaves what came so far for the next one.
    h = net_test_slot(false, &peer);
    peer_sends(peer, "ab", 2);
    CHECK(err_is(instar_net_read_exact(3, (V[]){h, vi(4), vi(20)}), "timeout"));
    peer_sends(peer, "cd", 2);
    V got = instar_net_read_exact(3, (V[]){h, vi(4), vi(5000)});
    CHECK(is_tag(got, "Ok") && equal(at(at(got, 0), 0), v_bytes((const uint8_t *)"abcd", 4)));
    net_test_done(h, peer);

    // Listeners, connected sockets and accepted sockets are all non-blocking and close-on-exec,
    // and TCP writes to a peer that stops reading still respect their deadline.
    V l = at(instar_net_listen(2, (V[]){vs("127.0.0.1"), vi(0)}), 0);
    V port = at(instar_net_local_port(1, &l), 0);
    CHECK(is_tag(at(instar_net_accept(2, (V[]){l, vi(10)}), 0), "None"));
    V c = at(instar_net_connect(3, (V[]){vs("127.0.0.1"), port, vi(5000)}), 0);
    V a = at(at(instar_net_accept(2, (V[]){l, vi(5000)}), 0), 0);
    s = net_acquire(c.i);
    CHECK(s != NULL);
    big = (uint8_t *)calloc(1, BIG);
    start = rt_now_ms();
    CHECK(!net_write_all(s, big, BIG, net_make_deadline(100)));
    CHECK(rt_now_ms() - start < 5000);
    free(big);
    net_release(s);
    V all[3] = {l, c, a};
    for (int i = 0; i < 3; i++) {
        s = net_acquire(all[i].i);
        CHECK(s != NULL);
        CHECK((fcntl(s->fd, F_GETFL) & O_NONBLOCK) != 0);
        CHECK((fcntl(s->fd, F_GETFD) & FD_CLOEXEC) != 0);
        net_release(s);
        (void)instar_net_close(1, &all[i]);
    }
    return VUNIT;
}

extern V instar_http_send_response(int n, V *args);

static bool net_actor_parked(V pid) {
    V info = rt_sys_info(pid);
    CHECK(is_tag(info, "Some"));
    return strcmp(str(field(at(info, 0), "status")), "net_waiting") == 0;
}

static void await_net_park(V pid) {
    for (int i = 0; !net_actor_parked(pid); i++) {
        CHECK(i < 2000);
        rt_sleep(1);
    }
}

static V idle_net_actor(V *env, V *args) {
    (void)env;
    V input[2] = {args[0], vi(-1)};
    V result = args[1].i ? instar_ws_recv(2, input) : instar_http_read_request(2, input);
    CHECK(!err_is(result, "dirty pool overloaded"));
    return VUNIT;
}

static V netpoll_same_lane_actor(V *env, V *args) {
    (void)env;
    V result = instar_ws_recv(2, (V[]){args[0], vi(-1)});
    CHECK(is_tag(result, "Ok") && is_tag(at(result, 0), "WsText"));
    CHECK(strcmp(str(at(at(result, 0), 0)), "still readable") == 0);
    (void)rt_send(args[1], vi(1));
    return VUNIT;
}

static V netpoll_http_sql_actor(V *env, V *args) {
    (void)env;
    V acc = instar_net_accept(2, (V[]){args[0], vi(5000)});
    CHECK(is_tag(acc, "Ok") && is_tag(at(acc, 0), "Some"));
    V handle = at(at(acc, 0), 0);
    V req = instar_http_read_request(2, (V[]){handle, vi(5000)});
    CHECK(is_tag(req, "Ok") && is_tag(at(req, 0), "Some"));

    V db_result = instar_sql_open(1, (V[]){vs(":memory:")});
    CHECK(is_tag(db_result, "Ok"));
    V db = at(db_result, 0);
    V rows = instar_sql_query(3, (V[]){db, vs("SELECT 42 AS answer"), sequence(0, NULL)});
    CHECK(is_tag(rows, "Ok") && size(at(rows, 0)) == 1);
    CHECK(is_tag(instar_sql_close(1, &db), "Ok"));
    CHECK(is_tag(instar_http_send_response(5, (V[]){handle, vi(200), vs("text/plain"),
                                                   vs(""), vs("sqlite ok")}), "Ok"));
    (void)instar_net_close(1, &handle);
    return VUNIT;
}

static bool g_netpoll_shutdown_woke;

static V netpoll_shutdown_actor(V *env, V *args) {
    (void)env;
    rt_trap_exit(closure(trap_exit_tagger, 0, NULL, 1));
    V result = instar_http_read_request(2, (V[]){args[0], vi(-1)});
    CHECK(err_is(result, "socket read failed"));
    g_netpoll_shutdown_woke = true;
    return VUNIT;
}

static V main_test_netpoll_idle(V *env, V *args) {
    (void)env; (void)args;
    enum { CONNECTIONS = 260 };
    V handles[CONNECTIONS], peers[CONNECTIONS], pids[CONNECTIONS];
    int64_t dirty_before = rt_stat_dirty_ops();

    for (int i = 0; i < CONNECTIONS; i++) {
        bool ws = i % 2 == 0;
        int peer;
        handles[i] = net_test_slot(ws, &peer);
        char err[256];
        peers[i] = vi(net_alloc_slot(peer, false, false, 0, err, sizeof(err)));
        CHECK(peers[i].i > 0);
        pids[i] = rt_spawn(false, idle_net_actor, 2, (V[]){handles[i], vb(ws)});
    }
    // Both ends occupy runtime slots. This crosses the former 512-slot limit.
    for (int i = 0; i < CONNECTIONS; i++) await_net_park(pids[i]);
    CHECK(rt_stat_dirty_ops() == dirty_before);

    V empty = instar_net_read_exact(3, (V[]){handles[0], vi(0), vi(10)});
    CHECK(is_tag(empty, "Ok") && is_tag(at(empty, 0), "Some") && v_bytes_len(at(at(empty, 0), 0)) == 0);
    CHECK(is_tag(instar_ws_send_text(2, (V[]){handles[0], vs("outbound push")}), "Ok"));
    V pushed = instar_ws_recv(2, (V[]){peers[0], vi(1000)});
    CHECK(is_tag(pushed, "Ok") && is_tag(at(pushed, 0), "WsText"));
    CHECK(strcmp(str(at(at(pushed, 0), 0)), "outbound push") == 0);

    V listener = at(instar_net_listen(2, (V[]){vs("127.0.0.1"), vi(0)}), 0);
    V port = at(instar_net_local_port(1, &listener), 0);
    V server = rt_spawn(false, netpoll_http_sql_actor, 1, &listener);
    await_net_park(server);
    char url[80];
    snprintf(url, sizeof(url), "http://127.0.0.1:%lld/check", (long long)port.i);
    V response = instar_http_client_request(5, (V[]){vs("GET"), vs(url), B_Map_new(), vs(""), vi(5000)});
    CHECK(is_tag(response, "Ok"));
    V fields = at(at(response, 0), 0);
    bool served = false;
    for (int i = 0; i < size(fields); i += 2)
        if (strcmp(str(at(fields, i)), "body") == 0)
            served = strcmp(str(at(at(fields, i + 1), 0)), "sqlite ok") == 0;
    CHECK(served);
    await_dead(server);
    (void)instar_net_close(1, &listener);
    CHECK(rt_stat_dirty_rejected() == 0);

    // Kill first a queued reader, then the read-lane owner. The survivor must
    // acquire the lane and receive the next frame on the same socket.
    V queued = rt_spawn(false, idle_net_actor, 2, (V[]){handles[0], vb(true)});
    await_net_park(queued);
    V survivor = rt_spawn(false, netpoll_same_lane_actor, 2, (V[]){handles[0], rt_self()});
    await_net_park(survivor);
    rt_kill(queued);
    await_dead(queued);
    rt_kill(pids[0]);
    await_dead(pids[0]);
    CHECK(is_tag(instar_ws_send_text(2, (V[]){peers[0], vs("still readable")}), "Ok"));
    int selection = -1;
    V result = rt_receive(5000, NULL, NULL, &selection);
    CHECK(selection >= 0 && result.kind == V_INT && result.i == 1);
    await_dead(survivor);

    for (int i = 0; i < CONNECTIONS; i++) {
        (void)instar_net_close(1, &handles[i]);
        await_dead(pids[i]);
        CHECK(net_acquire(handles[i].i) == NULL);
        (void)instar_net_close(1, &peers[i]);
    }
    CHECK(rt_stat_dirty_rejected() == 0);

    // Leave a trapped actor and both ends alive for the runtime shutdown pass.
    int peer;
    V handle = net_test_slot(false, &peer);
    char err[256];
    CHECK(net_alloc_slot(peer, false, false, 0, err, sizeof(err)) > 0);
    CHECK(net_acquire(handles[CONNECTIONS - 1].i) == NULL);
    await_net_park(rt_spawn(false, netpoll_shutdown_actor, 1, &handle));
    return VUNIT;
}

static void run_netpoll_idle_case(void) {
    struct rlimit original;
    CHECK(getrlimit(RLIMIT_NOFILE, &original) == 0);
    if (original.rlim_cur < 640) {
        struct rlimit raised = original;
        raised.rlim_cur = 640;
        CHECK(setrlimit(RLIMIT_NOFILE, &raised) == 0);
    }
    run_case_workers("42c 260 idle HTTP/WS sockets, live HTTP + SQLite, kill and shutdown", main_test_netpoll_idle, 4);
    CHECK(g_netpoll_shutdown_woke && !rt_netpoll_has_pending());
    if (original.rlim_cur < 640) CHECK(setrlimit(RLIMIT_NOFILE, &original) == 0);
}

static V ws_next(V h) { return instar_ws_recv(2, (V[]){h, vi(1000)}); }

static V main_test_ws_framing(V *env, V *args) {
    (void)env; (void)args;
    int peer;
    V one = v_bytes((const uint8_t *)"A", 1);

    // Half a header, a timeout, then the rest: still the same frame.
    V h = net_test_slot(false, &peer);
    peer_sends(peer, "\x82", 1);
    CHECK(is_tag(at(instar_ws_recv(2, (V[]){h, vi(20)}), 0), "WsTimeout"));
    peer_sends(peer, "\x81\0\0\0\0A", 6);
    V got = ws_next(h);
    CHECK(is_tag(got, "Ok") && equal(at(at(got, 0), 0), one));
    net_test_done(h, peer);

    // What follows a refused header is payload. Whoever chose the payload must not get to send frames.
    static const struct { const char *bytes; size_t len; } refused[] = {
        {"\x82\x7f\0\0\0\0\x01\0\0\x01", 10}, // 16 MiB + 1
        {"\x82\x7f\x80\0\0\0\0\0\0\1", 10}, // top bit of a 64-bit length
        {"\x82\x7e\0\x01", 4},              // 1 in 16 bits
        {"\x82\x7f\0\0\0\0\0\0\xff\xff", 10}, // 65535 in 64 bits
        {"\xc2\x01", 2},                    // RSV1
        {"\x82\x81\0\0\0\0", 6},            // masked by a server
        {"\x83\x01", 2},                    // reserved opcode
        {"\x80\x01", 2},                    // continues nothing
        {"\x09\x01", 2},                    // fragmented ping
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        h = net_test_slot(true, &peer);
        peer_sends(peer, refused[i].bytes, refused[i].len);
        peer_sends(peer, "\x82\x01" "A", 3);
        CHECK(is_tag(ws_next(h), "Err"));
        CHECK(err_is(ws_next(h), RT_NET_ERR_READ_FAILED));
        net_test_done(h, peer);
    }

    // Individually valid fragments must also fit the reassembled message cap.
    h = net_test_slot(true, &peer);
    peer_sends(peer, "\x02\x01" "A" "\x80\x7f\0\0\0\0\x01\0\0\0", 13);
    CHECK(err_is(ws_next(h), "reassembled WebSocket message exceeds 16 MiB"));
    net_test_done(h, peer);

    // The longest lengths that fit the shorter forms are fine.
    h = net_test_slot(true, &peer);
    uint8_t frame[4 + 126] = {0x82, 0x7e, 0, 126};
    peer_sends(peer, frame, sizeof(frame));
    got = ws_next(h);
    CHECK(is_tag(got, "Ok") && size(at(at(got, 0), 0)) == 126);
    // Nothing counts after a close frame.
    peer_sends(peer, "\x88\0\x82\x01" "A", 5);
    CHECK(is_tag(at(ws_next(h), 0), "WsClosed"));
    CHECK(is_tag(at(ws_next(h), 0), "WsClosed"));
    static const int64_t bad_codes[] = {-1, 0, 999, 1005, 1006, 1015, 5000, 65536 + 1000};
    for (size_t i = 0; i < sizeof(bad_codes) / sizeof(bad_codes[0]); i++)
        CHECK(is_tag(instar_ws_send_close(2, (V[]){h, vi(bad_codes[i])}), "Err"));
    CHECK(is_tag(instar_ws_send_close(2, (V[]){h, vi(1000)}), "Ok"));
    net_test_done(h, peer);
    return VUNIT;
}

#ifdef __linux__
// ---------------------------------------------------------------------------
// Test 43: A Unix socket is private before anyone can connect, and a failed listen leaves no file
// ---------------------------------------------------------------------------
extern V instar_unix_listen(int n, V *args);
extern V instar_net_listen_unix(int n, V *args);

// The runtime links against these two instead of the C library's.
static _Atomic int g_listen_mode = -1; // permissions of the Unix socket when listen was called
static _Atomic bool g_listen_fails, g_chmod_fails;
int listen(int fd, int backlog) {
    struct sockaddr_un su = {0};
    socklen_t len = sizeof(su);
    struct stat st;
    if (getsockname(fd, (struct sockaddr *)&su, &len) == 0 && su.sun_family == AF_UNIX && stat(su.sun_path, &st) == 0)
        atomic_store(&g_listen_mode, (int)(st.st_mode & 0777));
    if (atomic_load(&g_listen_fails)) { errno = EADDRINUSE; return -1; }
    return (int)syscall(SYS_listen, fd, backlog);
}
int chmod(const char *path, mode_t mode) {
    if (atomic_load(&g_chmod_fails)) { errno = EPERM; return -1; }
    return (int)syscall(SYS_fchmodat, AT_FDCWD, path, mode);
}

static V main_test_unix_listen_private(V *env, V *args) {
    (void)env; (void)args;
    V (*const listens[])(int, V *) = {instar_unix_listen, instar_net_listen_unix};
    char dir[] = "/tmp/instar_listen_XXXXXX", path[64];
    CHECK(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/s", dir);
    mode_t old = umask(0);
    for (size_t i = 0; i < sizeof(listens) / sizeof(listens[0]); i++) {
        struct stat st;
        V arg = vs(path);
        atomic_store(&g_listen_mode, -1);
        V got = listens[i](1, &arg);
        CHECK(is_tag(got, "Ok"));
        CHECK(atomic_load(&g_listen_mode) == 0600);
        CHECK(stat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
        V h = at(got, 0);
        (void)instar_net_close(1, &h);
        (void)unlink(path);

        // Without its permissions the socket never listens.
        atomic_store(&g_listen_mode, -1);
        atomic_store(&g_chmod_fails, true);
        arg = vs(path);
        CHECK(is_tag(listens[i](1, &arg), "Err"));
        atomic_store(&g_chmod_fails, false);
        CHECK(atomic_load(&g_listen_mode) == -1);
        CHECK(lstat(path, &st) != 0 && errno == ENOENT);

        atomic_store(&g_listen_fails, true);
        arg = vs(path);
        CHECK(is_tag(listens[i](1, &arg), "Err"));
        atomic_store(&g_listen_fails, false);
        CHECK(lstat(path, &st) != 0 && errno == ENOENT);

        // A listener can be created with just one descriptor free.
        struct rlimit was, tight;
        int next = dup(0);
        CHECK(next >= 0 && close(next) == 0 && getrlimit(RLIMIT_NOFILE, &was) == 0);
        tight = was;
        tight.rlim_cur = (rlim_t)next + 1;
        CHECK(setrlimit(RLIMIT_NOFILE, &tight) == 0);
        atomic_store(&g_listen_mode, -1);
        arg = vs(path);
        got = listens[i](1, &arg);
        CHECK(setrlimit(RLIMIT_NOFILE, &was) == 0);
        CHECK(is_tag(got, "Ok") && atomic_load(&g_listen_mode) == 0600);
        h = at(got, 0);
        (void)instar_net_close(1, &h);
        CHECK(unlink(path) == 0);
    }
    umask(old);
    CHECK(rmdir(dir) == 0);
    return VUNIT;
}
#endif

int main(void) {
    printf("Instar Runtime C11 + ASM Acceptance Suite\n");
    run_case("01 mailbox & virtual-clock 30s idle reset", main_test_mailbox, true, 2, 16);
    run_case_workers("02 1-worker preemption (spinner, chunked eq, OOM)", main_test_preemption, 1);
    run_case("03 virtual-time call races, ties, late reply & 0ms", main_test_races, true, 2, 16);
    run_case("04 selective receive, defer, 0ms snapshot, flood & control lane", main_test_selective_and_bounded, true, 2, 16);
    run_case("05 links, monitors, demonitor flush & BEAM kill semantics", main_test_kill_and_demonitor, true, 2, 16);
    run_case("06 supervisor rollback, strategies, max_restarts & dynamic sup", main_test_supervisors, true, 2, 16);
    run_case("07 registry, ordered/hash table, heir transfer & capacity", main_test_registry_and_table, true, 2, 16);
    run_case("08 dirty FFI pool concurrency, saturation & FS I/O", main_test_dirty_pool, false, 1, 2);
    run_case("dirty FFI workers grow with concurrent demand", main_test_dirty_pool_grows_on_demand, false, 2, 4);
    run_case("09 GC root stress across 16 suspended actor stacks", main_test_gc_stress, true, 2, 16);
    run_case("empty objects consume major GC mark budget", main_test_empty_objects_consume_gc_budget, true, 2, 16);
    run_case("10 two-node distribution, hash-collision verify & split/reconnect", main_test_distribution, true, 2, 16);
    run_case("11 two-version hot code upgrade, closure pin & rollback", main_test_hot_upgrade, true, 2, 16);
    run_case("12 observability sys::processes, sys::info & bounded trace", main_test_observability, true, 2, 16);
    run_case("13 exact virtual-clock deadline ties & INT64_MAX saturation", main_test_deadline_ties_and_saturation, true, 2, 16);
    run_case("14 embedded NUL bytes & kill mid-dirty-FFI UAF safety", main_test_nul_and_dirty_kill, false, 2, 16);
    run_case("15 non-tail stack overflow isolates actor with stack too deep", main_test_stack_overflow, false, 2, 16);
    run_case("16a dirty FFI completion race with no active timers (real clock)", main_test_dirty_completion_no_false_deadlock, false, 4, 1024);
    run_case("16b dirty FFI completion race with no active timers (virtual clock)", main_test_dirty_completion_no_false_deadlock, true, 4, 1024);
    run_case("AES-256-GCM vector, tampering and dirty jobs", main_test_aes256_gcm, false, 2, 16);
    run_case("17 crypto RFC vectors (SHA2/HMAC/HKDF/ChaCha20-Poly1305/X25519/Ed25519)", main_test_crypto_rfcs, false, 2, 16);
    run_case("18 sql WAL, params, transactions, readonly, close & C-ABI driver", main_test_sql_runtime, false, 2, 16);
    run_case("ETF and Phoenix frame size limits", main_test_etf_limits, false, 2, 16);
    run_case("19 net ETF v131, listener close wakeup & RFC 6455 WS binary", main_test_net_and_etf, false, 4, 32);
    run_case("20 generic monitored async tasks (fast, crash isolation, timeout)", main_test_tasks, false, 2, 16);
    run_case("cancel a parked timer and isolate the replacement PID", main_test_timer_cancel_and_pid_reuse, true, 2, 16);
    run_case("22 zero root-heap child exit growth & table overwrite GC", main_test_child_exit_zero_root_leak_and_table_gc, true, 2, 16);
    run_case_sliced("23 sliced cross-actor copy fairness, mid-copy target GC & abort safety", main_test_sliced_copy_fairness_gc_and_abort, 200);
    run_case_sliced("24 global in-flight sliced-copy cap, DFS work depth & waiter abort safety", main_test_sliced_copy_cap_dfs_and_wait_aborts, 200);
    run_case_sliced("copy finishing at the slice boundary skips the permit queue", main_test_copy_finishes_at_slice_boundary, 200);
    run_case_workers("25a lock-free round-robin 4-worker boxes, SPSC mesh, transit splice & heavy-ctx cap", main_test_multi_worker_mesh, 4);
    run_case_workers("25b lock-free round-robin 8-worker boxes, SPSC mesh, transit splice & heavy-ctx cap", main_test_multi_worker_mesh, 8);
    run_case_workers("26a review regressions: Table/Registry OOM, g_sys_mu exit, RtSlot gen_mbox & RtCallSlot CAS", main_test_review_deadlocks_and_slot_races, 8);
    run_case_workers("26b review regressions: RtMonitor recycle, foreign outcome_heap GC, nested call, timers & ext_inbox", main_test_review_gc_monitors_and_races, 4);
    run_case_workers("26c review regressions: shutdown cooperative spawn to unstarted worker & lazy worker join", main_test_review_shutdown_spawn_and_join, 4);
    run_case_shutdown_sweep("26d review regressions: shutdown barrier >512 outbox spill to unstarted worker");
    run_case_workers("26e review regressions: bundled RtTraceBuf resize storm, rt_link slot reuse & foreign demonitor", main_test_review_trace_resize_and_link_guards, 4);
    run_case_workers("27 drain_stall: late monitor, actor heap limit & pong 111", main_test_drain_stall, 4);
    run_case_workers("28 heap_bytes_drift: monitor churn & cross-worker node-down", main_test_heap_bytes_drift, 4);
    run_case_workers("29 delegated replies detach the original target's call watch", main_test_delegated_reply_watch, 4);
    run_case("30 exhausted PID generations retire the slot", main_test_pid_generation_exhaustion, true, 2, 16);
    run_case("31 inbox service resumes the actor within its slice", main_test_inbox_resume_order, true, 2, 16);
    run_case("zero-timeout receive excludes messages sent by pending taggers", main_test_zero_timeout_signal_snapshot, true, 2, 16);
    run_case("32 remote PIDs, calls and payload checks outlive their node", main_test_distribution_lifetimes, true, 2, 16);
    run_case("33 code versions are unique and modules outlive their handle", main_test_code_module_lifetimes, true, 2, 16);
    run_case("34 a node forgets removed and finished monitors", main_test_distribution_monitors, true, 2, 16);
    run_case_workers("35 two workers destroy connected nodes at once", main_test_distribution_destroy_race, 4);
    run_case("36 what an actor holds is cleaned up once, however it leaves", main_test_held_resources, false, 2, 16);
    run_case("37 a tagger that sends to its own full mailbox drops the oldest message", main_test_tagger_sends_to_its_full_mailbox, true, 2, 16);
    run_case("38 sorting, counting, finding and comparing long items end the turn", main_test_long_items_end_the_turn, true, 2, 16);
    run_case("39 one long comparison gives turns and can be killed", main_test_one_long_comparison_takes_turns, true, 2, 16);
    run_case("40 dist call under memory limit collects garbage and rejects over-limit reply", main_test_dist_call_memory_limit, false, 2, 16);
#ifdef __linux__
    run_case("41a WebSockets send nothing without OS randomness", main_test_randomness_fails_closed, false, 2, 16);
#endif
    run_case("41b crypto randomness, key generation and equality", main_test_crypto_random_and_compare, false, 2, 16);
    run_case("42a socket reads, writes and accepts keep their deadlines", main_test_net_deadlines, false, 2, 16);
    run_case("42b refused WebSocket frames end the stream", main_test_ws_framing, false, 2, 16);
    run_netpoll_idle_case();
#ifdef __linux__
    run_case("43 a unix socket is private before it listens, and a failed listen leaves no file", main_test_unix_listen_private, false, 2, 16);
#endif
    if (getenv("INSTAR_TEST_HTTPS_PORT"))
        run_case("44 verified HTTPS, chunked JSON and TLS deadlines", main_test_https_client, false, 2, 16);
    printf("ALL %d RUNTIME ACCEPTANCE TESTS PASSED.\n", g_tests_passed);
    return 0;
}

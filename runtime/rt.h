#ifndef INSTAR_RT_H
#define INSTAR_RT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../value.h"

#ifdef __cplusplus
extern "C" {
#endif

// Default per-dispatch reduction budget (Instar 0.1 spec §7).
#define INSTAR_DEFAULT_REDUCTIONS 4000
#define INSTAR_DEFAULT_MAILBOX_LIMIT 65536
#define INSTAR_DEFAULT_ACTOR_STACK (256 * 1024)
#define INSTAR_DEFAULT_MAIN_STACK  (4 * 1024 * 1024)
#define INSTAR_DEFAULT_MAX_INFLIGHT_COPIES 2

// Fast-path inline reduction counter checked at loops, non-leaf entries,
// actor transitions, and straight-line stretches > 128 IR ops.
#define instar_red lm_thread.reductions
#define instar_stack_low lm_thread.stack_low
void rt_yield_slow(void);
void rt_next_turn(void);
_Noreturn void rt_stack_overflow(void);

static inline void rt_poll(void) {
    if (--instar_red <= 0) {
        rt_yield_slow();
    }
}

// For C code that works long on values. The turn may end here, and then the actor is held to
// max_heap_bytes, which can collect its heap. So the caller roots every value it still needs.
static inline void rt_charge(int32_t cost) {
    instar_red -= cost;
    if (instar_red <= 0) {
        rt_next_turn();
    }
}

// Like rt_charge, and frees `memory`, which may be NULL, if the actor ends before this returns.
void rt_charge_holding(int32_t cost, void *memory);

// Fast-path inline stack headroom check before non-tail calls / function entry.
// Terminates ONLY the active actor with ExitReason::Panic("stack too deep") before hitting
// the hardware guard page. Reads the exact hardware SP (bottom of current frame,
// immune to ASan fake stacks).
static inline void rt_check_stack(size_t reserve) {
    uintptr_t low = instar_stack_low;
    if (low) {
        uintptr_t cur = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
        __asm__ volatile("mov %0, sp" : "=r"(cur));
#elif defined(__x86_64__)
        __asm__ volatile("mov %%rsp, %0" : "=r"(cur));
#else
        cur = (uintptr_t)__builtin_frame_address(0);
#endif
        if (cur <= low || (cur - low) < reserve) {
            rt_stack_overflow();
        }
    }
}

// Runtime configuration (all zero fields use defaults).
typedef struct RtConfig {
    size_t actor_stack_bytes;      // default 256 KiB
    size_t main_stack_bytes;       // default 4 MiB
    int64_t default_mailbox_limit; // default 65,536 (0 = unbounded)
    int32_t reductions_per_slice;  // default 4,000
    bool virtual_clock;            // deterministic virtual time for tests
    int dirty_workers;             // default 2 * ncpu (clamped 2..32)
    int dirty_queue_cap;           // default 1024
    int trace_cap;                 // default 0 (off) or bounded ring cap
    int max_inflight_copies;       // default 2 (global cap on concurrent sliced copies)
    int workers;                   // default 0 (auto: 1 on virtual_clock, else INSTAR_WORKERS / ncpu)
} RtConfig;

// Core runtime lifecycle.
int rt_run(V (*main_fn)(V *, V *));
int rt_run_with(V (*main_fn)(V *, V *), const RtConfig *cfg);
void rt_set_args(int argc, char **argv);
int rt_worker_count(void);
int rt_current_worker_id(void);

// Actor spawning & receive.
V rt_spawn(bool link, InstarFn body, int n, V *args);
V rt_spawn_with(bool link, V opts, InstarFn body, int n, V *args);

// Selective or fast-path receive:
//   timeout_ms < 0  : no after clause (block until matched)
//   timeout_ms == 0 : after 0ms (snapshot scan only, never park)
//   timeout_ms > 0  : monotonic deadline now + timeout_ms
//   select_fn == NULL : exhaustive unguarded O(1) head pop (*selected = 0)
//   select_fn != NULL : returns arm >= 0 on match, -1 to defer
// On timeout, returns VUNIT and sets *selected = -1.
V rt_receive(int64_t timeout_ms, int (*select_fn)(V msg, V *env), V *env, int *selected);

// Precise GC root walker: marks every alive actor's lm_top stack, spawn args,
// mailboxes, deferred save queues, control lanes, pending signals, active calls,
// monitor/trap_exit closures, supervisors, registries, tables, and extension state.
void rt_roots(void);
void rt_current_roots(void);

// Actor execution context & failure hooks (for value.c's lm_fail / alloc).
bool rt_in_actor(void);
_Noreturn void rt_panic(const char *msg);
_Noreturn void rt_panic_at(const char *msg, const char *function);
_Noreturn void rt_panic_value(V message, const char *function);
#if defined(INSTAR_ENTRY_H)
// These names are string literals with the lifetime of the executable.
int rt_run_named(InstarFn main_fn, const char *name);
V rt_spawn_named(bool link, InstarFn body, const char *name, int n, V *args);
V rt_spawn_with_named(bool link, V opts, InstarFn body, const char *name, int n, V *args);
#define rt_run(body) rt_run_named((body), #body)
#define rt_spawn(link, body, ...) rt_spawn_named((link), (body), #body, __VA_ARGS__)
#define rt_spawn_with(link, opts, body, ...) rt_spawn_with_named((link), (opts), (body), #body, __VA_ARGS__)
#endif
_Noreturn void rt_oom(void);
_Noreturn void rt_stop(void);
_Noreturn void rt_stop_reason(V reason);
void rt_charge_bytes(int64_t delta);
// The actor keeps what it was started with in its own state now, so that it can also drop it.
void rt_args_taken(const V *args);
void rt_charge_actor(void *actor, int64_t delta); // the one that runs, see lm_heap_set_owner
void rt_check_limit_at_poll(void);
void rt_table_retain(void *ptr);
void rt_table_release(void *ptr);
uint64_t rt_current_pid_raw(void);
void rt_uncharge_pid_bytes(uint64_t packed_pid, int64_t bytes);

// Direct C API for runtime primitives.
V rt_send(V pid, V msg);
bool instar_ffi_send_raw(uint64_t pid, V message);
V rt_call(V pid, V msg_or_builder, int64_t timeout_ms);
V rt_call_forever(V pid, V msg_or_builder);
bool rt_reply_pending(V tok);
V rt_reply(V tok, V val);
V rt_self(void);
V rt_any(V pid);
V rt_link(V pid);
V rt_unlink(V pid);
V rt_monitor(V target, V tagger_fn);
V rt_demonitor(V mon_ref);
V rt_trap_exit(V tagger_fn);
V rt_kill(V target);
V rt_exit(V target, V reason);
V rt_is_alive(V target);
V rt_sleep(int64_t ms);

// Supervisors, Registry, Table (typed ETS), and Observability.
V rt_supervisor_start(V opts, V children);
V rt_supervisor_stop(V sup_pid);
V rt_dynsup_start(int64_t max_restarts, int64_t within_ms);
V rt_dynsup_start_child(V sup_pid, V factory_fn);
V rt_registry_new(V name);
V rt_registry_register(V reg, V key, V pid);
V rt_registry_lookup(V reg, V key);
V rt_registry_unregister(V reg, V key);
V rt_registry_list(V reg);
V rt_registry_match_prefix(V reg, V prefix);
V rt_table_new(V opts);
V rt_table_get(V tbl, V key);
V rt_table_put(V tbl, V key, V val);
V rt_table_delete(V tbl, V key);
V rt_table_update_counter(V tbl, V key, int64_t delta);
V rt_table_len(V tbl);
V rt_table_keys(V tbl);
V rt_table_range(V tbl, V lo, V hi);
V rt_table_scan_prefix(V tbl, V prefix);
V rt_sys_processes(void);
V rt_sys_info(V pid);
V rt_sys_workers(void);
void rt_trace_enable(bool on, int cap);
V rt_trace_drain(int64_t *dropped_out);
void rt_copy_stats(int *inflight_out, int *peak_out, int *waiting_out);

int64_t rt_now_ms(void);

// What the compiler calls these by, see value/builtins.inc. A method on a Table or a Registry has
// the type in its name.
static inline V B_send(V pid, V msg) { return rt_send(pid, msg); }
static inline V B_self(void) { return rt_self(); }
static inline V B_any(V pid) { return rt_any(pid); }
static inline V B_link(V pid) { return rt_link(pid); }
static inline V B_unlink(V pid) { return rt_unlink(pid); }
static inline V B_monitor(V pid, V tagger) { return rt_monitor(pid, tagger); }
static inline V B_demonitor(V monitor) { return rt_demonitor(monitor); }
static inline V B_trap_exit(V tagger) { return rt_trap_exit(tagger); }
static inline V B_kill(V pid) { return rt_kill(pid); }
static inline V B_exit(V pid, V reason) { return rt_exit(pid, reason); }
static inline V B_is_alive(V pid) { return rt_is_alive(pid); }
static inline V B_sleep(V time) { return rt_sleep(time.i); }
static inline V B_time_now_ms(void) { return vi(rt_now_ms()); }
static inline V B_Supervisor_start(V opts, V children) { return rt_supervisor_start(opts, children); }
static inline V B_Supervisor_stop(V sup) { return rt_supervisor_stop(sup); }
static inline V B_DynamicSupervisor_start(V restarts, V within) { return rt_dynsup_start(restarts.i, within.i); }
static inline V B_DynamicSupervisor_start_child(V sup, V start) { return rt_dynsup_start_child(sup, start); }
static inline V B_Registry_new(V name) { return rt_registry_new(name); }
static inline V B_Registry_lookup(V reg, V key) { return rt_registry_lookup(reg, key); }
static inline V B_register(V reg, V key, V pid) { return rt_registry_register(reg, key, pid); }
static inline V B_unregister(V reg, V key) { return rt_registry_unregister(reg, key); }
static inline V B_list(V reg) { return rt_registry_list(reg); }
static inline V B_match_prefix(V reg, V prefix) { return rt_registry_match_prefix(reg, prefix); }
static inline V B_Table_new(V opts) { return rt_table_new(opts); }
static inline V B_Table_get(V table, V key) { return rt_table_get(table, key); }
static inline V B_Table_put(V table, V key, V val) { return rt_table_put(table, key, val); }
static inline V B_Table_len(V table) { return rt_table_len(table); }
static inline V B_delete(V table, V key) { return rt_table_delete(table, key); }
static inline V B_update_counter(V table, V key, V by) { return rt_table_update_counter(table, key, by.i); }
static inline V B_keys(V table) { return rt_table_keys(table); }
static inline V B_range(V table, V from, V to) { return rt_table_range(table, from, to); }
static inline V B_scan_prefix(V table, V prefix) { return rt_table_scan_prefix(table, prefix); }
static inline V B_sys_workers(void) { return rt_sys_workers(); }
static inline V B_sys_processes(void) { return rt_sys_processes(); }
static inline V B_sys_info(V pid) { return rt_sys_info(pid); }
V B_ChildSpec_permanent(V id, V start);
V B_ChildSpec_transient(V id, V start);
V B_ChildSpec_temporary(V id, V start);
V B_args(void);
V B_eprint(V v);
V B_env_get(V name);
V B_os_cwd(void);
V B_os_capture(V command, V args);
V B_fs_read_file(V path);
V B_fs_write_file(V path, V text);
V B_fs_list_dir(V path);
V B_fs_mkdir_all(V path);
V B_fs_exists(V path);
V B_fs_is_dir(V path);

// Chunked reduction-charged deep equality helper (16 KiB / 256 B budget).
bool rt_equal_chunked(V a, V b);

// Dirty / Blocking FFI pool (runs work on 2*ncpu pthreads, parking only caller).
// Returns true if admitted and completed, false on overload (queue full).
bool rt_dirty_run(void (*fn)(void *ud), void *ud);

// Virtual clock & runtime introspection/metrics (for deterministic tests & benchmarks).
void rt_vclock_advance(int64_t delta_ms);
void rt_vclock_set(int64_t ms);
int64_t rt_stat_yields(void);
int64_t rt_stat_reductions(void);
int64_t rt_stat_switches(void);
int64_t rt_stat_live_procs(void);
int64_t rt_stat_dirty_ops(void);
int64_t rt_stat_dirty_rejected(void);

// ---------------------------------------------------------------------------
// Extension Profile A: Two-Node Distribution & Canonical Schema Verification
// ---------------------------------------------------------------------------
typedef struct RtDistNode RtDistNode;

RtDistNode *rt_dist_node_create(const char *name, const char *auth_token);
void rt_dist_node_destroy(RtDistNode *node);
bool rt_dist_connect(RtDistNode *a, RtDistNode *b, const char *auth_token);
void rt_dist_disconnect(RtDistNode *a, RtDistNode *b);
uint64_t rt_dist_incarnation(RtDistNode *node);

// Register a local actor PID on a node under a canonical protocol schema string.
// schema_hash_override == 0 computes FNV-1a 64-bit hash; nonzero forces a
// specific hash to test collision detection with full canonical schema verify.
V rt_dist_export_pid(RtDistNode *node, V local_pid, const char *canonical_schema, uint64_t schema_hash_override);
V rt_dist_send(RtDistNode *from_node, V remote_pid, const char *sender_schema, uint64_t sender_hash_override, V msg);
V rt_dist_call(RtDistNode *from_node, V remote_pid, const char *sender_schema, uint64_t sender_hash_override, V msg_or_builder, int64_t timeout_ms);
V rt_dist_monitor(RtDistNode *from_node, V remote_pid, V tagger_fn);
int rt_dist_schema_cache_len(RtDistNode *node, RtDistNode *peer);

// ---------------------------------------------------------------------------
// Extension Profile B: Two-Version Compiled Hot Code Upgrade
// ---------------------------------------------------------------------------
typedef struct RtCodeModule RtCodeModule;
typedef V (*RtUpgradeFn)(V old_state, bool *ok_out);

RtCodeModule *rt_code_module_create(const char *name, int version, InstarFn handler);
void rt_code_module_destroy(RtCodeModule *mod);
// Stage a new version with a pure migration function. Fails with
// Err(PreviousVersionStillPinned(pids)) if 2 versions are already pinned, and with
// Err(VersionAlreadyLoaded) if a loaded version has this number.
V rt_code_load_version(RtCodeModule *mod, int new_version, InstarFn new_handler, RtUpgradeFn migrate_fn);
// Pin/unpin a closure or actor reference to a specific version.
uint64_t rt_code_pin_closure(RtCodeModule *mod, int version);
void rt_code_unpin_closure(RtCodeModule *mod, uint64_t pin_id);
// Spawn an actor bound to a versioned module (state upgraded cleanly at empty-stack transitions).
V rt_code_spawn(RtCodeModule *mod, V init_state);
int rt_code_active_versions(RtCodeModule *mod);
int rt_code_version_refcount(RtCodeModule *mod, int version);

// Runtime resource subkinds stored in V_RESOURCE.
enum {
    RT_RES_MONITOR = 1,
    RT_RES_TABLE = 2,
    RT_RES_REGISTRY = 3,
    RT_RES_DIST_PID = 4,
    RT_RES_CODE_MOD = 5,
    RT_RES_SUP_HANDLE = 6,
    RT_RES_WEAK_REF = 7,
};

#ifdef __cplusplus
}
#endif

#endif // INSTAR_RT_H

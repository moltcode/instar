#ifndef INSTAR_RT_INTERNAL_H
#define INSTAR_RT_INTERNAL_H
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "rt.h"
#define rt_panic(message) rt_panic_at((message), __func__)
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

static inline void rt_notify_pipe(int fd) {
    char byte = 1;
    ssize_t ignored = write(fd, &byte, sizeof byte);
    (void)ignored;
}

// Context struct matching ctx_arm64.S / ctx_x86_64.S exact layouts.
#if defined(__aarch64__) || defined(_M_ARM64)
typedef struct __attribute__((aligned(16))) InstarCtx {
    uint64_t x19, x20;   // 0x00
    uint64_t x21, x22;   // 0x10
    uint64_t x23, x24;   // 0x20
    uint64_t x25, x26;   // 0x30
    uint64_t x27, x28;   // 0x40
    uint64_t fp,  lr;    // 0x50
    uint64_t sp,  pad;   // 0x60
    uint64_t d8,  d9;    // 0x70
    uint64_t d10, d11;   // 0x80
    uint64_t d12, d13;   // 0x90
    uint64_t d14, d15;   // 0xA0
} InstarCtx;
#elif defined(__x86_64__)
typedef struct __attribute__((aligned(16))) InstarCtx {
    uint64_t rbx; // 0x00
    uint64_t rbp; // 0x08
    uint64_t r12; // 0x10
    uint64_t r13; // 0x18
    uint64_t r14; // 0x20
    uint64_t r15; // 0x28
    uint64_t rsp; // 0x30
    uint64_t rip; // 0x38
} InstarCtx;
#else
#error "Unsupported architecture for Instar coroutine context switch"
#endif

_Static_assert(sizeof(uintptr_t) == 8, "Instar runtime requires 64-bit pointers");

extern void instar_ctx_switch(InstarCtx *from, const InstarCtx *to);
extern void instar_ctx_trampoline(void);

#define RT_MAX_WORKERS 64
#define RT_SLOT_L1_CAP 256U
#define RT_SLOT_L2_CAP 256U
#define RT_SLOT_CHUNK_SHIFT 8U
#define RT_SLOT_CHUNK_SIZE  (1U << RT_SLOT_CHUNK_SHIFT)
#define RT_SLOT_CHUNK_MASK  (RT_SLOT_CHUNK_SIZE - 1U)
#define RT_PID_GEN_MAX 0xFFFFFFU

// Chunked call and monitor pools (pointer-stable, 256 per chunk, up to 16M per worker)
#define RT_POOL_L1_CAP 256U
#define RT_POOL_L2_CAP 256U
#define RT_POOL_CHUNK_SHIFT 8U
#define RT_POOL_CHUNK_SIZE  (1U << RT_POOL_CHUNK_SHIFT)
#define RT_POOL_CHUNK_MASK  (RT_POOL_CHUNK_SIZE - 1U)

// Lock-free SPSC inter-worker ring capacity (512 * 64 B = 32 KiB per active pair)
#define RT_SPSC_RING_CAP  512U
#define RT_SPSC_RING_MASK (RT_SPSC_RING_CAP - 1U)
#define RT_OUTBOX_BACKPRESSURE 512U

// Lock-free copy-permit ticket ring (65,536 slots in 256 lazy chunks of 256)
#define RT_GATE_CHUNKS     256U
#define RT_GATE_CHUNK_SIZE 256U
#define RT_GATE_RING_CAP   (RT_GATE_CHUNKS * RT_GATE_CHUNK_SIZE)
#define RT_GATE_RING_MASK  (RT_GATE_RING_CAP - 1U)

typedef enum {
    RT_OVERFLOW_REJECT = 0,
    RT_OVERFLOW_DROP_OLDEST = 1,
    RT_OVERFLOW_KILL_ACTOR = 2,
    RT_OVERFLOW_UNBOUNDED = 3,
} RtOverflowMode;

typedef enum {
    PROC_RUNNABLE = 0,
    PROC_RUNNING = 1,
    PROC_WAITING = 2,
    PROC_CALL_WAITING = 3,
    PROC_SLEEPING = 4,
    PROC_DIRTY_WAITING = 5,
    PROC_EXITING = 6,
    PROC_DEAD = 7,
    PROC_COPY_WAITING = 8,
    PROC_NET_WAITING = 9,
} RtProcState;

typedef struct InstarProc InstarProc;
typedef struct RtSched RtSched;
typedef struct RtEngine RtEngine;
typedef struct RtMsgNode RtMsgNode;
typedef struct RtSignalNode RtSignalNode;
typedef struct RtCallSlot RtCallSlot;
typedef struct RtCallWatchNode RtCallWatchNode;
typedef struct RtMonitor RtMonitor;
typedef struct RtMonInNode RtMonInNode;
typedef struct RtDistRemoteMon RtDistRemoteMon;
typedef struct RtExitHook RtExitHook;
typedef struct RtTimer RtTimer;
typedef struct RtTable RtTable;
typedef struct RtRegistry RtRegistry;
typedef struct SupState SupState;
typedef struct RtSysEvent RtSysEvent;

struct RtMsgNode {
    V msg;
    uint64_t seq;
    uint64_t skipped_in_gen;
    uint64_t mon_id; // nonzero for monitor Down messages (enables demonitor flush)
    RtMsgNode *prev;
    RtMsgNode *next;
};

typedef struct RtMsgQueue {
    RtMsgNode *head;
    RtMsgNode *tail;
    int64_t len;
} RtMsgQueue;

struct RtSignalNode {
    V tagger;
    V reason;
    uint64_t seq;
    uint64_t mon_id;
    RtSignalNode *next;
};

typedef enum {
    CALL_INACTIVE = 0,
    CALL_OPEN = 1,
    CALL_CLAIMING = 2,
    CALL_REPLIED = 3,
    CALL_EXITED = 4,
    CALL_TIMEDOUT = 5,
    CALL_NETDOWN = 6,
    CALL_NOPROC = 7,
} RtCallState;

static inline uint64_t rt_call_pack_gs(uint32_t gen, RtCallState st) {
    return ((uint64_t)gen << 8) | (uint64_t)(st & 0xFFU);
}

struct RtCallSlot {
    uint32_t idx;
    uint32_t gen;
    uint32_t next_free;
    uint16_t caller_worker;
    _Atomic bool has_deadline;
    _Atomic int64_t deadline_ms;
    _Atomic uint64_t caller_pid;
    _Atomic uint64_t target_pid;
    _Atomic uint64_t gen_state; // ((uint64_t)gen << 8) | RtCallState
    V reply_val;
    V exit_reason;
    LmHeap *outcome_heap;       // non-NULL when cross-worker transit heap holds reply/exit val
    RtCallSlot *prev_active;    // caller-local stack link for nested calls inside builders
};

struct RtCallWatchNode {
    uintptr_t tok_packed;
    uint64_t caller_pid;
    RtCallWatchNode *prev;
    RtCallWatchNode *next;
};

struct RtMonitor {
    uint32_t idx;
    uint32_t gen;
    uint32_t next_free;
    uint16_t watcher_worker;
    bool active;
    uint64_t id;
    uint64_t watcher_pid;
    uint64_t target_pid;
    V tagger;
    RtMonitor *w_prev, *w_next;
    RtDistRemoteMon *remote; // set while a node disconnect can fire this monitor
};

struct RtMonInNode {
    uint64_t watcher_pid;
    uint64_t mon_id;
    RtMonInNode *prev;
    RtMonInNode *next;
};

typedef struct RtLinkNode {
    uint64_t peer_pid;
    bool to_child; // held by a supervisor, which hears about the child from its monitor instead
    struct RtLinkNode *prev;
    struct RtLinkNode *next;
} RtLinkNode;

typedef void (*RtExitHookFn)(void *ud, V exiting_pid, V reason);

struct RtExitHook {
    uint64_t hook_id;
    RtExitHookFn fn;
    void *ud;
    RtExitHook *prev;
    RtExitHook *next;
};

struct RtTimer {
    int64_t deadline_ms;
    uint64_t seq;
    InstarProc *proc;
    int heap_idx; // -1 if not in heap
    bool active;
};

// Stack-allocated intrusive node rooting an in-flight same-worker sliced message copy
// inside target's GC root set across sender yields (0 heap bytes; detached on target exit).
typedef struct RtIncomingCopy {
    V root;
    InstarProc *target;
    InstarProc *sender;
    struct RtIncomingCopy *prev;
    struct RtIncomingCopy *next;
} RtIncomingCopy;

typedef void (*RtDirtyCleanupFn)(void *ud);
typedef struct {
    RtDirtyCleanupFn cleanup;
    void *ud;
} RtHeld;

struct InstarProc {
    InstarCtx ctx;
    void *stack_base;
    size_t stack_size;
    uintptr_t stack_low; // lowest usable stack byte (above guard page if mmap)
    bool stack_is_mmap;

    // Identity: packed = (node<<48) | (gen<<24) | ((creator_w << idx_bits) | local_idx)
    uint16_t creator_worker;
    uint16_t home_worker;
    uint32_t local_slot_id;
    uint32_t gen;
    uint64_t packed_pid;

    RtProcState state;
    bool is_root;
    bool home_attached;

    // Saved GC frame chain and isolated per-actor heap from value.h
    LmFrame *saved_lm_top;
    LmHeap *heap;
    bool has_ext_roots;

    // Entry function & spawn arguments
    InstarFn entry_fn;
    const char *entry_name;
    bool panic_reported;
    V *spawn_args;
    int spawn_argc;
    bool entry_is_closure;
    V entry_closure;

    // Scheduling & accounting
    int32_t saved_red;
    int64_t total_reductions;
    int64_t total_yields;
    int64_t heap_bytes;
    int64_t synced_table_bytes;
    int64_t max_heap_bytes; // 0 = unlimited

    // Intrusive run-queue links (worker-local FIFO)
    InstarProc *rq_next;
    bool in_runq;

    // Intrusive worker-local alive list
    InstarProc *alive_prev;
    InstarProc *alive_next;

    // Mailboxes & selective receive
    RtMsgQueue user_q;
    RtMsgQueue ctrl_q;
    int64_t mailbox_limit; // 0 = unbounded
    RtOverflowMode overflow;
    uint64_t enqueue_seq;
    uint64_t recv_gen;
    int64_t deferred_len;

    // Pending mapped control signals (run taggers in watcher's own context!)
    RtSignalNode *sig_head;
    RtSignalNode *sig_tail;
    int64_t pending_events; // signals that are rt_queue_event's; each holds a mailbox place

    // Links, monitors, call watches, exit hooks (all worker-local nodes storing peer PIDs!)
    RtLinkNode *links;
    int64_t link_count;
    RtMonInNode *monitors_in;
    RtMonitor *monitors_out;
    int64_t monitor_in_count;
    int64_t monitor_out_count;
    RtCallWatchNode *call_watches;
    RtExitHook *exit_hooks;
    struct WebRateTable *web_rate_table;

    // Active outgoing call (if parked in PROC_CALL_WAITING)
    RtCallSlot *active_call;

    // Timer for receive / call / sleep
    RtTimer timer;

    // Exit & trapping
    bool trapping_exit;
    V trap_tagger;
    bool pending_kill;
    bool pending_fatal_exit;
    bool holds_copy_slot;
    bool waiting_copy_ticket;
    uint64_t copy_ticket;
    V pending_fatal_reason;
    V exit_reason;

    // Optional hot-upgrade code version tracking
    int pinned_versions;

    // Optional supervisor state owned by this supervisor actor
    SupState *sup_state;

    // Optional dirty-pool active job (detached cleanly if killed mid-FFI)
    struct DirtyTask *active_dirty;
    struct RtNetWait *active_net_wait;
    RtHeld held; // see rt_hold

    // Intrusive list of in-flight same-worker sliced copies targeting p->heap
    RtIncomingCopy *incoming_copies;
    RtIncomingCopy *outgoing_copy;
};

// Seqlock-protected lock-free observability snapshot stored inside pointer-stable RtSlot
typedef struct RtProcSnap {
    _Atomic int32_t state;
    _Atomic int32_t pinned_versions;
    _Atomic int64_t deferred_len;
    _Atomic int64_t ctrl_len;
    _Atomic int64_t reductions;
    _Atomic int64_t yields;
    _Atomic int64_t heap_bytes;
    _Atomic int64_t links;
    _Atomic int64_t monitors;
} RtProcSnap;

typedef struct RtSlot {
    InstarProc *proc;         // dereferenced ONLY by home_worker!
    uint32_t gen;           // creator-worker private
    uint32_t next_free;     // creator-worker private
    _Atomic uint16_t home_worker;
    _Atomic uint8_t overflow;
    _Atomic uint8_t async_kill;
    _Atomic uint32_t live_gen;
    _Atomic int64_t mbox_limit;
    _Atomic uint64_t gen_mbox;     // ((uint64_t)gen24 << 40) | count40
    _Atomic uint64_t gen_inflight; // ((uint64_t)gen24 << 40) | bytes40
    _Atomic int64_t uncharge_bytes;
    _Atomic int64_t max_heap_bytes;
    _Atomic int64_t table_bytes;
    _Atomic uint64_t snap_seq;
    RtProcSnap snap;
} RtSlot;

#define RT_SLOT_CNT_MASK 0xFFFFFFFFFFULL

static inline uint32_t rt_pid_gen24(uint64_t packed_pid) {
    return (uint32_t)((packed_pid >> 24) & 0xFFFFFFU);
}

static inline uint64_t rt_slot_pack_gc(uint32_t gen24, uint64_t val) {
    return ((uint64_t)(gen24 & 0xFFFFFFU) << 40) | (val & RT_SLOT_CNT_MASK);
}

static inline int64_t rt_slot_read_mbox(const RtSlot *st, uint32_t expected_gen) {
    if (!st) return 0;
    uint64_t v = atomic_load_explicit(&st->gen_mbox, memory_order_acquire);
    return ((uint32_t)(v >> 40) == (expected_gen & 0xFFFFFFU)) ? (int64_t)(v & RT_SLOT_CNT_MASK) : 0;
}

static inline int64_t rt_slot_read_inflight(const RtSlot *st, uint32_t expected_gen) {
    if (!st) return 0;
    uint64_t v = atomic_load_explicit(&st->gen_inflight, memory_order_acquire);
    return ((uint32_t)(v >> 40) == (expected_gen & 0xFFFFFFU)) ? (int64_t)(v & RT_SLOT_CNT_MASK) : 0;
}

static inline bool rt_slot_sub_mbox(RtSlot *st, uint32_t expected_gen, uint64_t delta) {
    if (!st || delta == 0) return false;
    uint32_t g24 = expected_gen & 0xFFFFFFU;
    uint64_t cur = atomic_load_explicit(&st->gen_mbox, memory_order_acquire);
    for (;;) {
        if ((uint32_t)(cur >> 40) != g24)
            return false;
        uint64_t cnt = cur & RT_SLOT_CNT_MASK;
        uint64_t next_cnt = (cnt > delta) ? (cnt - delta) : 0ULL;
        if (atomic_compare_exchange_weak_explicit(&st->gen_mbox, &cur,
                                                  rt_slot_pack_gc(g24, next_cnt),
                                                  memory_order_acq_rel, memory_order_acquire))
            return true;
    }
}

static inline bool rt_slot_add_inflight(RtSlot *st, uint32_t expected_gen, int64_t delta) {
    if (!st || delta == 0) return false;
    uint32_t g24 = expected_gen & 0xFFFFFFU;
    uint64_t cur = atomic_load_explicit(&st->gen_inflight, memory_order_relaxed);
    for (;;) {
        if ((uint32_t)(cur >> 40) != g24)
            return false;
        uint64_t cnt = cur & RT_SLOT_CNT_MASK;
        uint64_t next_cnt;
        if (delta > 0) {
            uint64_t d = (uint64_t)delta;
            next_cnt = (cnt + d > RT_SLOT_CNT_MASK) ? RT_SLOT_CNT_MASK : (cnt + d);
        } else {
            uint64_t d = (uint64_t)(-delta);
            next_cnt = (cnt > d) ? (cnt - d) : 0ULL;
        }
        if (atomic_compare_exchange_weak_explicit(&st->gen_inflight, &cur,
                                                  rt_slot_pack_gc(g24, next_cnt),
                                                  memory_order_relaxed, memory_order_relaxed))
            return true;
    }
}

typedef struct RtSlotL2 {
    _Atomic(RtSlot *) chunks[RT_SLOT_L2_CAP];
} RtSlotL2;

typedef struct RtCallL2 {
    _Atomic(RtCallSlot *) chunks[RT_POOL_L2_CAP];
} RtCallL2;

typedef struct RtMonL2 {
    _Atomic(RtMonitor *) chunks[RT_POOL_L2_CAP];
} RtMonL2;

typedef enum {
    ENV_SPAWN = 1,
    ENV_FREE_SLOT = 2,
    ENV_USER_MSG = 3,
    ENV_CALL_REQ = 4,
    ENV_CALL_WAKE = 5,
    ENV_CALL_DETACH = 6,
    ENV_EXIT_SIG = 7,
    ENV_LINK_REQ = 8,
    ENV_UNLINK_REQ = 9,
    ENV_MON_REQ = 10,
    ENV_DEMON_REQ = 11,
    ENV_MON_DOWN = 12,
    ENV_COPY_GRANT = 13,
    ENV_ADD_HOOK = 14,
    ENV_REM_HOOK = 15,
    ENV_CALL_WATCH = 16,
    ENV_CHECK_LIMIT = 17,
} RtEnvelopeOp;

enum {
    ENV_FLAG_UNTRAPPABLE = 1 << 0,
    ENV_FLAG_FROM_LINK   = 1 << 1,
    ENV_FLAG_INLINE_TAG  = 1 << 3, // arity 0..2 encoded in (flags >> 4) & 3U
};

typedef struct RtEnvelope {
    uint8_t op;
    uint8_t flags;
    uint16_t src_worker;
    uint32_t aux_u32;
    uint64_t target_pid;
    uint64_t aux_u64;
    void *transit_ptr; // LmHeap *transit_heap, or compact_stack ptr on ENV_FREE_SLOT
    V val1;
    V val2;
} RtEnvelope;

_Static_assert(sizeof(RtEnvelope) == 64, "RtEnvelope must pack cleanly into 64 bytes (1 cache line)");

typedef struct RtOutboxNode {
    RtEnvelope env;
    struct RtOutboxNode *next;
} RtOutboxNode;

typedef struct RtOutboxStage {
    RtOutboxNode *head;
    RtOutboxNode *tail;
    uint32_t len;
} RtOutboxStage;

typedef struct RtSpscRing {
    _Alignas(64) _Atomic uint64_t tail;
    uint64_t cached_head;
    _Alignas(64) _Atomic uint64_t head;
    uint64_t cached_tail;
    _Alignas(64) RtEnvelope slots[RT_SPSC_RING_CAP];
} RtSpscRing;

enum {
    GATE_EMPTY = 0,
    GATE_WAITING = 1,
    GATE_GRANTED = 2,
    GATE_ABORTED = 3,
};

typedef struct RtGateTicket {
    _Atomic uint64_t turn; // Vyukov lap turn: 2*t = free for waiter t, 2*t+1 = published for dispatcher t
    _Atomic int status;
    uint64_t waiter_pid;
} RtGateTicket;

typedef struct RtCopyGate {
    _Alignas(64) _Atomic uint64_t enq_pos;
    _Alignas(64) _Atomic uint64_t deq_pos;
    _Alignas(64) _Atomic int active_permits;
    _Atomic int peak_permits;
    _Atomic int waiting_count;
    int max_permits;
    _Atomic(RtGateTicket *) chunks[RT_GATE_CHUNKS];
} RtCopyGate;

typedef struct RtTraceSlot {
    _Atomic uint64_t seq; // odd = writing, even != 0 = committed event (idx = seq/2)
    _Atomic int64_t ts_ms;
    _Atomic(const char *) kind;
    _Atomic uint64_t pid;
    _Atomic uint64_t target;
    _Atomic(const char *) detail;
} RtTraceSlot;

typedef struct RtTraceBuf {
    uint32_t alloc_cap;
    _Atomic uint32_t cap;
    struct RtTraceBuf *retired_next;
    RtTraceSlot slots[];
} RtTraceBuf;

enum {
    WORKER_UNSTARTED = 0,
    WORKER_STARTING  = 1,
    WORKER_RUNNING   = 2,
};
#define RT_WGATE_SHUTDOWN_BIT (1U << 16)
#define RT_WGATE_COUNT_MASK   0xFFFFU

struct __attribute__((aligned(64))) RtSched {
    RtEngine *engine;
    uint16_t worker_id;
    pthread_t thread;
    _Atomic uint8_t thread_state;
    _Atomic bool is_parked;
    _Atomic bool wake_notified;
    _Atomic bool is_idle;
    _Atomic bool has_ext_inbox;
    _Atomic int64_t next_timer_ms;

    // Bitmask of peer workers i that pushed envelopes into engine->rings[i][worker_id]
    _Alignas(64) _Atomic uint64_t pending_from_mask;

    InstarCtx ctx;
    InstarProc *current;
    InstarProc *root;

    // Worker-local round-robin spawn cursor (0 shared atomics!)
    uint32_t rr_cursor;
    int32_t slice_red_start;

    // Worker-local FIFO run queue
    InstarProc *inbox_resume; // actor that handed the inbox to this scheduler
    InstarProc *rq_head;
    InstarProc *rq_tail;

    // Worker-local alive processes
    InstarProc *alive_head;
    InstarProc *alive_tail;
    _Atomic int64_t live_count;

    // Pointer-stable 2-level chunked slot table (allocated on creator_worker)
    _Atomic(RtSlotL2 *) slot_l1[RT_SLOT_L1_CAP];
    _Atomic uint32_t slot_high_water;
    uint32_t free_head;

    // Pointer-stable 2-level chunked call and monitor pools
    _Atomic(RtCallL2 *) call_l1[RT_POOL_L1_CAP];
    uint32_t call_high_water;
    uint32_t call_free_head;

    _Atomic(RtMonL2 *) mon_l1[RT_POOL_L1_CAP];
    uint32_t mon_high_water;
    uint32_t mon_free_head;

    // Worker-local node pools (O(1) reuse, zero cross-thread sharing)
    RtMsgNode *msg_free;
    RtCallWatchNode *watch_free;
    RtMonInNode *mon_in_free;
    RtOutboxNode *outbox_node_free;

    // Outgoing overflow staging queues per destination worker (preserves FIFO, deadlock-free)
    RtOutboxStage outbox_stage[RT_MAX_WORKERS];
    uint64_t outbox_nonempty_mask;

    // Indexed min-heap of active timers (worker-local)
    RtTimer **timers;
    int timer_len;
    int timer_cap;
    uint64_t timer_seq;

    // Worker-local compact slab chunks (<= 8 KiB stacks) & mmap stack pool
    void **slab_chunks;
    int slab_chunk_count;
    int slab_chunk_cap;
    size_t slab_chunk_bytes;
    void **compact_free;
    int compact_free_len;
    int compact_free_cap;

    void **stack_pool;
    int stack_pool_len;
    int stack_pool_cap;

    // Worker-local metrics (relaxed atomics for lock-free cross-worker aggregation)
    _Atomic int64_t stat_yields;
    _Atomic int64_t stat_reductions;
    _Atomic int64_t stat_switches;

    // Configuration mirror
    RtConfig cfg;

    // I/O completion & cross-worker wakeup notification pipe
    int wake_pipe[2];
    pthread_mutex_t wake_mu;
    InstarProc **io_ready;
    int io_ready_len;
    int io_ready_cap;
    // Producers set this under wake_mu to end the worker's idle spin.
    // The worker clears it before draining the completion and event queues.
    _Atomic bool wake_hint;

    // Worker-routed external sys events & non-worker external envelopes (protected by wake_mu)
    RtSysEvent *sys_ev_head;
    RtSysEvent *sys_ev_tail;
    RtOutboxNode *ext_inbox_head;
    RtOutboxNode *ext_inbox_tail;

    // Worker-owned registries (cleaned up after worker join; Tables are refcounted)
    RtRegistry *regs_head;

    // Worker-local background slice reaper for large actor/transit heaps
    LmHeap *reap_heaps;
};

struct RtEngine {
    RtConfig cfg;
    uint16_t worker_count;
    uint8_t worker_bits;
    uint8_t slot_idx_bits;
    uint32_t slot_idx_mask;

    bool use_vclock;
    _Atomic int64_t vclock_ms;
    int64_t started_ms;
    _Atomic uint64_t metrics_pid;

    _Atomic bool running;
    _Atomic bool shutting_down;
    _Atomic int root_exit_code;

    _Atomic uint32_t worker_gate; // (RT_WGATE_SHUTDOWN_BIT) | started_workers_count
    _Atomic int shutdown_phase1_done;
    _Atomic int shutdown_phase2_done;

    _Atomic int64_t total_live_procs;
    _Atomic uint64_t activity_epoch;
    _Atomic uint64_t next_hook_id;

    // Lock-free trace ring buffer (single-pointer immutable-capacity bundle)
    _Atomic bool trace_on;
    _Atomic bool trace_busy;
    _Atomic(RtTraceBuf *) trace_buf;
    RtTraceBuf *retired_trace_bufs;
    _Atomic uint64_t trace_write_seq;
    _Atomic uint64_t trace_base_seq;

    // Lock-free global heavy sliced-copy gate
    RtCopyGate copy_gate;

    // Lazily allocated lock-free SPSC rings: rings[src_worker][dst_worker]
    _Atomic(RtSpscRing *) rings[RT_MAX_WORKERS][RT_MAX_WORKERS];

    // Cache-line-isolated worker boxes
    RtSched workers[RT_MAX_WORKERS];
};

extern _Thread_local RtSched *rt_sched;
extern RtEngine *rt_engine;

// ---------------------------------------------------------------------------
// GC frame guard for runtime calls into user closures / multi-step allocations
// ---------------------------------------------------------------------------
#define RT_GC_PUSH(frame_var, slots_arr, cnt) \
    LmFrame frame_var; \
    frame_var.prev = lm_top; \
    frame_var.slots = (slots_arr); \
    frame_var.count = (cnt); \
    lm_top = &frame_var

#define RT_GC_POP(frame_var) \
    do { lm_top = (frame_var).prev; } while (0)

// Internal PID & pointer-stable slot helpers
uint64_t rt_pack_pid(uint16_t node, uint32_t gen, uint32_t slot24);
RtSlot *rt_slot_lookup_live(uint64_t packed_pid);
RtSlot *rt_slot_lookup_any(uint64_t packed_pid);
RtSlot *rt_slot_lookup_raw(uint16_t creator_w, uint32_t local_idx);
InstarProc *rt_lookup_local(V pid); // ONLY returns non-NULL if alive AND owned by current worker!
bool rt_pid_is_alive_raw(uint64_t packed_pid);
int rt_pid_home_worker(uint64_t packed_pid);
void rt_proc_publish_snap(InstarProc *p);

// Worker loop & lock-free SPSC mesh helpers (rt_mesh.c)
void rt_worker_init(RtEngine *eng, uint16_t wid);
void rt_worker_drain_leftover_envelopes(RtSched *w);
void rt_worker_destroy_pools(RtSched *w);
bool rt_worker_ensure_started(RtEngine *eng, uint16_t wid);
void rt_worker_wake(RtSched *w);
void rt_worker_loop(RtSched *w);
void rt_worker_run_shutdown(RtSched *w);
void rt_mesh_send(uint16_t dst_worker, const RtEnvelope *env);
void rt_mesh_flush_outboxes(RtSched *w);
void rt_mesh_yield_for_inbox(RtSched *w);
void rt_yield_for_inbox(void);
bool rt_mesh_outbox_pressured(RtSched *w, uint16_t dst_worker);
void rt_reap_or_destroy_heap(RtSched *w, LmHeap *h);

// Internal scheduler helpers
void rt_attach_on_home(RtSched *w, InstarProc *p);
void rt_enqueue(InstarProc *p);
void rt_wake(InstarProc *p);
void rt_flush_current_reductions(RtSched *s);
void rt_switch_to_sched(InstarProc *p);
void rt_switch_to_proc(RtSched *s, InstarProc *next);
bool rt_yield_cooperative_clean(void);
void rt_check_pending_exit(void);
void rt_timer_add(RtTimer *t, int64_t deadline_ms);
void rt_timer_cancel(RtTimer *t);
void rt_timers_fire_due(void);
void rt_deliver_exit_local(InstarProc *target, V reason, bool untrappable_kill);
void rt_deliver_exit_pid(uint64_t target_pid, V reason, bool untrappable_kill,
                         bool from_link, uint64_t sender_pid);
void rt_drain_signals(InstarProc *p);
_Noreturn void rt_terminate_current(V reason);

RtExitHook *rt_add_exit_hook(InstarProc *p, RtExitHookFn fn, void *ud);
void rt_remove_exit_hook(InstarProc *p, RtExitHook *hook);
uint64_t rt_add_exit_hook_pid(uint64_t target_pid, RtExitHookFn fn, void *ud);
void rt_remove_exit_hook_pid(uint64_t target_pid, uint64_t hook_id);

void rt_trace_emit(const char *kind, uint64_t pid, uint64_t target, const char *detail);

// Actor creation, identity and teardown
InstarProc *rt_spawn_internal(bool link, bool is_root, int target_worker_hint,
                            size_t stack_bytes, int64_t mailbox_limit, RtOverflowMode overflow,
                            int64_t max_heap_bytes, int alloc_policy, int64_t alloc_cap,
                            InstarFn body, bool is_closure, V closure_fn, int n, V *args,
                            uint64_t *packed_pid_out, const char *entry_name);
V rt_spawn_on_self(bool link, InstarFn body, int n, V *args);
V rt_spawn_monitored(InstarFn body, int n, V *args, V tagger_fn, V *mon_ref_out);
bool rt_heap_over_limit(InstarProc *self);
int64_t rt_proc_sync_table_bytes(InstarProc *p);
int64_t rt_proc_total_bytes(InstarProc *p);
void rt_notify_limit_pid(uint64_t packed_pid);
void rt_tables_collect_owned(InstarProc *p);
// Memory that others put in an actor's heap. Garbage may fill most of the limit already, and then the
// actor makes room before it takes what arrived. Call this once the heap itself counts the bytes.
static inline void rt_charge_arrived(InstarProc *p, int64_t bytes) {
    p->heap_bytes += bytes;
    if (p->max_heap_bytes > 0) lm_heap_charged(p->heap);
}
// An actor calls this before it takes what arrived. It roots what it still needs first, because this
// can collect, let other actors run or end the actor.
static inline void rt_room_for_arrived(InstarProc *self) {
    if (self->max_heap_bytes <= 0) return;
    if (rt_heap_over_limit(self)) rt_oom();
    lm_heap_poll_room(self->heap);
}
void rt_ctx_init(InstarProc *p);
void rt_slot_mark_dead(InstarProc *p);
void rt_slot_recycle_local(RtSched *creator_w, uint32_t local_idx);
void rt_finish_exit(InstarProc *p);
void rt_stack_free_to_worker(RtSched *w, void *base, size_t total, bool is_mmap);
void rt_stack_cleanup(RtSched *s);

// Mailbox admission, signals and exit notification
RtMsgNode *rt_msg_alloc(V msg, uint64_t seq, uint64_t mon_id);
void rt_msg_free(RtMsgNode *n);
void rt_deliver_user_msg_local(InstarProc *target, V isolated_msg);
bool rt_send_to_pid_internal(uint64_t target_pid, V msg, RtCallSlot *call_slot, V call_tok,
                             bool *killed_target, bool *aborted_target_or_timeout);

// Lock-free heavy sliced-copy admission gate
void rt_copy_gate_init(RtCopyGate *g, int max_permits);
void rt_copy_gate_destroy(RtCopyGate *g);
bool rt_copy_slot_try_acquire(InstarProc *self);
bool rt_copy_slot_acquire(InstarProc *self, uint64_t target_pid,
                          RtCallSlot *call_slot, V reply_tok,
                          bool *self_exiting_out);
void rt_copy_slot_release(InstarProc *holder);
void rt_copy_ticket_abort_on_exit(InstarProc *p);

static inline void rt_link_incoming_copy(InstarProc *target, InstarProc *sender, RtIncomingCopy *ic) {
    ic->root = VUNIT;
    ic->target = target;
    ic->sender = sender;
    ic->prev = NULL;
    ic->next = target->incoming_copies;
    if (target->incoming_copies)
        target->incoming_copies->prev = ic;
    target->incoming_copies = ic;
    if (sender)
        sender->outgoing_copy = ic;
}

static inline void rt_unlink_incoming_copy(RtIncomingCopy *ic) {
    if (ic->sender && ic->sender->outgoing_copy == ic)
        ic->sender->outgoing_copy = NULL;
    ic->sender = NULL;
    InstarProc *t = ic->target;
    if (!t) {
        ic->root = VUNIT;
        return;
    }
    if (ic->prev) ic->prev->next = ic->next;
    else t->incoming_copies = ic->next;
    if (ic->next) ic->next->prev = ic->prev;
    ic->prev = ic->next = NULL;
    ic->target = NULL;
    ic->root = VUNIT;
}

void rt_queue_signal_local(InstarProc *watcher, V tagger, V reason_in_watcher_heap, uint64_t mon_id);
void rt_queue_signal(InstarProc *watcher, V tagger, V reason, uint64_t mon_id);
// An event from outside for `owner`, sent through `tagger` like any other message. The tagger is
// Instar code, so `owner` runs it itself at its next receive. The event takes its mailbox place now.
void rt_queue_event(InstarProc *owner, V tagger_in_owner, V event);
void rt_flush_monitor_signals(InstarProc *p, uint64_t mon_id);
void rt_mailbox_cleanup(InstarProc *p);

// Links, monitors and calls on home_worker + cross-worker handlers
void rt_link_add_local(InstarProc *p, uint64_t peer_pid);
bool rt_link_remove_local(InstarProc *p, uint64_t peer_pid);
bool rt_link_fire(InstarProc *p, uint64_t peer_pid);
void rt_link_child(V pid);
bool rt_link_has_local(InstarProc *p, uint64_t peer_pid);
RtMonitor *rt_mon_alloc_for_watcher(InstarProc *watcher, V tagger_fn, uintptr_t *packed_out);
RtMonitor *rt_mon_lookup_local(V mon_ref);
void rt_mon_in_add_local(InstarProc *target, uint64_t watcher_pid, uint64_t mon_id);
void rt_mon_in_remove_local(InstarProc *target, uint64_t watcher_pid, uint64_t mon_id);
void rt_mon_deliver_down_local(RtSched *w, uint64_t watcher_pid, uint64_t mon_id,
                               V reason, LmHeap *transit);
void rt_monitors_and_links_on_exit(InstarProc *p, V reason);

void rt_call_watch_add_local(InstarProc *target, uintptr_t tok_packed, uint64_t caller_pid);
void rt_call_watch_remove_local(InstarProc *target, uintptr_t tok_packed);
RtCallSlot *rt_call_slot_alloc(InstarProc *caller, uint64_t target_pid, V *tok_out);
RtCallSlot *rt_call_slot_lookup(V tok);
uint64_t rt_reply_waiter(V tok);
RtCallSlot *rt_call_slot_lookup_packed(uintptr_t packed, uint32_t *tok_gen_out);
void rt_call_slot_release(RtCallSlot *slot);
bool rt_call_slot_fail_noproc(uintptr_t tok_packed, uint64_t caller_pid);
void rt_calls_on_exit(InstarProc *p, V reason);

// Common ExitReason / Result / Option constructors
V rt_ok(V val);
V rt_err(V err);
V rt_some(V val);
V rt_none(void);
V rt_exit_normal(void);
V rt_exit_shutdown(void);
V rt_exit_killed(void);
V rt_exit_panic(const char *msg);
V rt_exit_oom(void);
V rt_exit_mailbox_overflow(void);
V rt_exit_custom(const char *msg);
V rt_exit_node_down(const char *node_name);

// Saturating deadline addition (prevents signed int64 overflow on INT64_MAX ms)
// A Instar String may hold NUL; a C path or argument ends at one. False means the system
// would act on a shorter name than the one the program passed.
static inline bool rt_c_string(V v) {
    return v.kind == V_STRING && !memchr(str(v), '\0', (size_t)size(v));
}
#define RT_ERR_NUL "path or argument contains a NUL byte"
// Outside text as a valid UTF-8 String: each byte that isn't part of a character becomes U+FFFD.
V rt_text(const char *s, size_t len);

static inline int64_t rt_deadline_add(int64_t now, int64_t timeout_ms) {
    if (timeout_ms <= 0) return now;
    if (now > INT64_MAX - timeout_ms) return INT64_MAX;
    return now + timeout_ms;
}

static inline bool rt_call_slot_expired_gen(const RtCallSlot *slot, uint32_t expected_gen) {
    if (!slot) return false;
    bool has_dl = atomic_load_explicit(&slot->has_deadline, memory_order_relaxed);
    int64_t dl = atomic_load_explicit(&slot->deadline_ms, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_relaxed);
    if ((uint32_t)(gs >> 8) != expected_gen || (gs & 0xFFU) == CALL_INACTIVE)
        return false;
    return has_dl && rt_now_ms() >= dl;
}

static inline bool rt_call_slot_expired(const RtCallSlot *slot) {
    if (!slot) return false;
    uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    return rt_call_slot_expired_gen(slot, (uint32_t)(gs >> 8));
}

// Submodule GC root walkers & lifecycle hooks
void rt_data_roots(void);
void rt_data_cleanup_worker(RtSched *w);
void rt_sup_roots(void);
void rt_sup_actor_roots(InstarProc *p);
void rt_sup_cleanup_all(void);
void rt_dist_roots(void);
void rt_dist_actor_roots(InstarProc *p);
void rt_dist_mon_release(RtDistRemoteMon *rm);
int rt_dist_mon_count(RtDistNode *node); // monitors a disconnect of this node would fire
void rt_upgrade_roots(void);
void rt_upgrade_actor_roots(InstarProc *p);

// Dirty FFI pool internals
void rt_dirty_init(int workers, int queue_cap);
void rt_dirty_shutdown(void);
int rt_dirty_worker_count(void);
void rt_io_ready_add_locked(RtSched *s, InstarProc *p);
void rt_io_ready_remove_locked(RtSched *s, InstarProc *p);
void rt_io_drain_ready(void);
bool rt_io_has_pending(bool include_net);
void rt_dirty_detach_proc(InstarProc *p);
// The pool owns `ud` from this call on. True means the job ran, and `ud` is then held as below
// until rt_release(). False means the pool was full, and `ud` is already gone.
bool rt_dirty_submit_owned(void (*fn)(void *ud), RtDirtyCleanupFn cleanup, void *ud);
bool rt_dirty_submit_cancellable(void (*fn)(void *), void (*cancel)(void *),
                                 RtDirtyCleanupFn cleanup, void *ud);

// Allocating a Instar value can run the actor out of memory, and then it never returns. C memory,
// sockets and handles that are open across such a call are held: rt_release() cleans them up,
// and so does the actor's exit. One thing is held at a time, and holding another releases it.
void rt_hold(RtDirtyCleanupFn cleanup, void *ud);
void rt_release(void);
void rt_keep(void); // something else owns it now
void rt_release_on_exit(InstarProc *p);

// Stdlib runtime cleanup hooks (invoked around dirty worker join)
bool rt_netpoll_has_pending(void);
void rt_netpoll_detach_proc(InstarProc *p);
void rt_net_signal_shutdown(void);
void rt_net_cleanup_all(void);
void rt_sql_cleanup_all(void);
extern void (*rt_sql_cleanup_hook)(void);
void rt_sys_roots(void);
void rt_sys_actor_roots(InstarProc *p);
void rt_sys_drain_events(void);
bool rt_sys_has_pending(void);
void rt_sys_cleanup_all(void);

#endif // INSTAR_RT_INTERNAL_H

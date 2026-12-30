# Instar Runtime (`runtime/`)

Lightweight C11 + hand-written assembly runtime (`libinstarrt.a`, ~115 KiB) providing isolated processes, deterministic 4,000-reduction preemption, selective receive, supervision trees, typed registries and tables, dirty FFI offloading, and C-level runtime profiles for two-node distribution and two-version hot code upgrades.

`std::crypto` uses libsodium 1.0.18 or newer. `sodium-cc.sh` gets host flags from pkg-config or Homebrew and sets the library search path on Linux. Programs with reachable crypto calls link libsodium. The dirty pool handles large inputs, X25519 shared-secret derivation, and Ed25519 signing and verification. Jobs copy their inputs off the actor heap. Crypto inputs are capped at 16 MiB per argument, with a 64 KiB cap on random output. UUIDs, filesystem operations and WebSocket randomness use `rt_csprng.c`, and the WebSocket handshake keeps its protocol SHA-1 implementation.

## Files

| File | Responsibility |
|---|---|
| `ctx_arm64.S`, `ctx_x86_64.S` | ~6 ns AAPCS64 / SysV ABI coroutine context switcher (zero syscalls) |
| `rt.h`, `rt_internal.h` | Public C ABI (`RtConfig.workers`, `rt_worker_count`, `rt_sys_workers`), inline fast-path `rt_poll()` and `rt_check_stack()`, sharded `RtEngine` / `RtSched` state |
| `rt.c`, `rt_mesh.c`, `rt_actor.c` | Multi-worker engine lifecycle, lazy worker pthreads, lock-free `(W × W)` SPSC ring mesh, adaptive user-space spin + `poll()` sleep, lock-free ticket `RtCopyGate`, double-epoch global deadlock/vclock detector, round-robin worker-box spawn (`SpawnOpts.worker`), pointer-stable 2-level radix `RtSlot` slabs, guarded/compact stack pools |
| `rt_mailbox.c`, `rt_call.c`, `rt_monitor.c`, `rt_exit.c`, `rt_observe.c`, `rt_timer.c`, `rt_task.c` | Lock-free atomic mailbox admission, inline flat-tag SPSC fast path + cross-worker transit-heap O(1) page-splice adoption, 64-bit `(gen << 8) \| state` CAS `call`/`reply`, causal FIFO links/monitors/`demonitor` flush, exit-hook-before-observer teardown, seqlock `sys::info` / `sys::workers` / lock-free trace ring, worker-local timer heaps, round-robin `task::*` |
| `rt_sup.c` | `Supervisor` (`OneForOne`, `OneForAll`, `RestForOne`, `Permanent`/`Transient`/`Temporary`, duplicate-ID validation, reverse-order startup rollback & shutdown, `kill` escalation, sliding-window `max_restarts`) and `DynamicSupervisor`. The link to a child is one-way (`rt_link_child`): the child stops with its supervisor, and the supervisor hears about the child only from its monitor |
| `rt_data.c` | `Registry<K, M>` (identity-checked auto-unregister on exit, `list`, `match_prefix`) and actor-owned `Table<K, V>` (`Hash`/`Ordered`, `heir` transfer, `max_entries` panic without mutating, checked `update_counter`, `keys`, `range`, `scan_prefix`) |
| `rt_dirty.c` | Lazy-spawned bounded `2 × ncpu` pthread Dirty FFI pool with overload rejection + kill-safe heap-owned `fs::*` / `os::*` / `env::*` builtins |
| `rt_dist.c` | C runtime extension profile for two-node distribution: auth handshake, 64-bit fingerprint + full canonical schema verification (catches forced hash collisions), bounded 4,096-entry per-peer LRU schema cache cleared on `NodeDown`, `NodeUnreachable`, fresh incarnation on reconnect. Nodes may be disconnected and destroyed from any worker at once |
| `rt_upgrade.c` | C runtime extension profile for two-version hot code upgrades: empty-stack tail-transition migration + rollback on error, actor + closure refcount pinning, `PreviousVersionStillPinned(pids)` on 3rd load (no forced purge) |
| `test_rt.c` | 27 standalone C acceptance tests covering runtime invariants, sliced-copy gate bounds, 4-worker/8-worker SPSC mesh & Instar 0.1 §9 experiments |
| `bench_rt.c`, `bench_erlang.escript` | Standalone C runtime harness vs Erlang/OTP 29 JIT `+S 1:1` microbenchmarks |

## Memory Budget & Bounds

- **Process Control Block (PCB) & Slot Directory:** ~448 B per live `InstarProc` plus 112 B per pointer-stable `RtSlot` in lazy 256-slot (`28 KiB`) chunks inside a 2-level `[256][256]` radix directory per creator worker (up to 16.7M actors, zero `realloc`); packed 64-bit generational PIDs (`node:16 | gen:24 | worker+slot:24`) allocate 0 heap bytes per `spawn`/`self`/`any`.
- **PID lifetime and inbox resumption:** A slot retires after 16,777,215 generations. It occupies its existing directory entry, and the PID layout and directory bounds are preserved. Each scheduler holds at most one actor awaiting an inbox drain, an 8-byte pointer per worker (512 bytes at 64 workers).
- **Cross-Worker SPSC Ring Mesh & Copy Gate:** Lazy `512 × 64 B = 32 KiB` cache-line-padded SPSC ring per active `(src, dst)` worker pair (`0 B` at `W = 1`, `<= 1.75 MiB` full 8-core mesh), with cooperative yield backpressure at `512` staged envelopes. Lock-free ticket `RtCopyGate` bounds concurrent multi-slice spilled copies to `max_inflight_copies` (`2` default), and `LM_COPY_HEAVY_CONTAINERS = 32,768` bounds unslotted first-slice `CopyCtx` growth (`<= ~3 MiB/worker`) across `W` concurrent workers.
- **Stacks:**
  - Root `main` process: 4 MiB `mmap` stack with bottom `PROT_NONE` guard page.
  - Default spawned actor stack: 256 KiB `mmap` with guard page (accommodates 64 KiB+ explicit GC frames), O(1) pooled up to `RT_STACK_POOL_MAX = 256`. On Apple Silicon (16 KiB OS pages), each idle actor touches at least one 16 KiB page (~16.7 KiB real RSS/actor).
  - High-density compact stack mode (`INSTAR_STACK_KB <= 8`, e.g., `2 KiB`, no per-actor guard page): slab-packed inside 2 MiB chunks -> **2.68 KiB real OS RSS/actor** (~2.68 GiB for 1M idle actors).
- **Mailboxes & Control Lane:** Default cap `65,536` ordinary slots (`Overflow::Reject`), lazily allocated (`0 B` when idle). `ctrl_q` bypasses user limits for links, monitors, and supervisor shutdowns.
- **Call & Monitor Pools:** Pointer-stable chunked generational pools (256/chunk) — zero `malloc`/`free` per `call`/`monitor` and zero use-after-free on late replies or duplicate `demonitor`.
- **Heaps & Page Cache:** Private `LmHeap` per actor (~296 B idle, `0 B` pages until first heap allocation; compact warmup for `< 32` objects before upgrading to 64 KiB segregated size-class pages; 32 B `Obj` header; atomic-refcounted `ArcBlob` zero-copy sharing for immutable `String`/`Bytes` `>= 64 B`). Cross-worker messages pass scalars and `0..2`-field flat tags inline inside one 64 B SPSC envelope (`0` heap allocations on sender) or copy once into a detached transit `LmHeap` whose pages splice into `target->heap` on `dst_worker` in O(1) (`lm_heap_adopt_young`). Per-worker 64 KiB page recycle cache scales as `max(8, 64 / W)` pages (`<= 4 MiB` total across all workers) and drains to `0 B` on worker thread exit.
- **Caches & Buffers:** Remote schema cache capped at `4,096` entries/peer (cleared on `NodeDown`); trace ring bounded with dropped-event counter; dirty FFI queue bounded (`1,024` default) with explicit overload rejection; `fs::read_file` bounded at `64 MiB` with UTF-8 validation.

## Current Scope & Limitations

- **Lock-free round-robin multi-worker boxes (shared-nothing per-actor heaps):** Real-clock runs default to `ncpu` worker boxes (`1..64`, overridable via `INSTAR_WORKERS` or `RtConfig.workers`; virtual-clock runs default to `1` deterministic box). Each spawned actor is assigned round-robin using its parent worker's local cursor (`0` shared atomics) or pinned explicitly with `SpawnOpts { ..., worker: Some(w) }`, and remains pinned to its `home_worker` for life so GC, allocation, selective receive, timers, and fiber switching take **zero locks and zero atomics**. Blocking I/O and FFI offload to a separate bounded `2 × ncpu` pthread dirty pool.
- **Extension profiles are C runtime APIs:** Two-node distribution (`rt_dist.c`, in-process multi-node simulation of auth, canonical schema verification, splits, and incarnations) and two-version hot upgrades (`rt_upgrade.c`, function-pointer module slots and closure pins) are implemented and tested at the C runtime layer; TCP/QUIC transport, `dlopen` object loading, and surface Instar syntax remain future work.

## Panic diagnostics

A native panic prints the message, the actor entry name and PID, and the failing
function when available. Test entry names appear in the actor field. Assertions
also report the line emitted by the compiler. Printed messages are bounded to 1024
bytes, and actor and frame labels to 256 bytes. Observers of an Instar panic
still receive the full `Panic(String)` exit reason.

## Verification

```sh
make -C runtime test                     # 27/27 acceptance tests (-Wall -Wextra -Werror)
make -C runtime bench                    # Standalone C runtime microbenchmarks
escript -c runtime/bench_erlang.escript  # Equivalent Erlang/OTP +S 1:1 microbenchmarks
```

Verified clean on Apple Silicon macOS under `-O2 -Wall -Wextra -Werror`, CLT Clang `-fsanitize=address,undefined -fno-sanitize-recover=all` (ASan with fiber switch annotations + UBSan), `MallocScribble=1 MallocGuardEdges=1`, and `leaks --atExit -- ./test_rt` (0 leaks, 0 leaked bytes).

## Raw Microbenchmark Measurements (Standalone C Harness vs Erlang/OTP 29)

Measured on Apple Silicon (`arm64-apple-darwin`), pinned 1 core scheduler, `clang -O2` (`bench_rt.c` calling `rt_*` directly — **not** compiled Instar source) vs Erlang/OTP 29 JIT (`escript -c`, `+S 1:1`). Note that `bench_rt.c` measures C runtime dispatch directly without full Instar-level boxing overhead on hot integer loops, and `idle_footprint` reports OS task RSS delta (compact 2 KiB stack mode) for Instar vs `erlang:memory(processes)` for BEAM; default 256 KiB guarded Instar stacks measure ~16.7 KiB/actor RSS due to 16 KiB macOS pages.

| Workload | Instar C Harness (`bench_rt`, `-O2`) | Erlang/OTP 29 JIT (`+S 1:1`) |
|---|---:|---:|
| Ping-pong (200k calls = 400k msgs) | 5.51M msgs/s · p50 458ns · p99 584ns · p99.9 875ns | 1.11M msgs/s · p50 583ns · p99 13.2µs · p99.9 25.0µs |
| Fan-in (100 senders → 1, 200k msgs) | 21.49M msgs/s (9.31 ms) | 7.92M msgs/s (25.26 ms) |
| Selective scan (1k deferred, 100 rounds) | 378.7k scans/s · p50 2.33µs · p99 3.50µs | 183.4k scans/s · p50 3.63µs · p99 27.4µs |
| Spawn/exit churn (50k actors) | 4.37M procs/s (11.45 ms) | 509k procs/s (98.27 ms) |
| 4 KiB binary transfer (100k msgs) | 23.70M msgs/s (90.42 GiB/s) | 8.87M msgs/s (33.82 GiB/s) |
| 50M tight integer loop (polled vs BEAM) | 78.29 ms (+0.1% vs 78.25 ms raw; 12,500 yields) | 4,052.72 ms |
| Idle footprint (5,000 parked actors) | +13.1 MiB OS RSS (2.68 KiB/actor, 2 KiB compact stack) | +10.98 MiB `erlang:memory(processes)` (2.25 KiB/actor) |

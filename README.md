# `librbipc`: Lock-Free Shared-Memory Ring Buffer IPC

[![Standard: ISO C23](https://img.shields.io/badge/C-C23-blue.svg)](https://en.cppreference.com/w/c/23)
[![Platform: Linux](https://img.shields.io/badge/Platform-Linux-FCC624.svg)](https://www.kernel.org/)
[![License: Apache 2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](https://opensource.org/licenses/Apache-2.0)

`librbipc` is a zero-dependency, production-grade Inter-Process Communication (IPC) library written in layered ISO C (C99 through C23/C2y) for Linux. It implements a lock-free Multi-Producer / Multi-Consumer (MPMC) shared-memory ring buffer engineered for **sub-microsecond user-space fast paths**, **green idle CPU efficiency (0.1–0.2% CPU)** via Dekker-synchronized Linux `sys_futex_waitv` suspension, **deterministic crash recovery** (`pidfd_open(2)`), **B-Queue scatter-gather vector batching** (**74.07 Mops/s** Batch-32 on 2-core Skylake Mobile `i5-6300U` AC; **214.64 Mops/s** 2P-2C / **201.15 Mops/s** 4P-4C with ABI v3 `RBIPC_FLAG_SOA` on 24-core Raptor Lake `i9-14900`), **SCQ `Cache_Remap` index permutation** (`RBIPC_FLAG_CACHE_REMAP`, up to **+49.5%** 1P-1C / **+23.9%** 2P-2C on single-slot `SOA` MPMC), **non-temporal cache-bypassing streaming stores**, **NAPI edge-coalesced `eventfd`/`epoll` reactor signaling**, and **1-to-N lock-free multicast publish-subscribe**.

For the detailed architectural specification, memory layout geometry, execution modes, and synchronization engine, see **[`ARCHITECTURE.md`](ARCHITECTURE.md)**. For the empirical benchmark profiling analysis, apples-to-apples comparisons against **DPDK `rte_ring`**, **LMAX Disruptor**, **POSIX `mqueue`**, and **`AF_UNIX`**, low-level `perf` hardware counters, and cache contention analysis, see **[`BENCHMARKS.md`](BENCHMARKS.md)**. For the in-depth microarchitectural profiling and interactive flamegraphs comparing normal and stressed execution regimes, see **[`PROFILING_ANALYSIS.md`](PROFILING_ANALYSIS.md)**.

---

## Core Architectural Highlights

- **Lock-Free Vyukov 64-Bit Sequence Turn Engine**: Eliminates global `head`/`tail` CAS bottlenecks using 64-bit monotonic ticket allocation paired with per-slot sequence turn verification. Decouples producer ticket claims from slot writes, eliminating live-lock under contention.
- **Unified 4-Tier Hybrid Synchronization**: Under sustained load, 100% of operations execute in user space with zero system calls and zero hardware memory fences on the commit/release fast path:
  - **Tier 0 (Micro-Turnaround)**: Warmed-up, dynamically calibrated user-space micro-pause (`[32, 256]` `pause`/`yield` cycles targeting ~1,000 ns) catching in-flight commits.
  - **Tier 1 (Hardware-Assisted Wait)**: User-level monitor-wait using **Intel WAITPKG** (`UMONITOR` + `UMWAIT`, 2 µs C0.1 under `RBIPC_WAIT_ADAPTIVE` / 5 µs C0.2 under `RBIPC_WAIT_HW_MONITOR`) and **ARM64 FEAT_WFxT** (`WFET`), resuming in user space without kernel syscall overhead.
  - **Tier 2 (Asymmetric Dekker & Linux 5.16+ `futex2`)**: Eliminates CPU store buffer stalls (`MFENCE`) on fast paths via **Asymmetric Dekker Synchronization** (`sys_membarrier(2)` on waiter registration). Implements native **Linux 5.16+ `futex2` (`sys_futex_waitv`)** vectorized multi-wait directly on sequence words and cooperative shutdown flags.
  - **Tier 3 (Deep Passive Suspension)**: Deterministic passive `SYS_futex` sleep with overflow-immune monotonic sequence increments, dropping idle CPU consumption to **0.2%**.
- **Configurable Multi-Tier Trust Hierarchy**:
  - **Tier 1 (Zero-Trust Default)**: Full process isolation, PID tracking, slot poisoning, and `pidfd_open(2)` crash recovery (**10.07 Mops/s**, +47.4% over DPDK).
  - **Tier 2 (Trusted Mode, `RBIPC_FLAG_TRUSTED`)**: Bypasses PID tracking, achieving pure Vyukov turn sequence parity with DPDK `rte_ring` (**9.58–9.66 Mops/s**, +40.3% over DPDK).
  - **Tier 3 (Packed Mode, `RBIPC_FLAG_PACKED`)**: Compresses sequence turn, payload length, and slot state into a single 64-bit atomic integer for single-instruction commit and release.
  - **Combined Mode (`RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED`)**: Optimal small-message configuration delivering **66–68 ns min** and **92–93 ns p50** half-RTT latency.
- **B-Queue Vector Batching, SoA & SCQ `Cache_Remap`**: Amortizes atomic ticket claims and memory fences across batches of contiguous slots (`rbipc_reserve_write_batch`, `rbipc_read_acquire_batch`), accelerated by 512-bit AVX-512, 256-bit AVX2, SSE4.1, and 128-bit ARM64 NEON sequence scanners (up to **214.64 Mops/s** 2P-2C / **201.15 Mops/s** 4P-4C with `RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA` on 24-core `i9-14900`, GCC 11.5.0). For single-slot (`batch=1`) MPMC workloads, opt-in `RBIPC_FLAG_CACHE_REMAP` bijectively spreads consecutive tickets across disjoint `soa_seqs` cache lines (while keeping `data_map` linear for prefetch/TLB locality), delivering **+15.6% to +23.9%** MPMC speedup on `i9-14900` and **+49.5%** 1P-1C on `i5-6300U`.
- **Non-Temporal Streaming Stores**: Transfers bulk payloads directly through CPU Write-Combining buffers via AVX-512 (`_mm512_stream_si512`), AVX2 (`_mm256_stream_si256`), SSE2, and ARM64 (`stnp`) + `_mm_sfence()`, activating dynamically above 3/4 L3 cache size (minimum 256 KiB floor) to prevent cache thrashing and Read-For-Ownership (RFO) bus transactions.
- **Race-Free Crash Resilience & Time-Bounded Consumer Leases**: Uses Linux 5.3+ `pidfd_open(2)` to audit slot-holding peers without PID-recycling races. Automatically poisons abandoned slots (`RBIPC_SLOT_POISONED`), heals orphaned ticket holes, and enforces nanosecond consumer leases (`rbipc_set_lease_timeout`).
- **Memory Integrity & Sealing**: Seals shared memory descriptors via `fcntl(F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW)` and Linux 6.10+ `sys_mseal` to eliminate `SIGBUS` hazards.
- **Multi-Topology IPC Extensions**:
  - **Reactor Integration**: Non-blocking `eventfd(2)` readiness notifications (`rbipc_enable_eventfd`, `rbipc_eventfd_drain`) for `epoll(7)` and `io_uring` event loops.
  - **1-to-N Multicast Pub-Sub**: Wait-free topic publishing (`rbipc_publish`, `rbipc_publish_batch`) with independent subscriber cursors (`rbipc_sub_t`) and automatic lag clamping.
  - **Capability FD Passing**: Zero-namespace `memfd_create` descriptor transmission over `AF_UNIX` `SCM_RIGHTS` (`rbipc_ipc_send_fds`, `rbipc_ipc_recv_fds`).

---

## Repository Structure & Module Decomposition

```text
librbipc/
├── include/                 # Public C23/C++ ABI Interfaces
│   ├── rbipc.h              # Public ABI: core ring, zero-copy I/O, streaming, reactor, leases
│   ├── rbipc_ipc.h          # Public ABI: UNIX domain socket SCM_RIGHTS descriptor passing
│   └── rbipc_pubsub.h       # Public ABI: 1-to-N lock-free multicast publish-subscribe engine
├── src/                     # Modularized Internal Implementation Units
│   ├── abi/                 # Layer 1: Shared-memory wire ABI & geometry versioning
│   │   ├── rbipc_abi.h      # Wire ABI version validation and SoA offset dispatch
│   │   └── rbipc_abi_v3.h   # ABI v3 exact geometry invariants (12*CL header, Line 11, 2x ticket guard)
│   ├── audit/               # Fault tolerance, liveness auditing, and error handling
│   │   ├── rbipc_audit.c/.h # pidfd_open(2) process auditing, slot poisoning, ticket-hole healing
│   │   └── rbipc_error.c/.h # Error status formatting and system errno translation
│   ├── core/                # Core ring buffer lifecycle and slot state machines
│   │   ├── rbipc_internal.h # Process-local runtime handle representation (struct rbipc_ring)
│   │   ├── rbipc_predicate.h# Side-effect-free invariant validation predicates
│   │   ├── rbipc_ring.c/.h  # Handle allocation, layout probe, and cooperative shutdown
│   │   ├── rbipc_slot.c/.h  # Vyukov sequence state machine and consumer release
│   │   └── rbipc_waitfree.c/.h # Nikolaev wCQ helping engine (active since v3.1.0: production post side wired)
│   ├── io/                  # High-throughput zero-copy I/O and vector scanning
│   │   ├── rbipc_batch.c/.h # B-Queue scatter-gather vector batch reservation/commit
│   │   ├── rbipc_dma.c/.h   # Intel DSA hardware DMA offload and vector streaming fallback
│   │   ├── rbipc_io.c/.h    # Fast-path ticket reservation, address calculation, and copy wrappers
│   │   ├── rbipc_reactor.c/.h# Linux eventfd(2) / epoll notification reactor
│   │   ├── rbipc_simd.c/.h  # Hardware-accelerated AVX2, SSE4.1, and NEON sequence scanners
│   │   └── rbipc_uring.c/.h # Linux io_uring fixed buffer zero-copy registration and SQPOLL ring
│   ├── ipc/                 # Inter-process transport integration
│   │   ├── rbipc_ipc.c      # SCM_RIGHTS socket passing for file descriptors
│   │   └── rbipc_pubsub.c   # Lock-free 1-to-N publish-subscribe multicast broker
│   ├── memory/              # Virtual memory and cache-bypassing streaming
│   │   ├── rbipc_cxl.c/.h   # Compute Express Link (CXL) DAX mapping and CLWB writebacks
│   │   ├── rbipc_mpk.c/.h   # Intel MPK/PKU user-space hardware protection key domain isolation
│   │   ├── rbipc_shm.c/.h   # POSIX shm / Linux memfd_create, layout geometry, F_ADD_SEALS
│   │   ├── rbipc_stream.c/.h# AVX-512, AVX2, and SSE2 non-temporal streaming store engines
│   │   └── rbipc_vmem.c/.h  # Dual-mapped mirroring and Linux 6.10+ mseal virtual memory sealing
│   ├── platform/            # Layer 0: C-standard, CPU architecture & hardware abstraction
│   │   ├── cstd/            # ISO C99–C2y polyfills, attributes, checked math, RAII scope guards
│   │   │   ├── rbipc_attr.h
│   │   │   ├── rbipc_cstd.h
│   │   │   ├── rbipc_math.h
│   │   │   └── rbipc_scope.h
│   │   ├── arch/            # CPU architecture backends (x86, ARM64, RISC-V/generic, CRC32C)
│   │   │   ├── rbipc_arch.h
│   │   │   ├── rbipc_arch_arm64.h
│   │   │   ├── rbipc_arch_generic.h
│   │   │   ├── rbipc_arch_x86.h
│   │   │   └── rbipc_crc32c_tables.h
│   │   └── hw/              # Dynamic runtime topology discovery & PAUSE spin calibration
│   │       └── rbipc_hardware.c/.h
│   └── sync/                # Low-latency hybrid synchronization hierarchy
│       ├── rbipc_futex.c/.h # Linux sys_futex (FUTEX_WAIT/WAKE) and Linux 5.16+ sys_futex_waitv
│       ├── rbipc_sync.c/.h  # Asymmetric Dekker barriers, bounded micro-pause, and adaptive backoff
│       └── rbipc_uintr.c/.h # Intel User Interrupts (UINTR) safe probe/stub (returns false until kernel UITT support)
├── benchmarks/              # Comprehensive benchmark suites and datasets
│   ├── architecture/        # Architectural evaluation modules (hugepages, pubsub, latency)
│   ├── competitors/         # Cross-system benchmarks (librbipc vs in-repo C rte_ring/Disruptor models, mqueue, AF_UNIX)
│   ├── deep_dive/           # Deep dive feature benchmarks (SIMD, leases, reactor, streaming)
│   ├── idle/                # Idle strategy benchmarks (passive futex vs busy-spin polling)
│   └── suite/               # Streaming throughput, payload scaling, and MPMC contention suites
├── tests/                   # 39 automated verification suites across 7 subsystems (100% pass)
├── tools/                   # Diagnostic and monitoring utilities (rbipc_stat, rbipc_telemetry_stress)
├── scripts/                 # Benchmarking harnesses, documentation bundlers, and symbol maps
├── ARCHITECTURE.md          # Comprehensive architectural specification and subsystem blueprints
├── BENCHMARKS.md            # Deep empirical benchmark analysis, perf profiling, and motivations
├── Doxyfile                 # Doxygen documentation configuration
├── Makefile                 # Modular build system (auto-selects -std=c2y → c23 → c2x → c17 → c11 → c99, -Werror)
├── librbipc.pc.in           # pkg-config package specification template
└── LICENSE                  # Apache 2.0 open-source software license
```

---

## Public API Quick Reference

### 1. Lifecycle & Configuration (`include/rbipc.h`)

| Function | Description |
| :--- | :--- |
| `rbipc_create` / `rbipc_create_ex` | Create an anonymous (`memfd_create`) or named (`shm_open`) ring buffer with explicit role flags. |
| `rbipc_attach` / `rbipc_attach_ex` | Attach to an existing named shared-memory ring buffer with CRC32C and layout verification. |
| `rbipc_attach_fd` / `rbipc_attach_fd_ex` | Attach directly to an inherited or socket-received (`SCM_RIGHTS`) shared-memory file descriptor. |
| `rbipc_detach` / `rbipc_destroy` | Detach handle, decrement active role counters, close descriptors, or unlink shared-memory segments. |
| `rbipc_signal_shutdown` / `rbipc_shutdown` | Set atomic shutdown flag and wake all blocked producers and consumers via `sys_futex_waitv`. |
| `rbipc_set_wait_policy` / `_get_wait_policy` | Configure wait policy (`RBIPC_WAIT_ADAPTIVE`, `RBIPC_WAIT_ZERO_SPIN`, `RBIPC_WAIT_HW_MONITOR`). |

### 2. Zero-Copy Single-Slot I/O (`include/rbipc.h`)

| Function | Description |
| :--- | :--- |
| `rbipc_reserve_write` / `_nonblock` / `_timeout` | Reserve a write ticket and obtain a direct zero-copy pointer (`void **out_buf`) to the slot buffer. |
| `rbipc_commit_write` / `rbipc_abort_write` | Publish a populated slot (`sequence = ticket + 1`), or mark an aborted slot as poisoned. |
| `rbipc_read_acquire` / `_nonblock` / `_timeout` | Acquire a read ticket and obtain a direct zero-copy pointer (`const void **out_buf`), length, and ticket. |
| `rbipc_read_release` | Recycle a consumed slot (`sequence = ticket + capacity`) and awaken waiting producers if space-blocked. |
| `rbipc_write` / `rbipc_read` | Convenience wrappers: reserve $\to$ `memcpy` $\to$ commit, and acquire $\to$ `memcpy` $\to$ release. |

### 3. B-Queue Vector Batching & Streaming Stores (`include/rbipc.h`)

| Function | Description |
| :--- | :--- |
| `rbipc_reserve_write_batch` / `_nonblock` / `_timeout` | Reserve up to `count` contiguous slots in a single atomic step, populating an array of `rbipc_iovec_t`. |
| `rbipc_commit_write_iovecs` / `rbipc_commit_write_batch` | Atomically commit a batch directly from `rbipc_iovec_t[]` (zero boilerplate) or parallel `tickets[]`/`lens[]` arrays with a single fence and coalesced wakeup. |
| `rbipc_abort_write_batch` | Safely poison a batch (or uncommitted tail) of reserved `rbipc_iovec_t[]` slots with a single coalesced fence and wakeup. |
| `rbipc_read_acquire_batch` / `_nonblock` / `_timeout` | Acquire up to `count` ready slots in a single atomic step, populating an array of `rbipc_rovec_t`. |
| `rbipc_read_release_rovecs` / `rbipc_read_release_batch` | Recycle a batch of consumed read slots directly from `rbipc_rovec_t[]` or a `tickets[]` array in a single atomic pass. |
| `rbipc_stream_copy` | Transfer data using AVX-512 (`_mm512_stream_si512`) / AVX2 (`_mm256_stream_si256`) / SSE2 non-temporal stores + `_mm_sfence()`. |
| `rbipc_write_stream` / `_nonblock` / `_timeout` | Reserve slot, stream payload directly to DRAM bypassing caches, and commit. |
| `rbipc_write_dma` / `_nonblock` / `_timeout` | Hardware DMA offload (Intel DSA) or streaming fallback with blocking, non-blocking, and bounded-timeout variants. |
| `rbipc_get_capacity` / `rbipc_get_slot_size` | O(1) pure getters for ring slot capacity and per-slot payload byte size. |

### 4. Reactor, Leases, Multicast Pub-Sub, & IPC Passing

| Function | Header | Description |
| :--- | :--- | :--- |
| `rbipc_enable_eventfd` / `rbipc_eventfd_drain` | `rbipc.h` | Bind `eventfd(2)` descriptor for `epoll(7)` / `io_uring` event loop integration. |
| `rbipc_set_lease_timeout` / `_revoke_expired_leases` | `rbipc.h` | Configure nanosecond consumer leases and revoke slots held by stalled consumers. |
| `rbipc_publish` / `rbipc_publish_batch` | `rbipc_pubsub.h` | Publish single or batched topic messages in 1-to-N lock-free multicast mode. |
| `rbipc_sub_create` / `rbipc_sub_poll` / `rbipc_sub_read` | `rbipc_pubsub.h` | Manage subscriber handles with independent cursors and automatic cursor lag clamping. |
| `rbipc_ipc_send_fds` / `rbipc_ipc_recv_fds` | `rbipc_ipc.h` | Transmit up to 253 file descriptors (`RBIPC_IPC_MAX_FDS`, stack fast path up to 8) across `AF_UNIX` sockets via `SCM_RIGHTS`. |
| `rbipc_strerror` / `rbipc_errno_to_status` / `rbipc_error_format` | `rbipc.h` | Diagnostics: human-readable status descriptions, errno$\to$status normalization for custom wait/I/O loops, and composite one-line diagnostics (`"<status> (system errno N: <errno description>)"`, thread-safe via `strerror_r`) for application logging. |

---

## Quick Start Example

```c
#include <rbipc.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  rbipc_ring_t *ring = NULL;

  // Create an anonymous shared memory ring buffer (1024 slots, 256 bytes per slot)
  // Configured in Combined Mode for ultra-low latency small messages
  int rc = rbipc_create_ex(NULL, 1024, 256,
                           RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED,
                           0660, &ring);
  if (rc != RBIPC_OK) {
    fprintf(stderr, "Failed to create ring: %s\n", rbipc_strerror(rc));
    return 1;
  }

  // Zero-Copy Producer: Reserve, populate directly in shared memory, commit
  void *write_buf = NULL;
  uint64_t write_ticket = 0;
  const char msg[] = "Hello from librbipc!";
  
  if (rbipc_reserve_write(ring, sizeof(msg), &write_buf, &write_ticket) == RBIPC_OK) {
    memcpy(write_buf, msg, sizeof(msg));
    rbipc_commit_write(ring, write_ticket, sizeof(msg));
  }

  // Zero-Copy Consumer: Acquire, read directly from shared memory, release
  const void *read_buf = NULL;
  uint32_t read_len = 0;
  uint64_t read_ticket = 0;

  if (rbipc_read_acquire(ring, &read_buf, &read_len, &read_ticket) == RBIPC_OK) {
    printf("Received (%u bytes): %s\n", read_len, (const char *)read_buf);
    rbipc_read_release(ring, read_ticket);
  }

  rbipc_detach(ring);
  return 0;
}
```

---

## Performance Summary

Measured empirically on the reference laptop (**Intel Core i5-6300U @ 2.40 GHz**, 2C/4T Skylake Mobile, Linux `7.2.9-2-cachyos` x86_64, AC Mode; datasets: `benchmarks/results/laptop/{competitors_benchmark,zero_spin_optimized,comprehensive_profiling_telemetry}.json`). **Context**: `librbipc` uses `RBIPC_WAIT_ADAPTIVE` with the explicit flags shown per row; `DPDK rte_ring` (`comp_dpdk.c`) and `LMAX Disruptor` (`comp_disruptor.c`) are in-repo C single-process busy-spin algorithmic reference implementations; `POSIX mqueue` and `AF_UNIX` invoke Linux kernel IPC syscalls. See **[`BENCHMARKS.md`](BENCHMARKS.md)** for full multi-host tables (including `home_pc` `i5-10400F` and 24-core `i9-14900`) and **[`PROFILING_ANALYSIS.md`](PROFILING_ANALYSIS.md)** for flamegraphs and hardware counters:

| Evaluation Dimension | `librbipc` Result | DPDK `rte_ring` (C model) | LMAX Disruptor (C model) | POSIX `mqueue` | `AF_UNIX` SOCK_DGRAM |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **1P-1C 64B Streaming (Zero-Trust, `flags=0`)** | **10.07 Mops/s** (614.4 MB/s) | N/A (No isolation) | N/A (No isolation) | 0.38 Mops/s | 0.50 Mops/s |
| **1P-1C 64B Streaming (Trusted)** | **9.58 Mops/s** (64B) / **9.66 Mops/s** (8B ptr) | 6.83 Mops/s | 5.47 Mops/s | 0.38 Mops/s | 0.50 Mops/s |
| **B-Queue Vector Batch (64B)** | **43.30 Mops/s** (B32) / **55.35 Mops/s** (B64) | 436.8 Mops/s (B32, 8B ptr in-proc) | 427.5 Mops/s (B32, 8B ptr in-proc) | N/A | N/A |
| **E2E Fork Multi-Process (Batch 32, Combined)** | **48.15 Mops/s** (20.77 ns/msg, 144 B) | N/A | N/A | N/A | N/A |
| **Half-RTT Ping-Pong Latency ($p50$)** | **92 ns** (Trusted) / **93 ns** (ZT) / 196 ns (Comb) | 201 ns | 123 ns | 4,217 ns | 4,934 ns |
| **Half-RTT Ping-Pong Latency (Min)** | **66 ns** (ZT) / **68 ns** (Trusted) | 127 ns | 111 ns | 3,485 ns | 3,748 ns |
| **Tail Latency ($p99.9$ / Max)** | **5.67 µs / 59.8 µs** (Combined) | 1.02 µs / 325 µs | 3.51 µs / 43.8 µs | 52.2 µs / 584 µs | 28.7 µs / 456 µs |
| **Contention Robustness (4P-4C, 8 threads on 4T)** | **0.98 Mops/s** (Combined) | 0.02 Mops/s (Collapsed) | 0.07 Mops/s (Collapsed) | Not measured | Not measured |
| **Idle CPU Utilization** | **0.2% CPU** (Adaptive Futex) | 97.6% (Busy-Spin) | 97.4% (Busy-Spin) | 94.9% (test loop) | 98.5% (test loop) |
| **Hardware `perf` IPC** | **1.59 IPC** (Isolated Batch 32) | Not measured | Not measured | Not measured | Not measured |
| **Branch Misprediction Rate** | **0.03%** (Isolated 8B/64B) / **0.11%** (Batch 32) | Not measured | Not measured | Not measured | Not measured |
| **Cache Miss Rate** | **0.62%** (Isolated Batch 32) | Not measured | Not measured | Not measured | Not measured |

---

## Build, Test, & Installation

### Prerequisites

A Linux distribution with any ISO C99-through-C2y/C26 C compiler (verified in CI/Docker across GCC 12–16 and Clang 17–23, glibc & musl libc; GCC 13+/Clang 18+ recommended for C23/C2y), `make`, and standard POSIX development headers. The `Makefile` automatically selects the **latest ISO C standard supported by `$(CC)`** (`-std=c2y → -std=c23 → -std=c2x → -std=c17 → -std=c11 → -std=c99`), layering each standard's best implementation (`<stdcountof.h>` `countof`, `<stdbit.h>`/`<stdckdint.h>`, `unreachable()`, `nullptr`, `[[nodiscard]]`, `{}` in C23/C2y; `<stdatomic.h>` in C11/C17; `__atomic_*` hardware memory-model builtins in C99). The repository itself is **strictly C-only**; public headers (`rbipc.h`, `rbipc_ipc.h`, `rbipc_pubsub.h`) are strictly namespace-clean (`RBIPC_*` macros only) and remain natively compatible with C99–C2y and C++11–C++23 (`make docker-cpp-compat`).

### Building

```bash
# Build static library, shared library, and all test suites (auto-selects latest C standard)
make -j$(nproc)

# Run complete test suite (46/46 unit, E2E, chaos, geometry, and concurrency tests)
make test

# Verify ABI v3 geometry & false-sharing invariants across 64 B and 128 B cache lines
make test-abi-geometry

# Verify all supported ISO C standards (C99, C11, C17, C23, C2y) with $(CC)
make test-cstd-matrix

# Docker multi-compiler & libc matrices (GCC 12-14, Clang 17-19, Alpine/musl, Fedora C2y, C++11-C++23)
make docker-matrix
make docker-musl
make docker-fedora
make docker-cpp-compat

# Build all benchmark suites
make -j$(nproc) bench

# Run comprehensive benchmark and hardware profiling suite with perf metrics
python3 scripts/run_comprehensive_suite.py
```

### Installation

```bash
sudo make install PREFIX=/usr/local
```

### Editor Tooling (clangd)

clangd resolves every source and header through `compile_commands.json`
(regenerated automatically as a dependency of `make all`, or explicitly via
`make compile_commands`). Before the first build, `compile_flags.txt` serves
as the fallback compile command; both mirror `Makefile INCLUDE_FLAGS`.
`.clangd` holds only LSP configuration (database location, diagnostics policy,
`-xc`/`-xc-header` language scoping) — include paths are deliberately not
duplicated there. If the editor reports `file not found` errors for repository
headers (e.g. after include-path changes), regenerate the database:

```bash
make compile_commands   # then restart the clangd language server
```

---

## License

Copyright © 2026 Christian Santarelli (`Seintian`). Licensed under the [Apache License, Version 2.0](https://www.apache.org/licenses/LICENSE-2.0).

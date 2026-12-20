# `librbipc` Architecture & Subsystems Specification

## 1. Architectural Philosophy & Core Tenets

`librbipc` is a zero-dependency, lock-free Inter-Process Communication (IPC) library written in ISO C23 for Linux. It provides a shared-memory ring buffer engineered for microsecond-scale user-space fast paths, zero idle CPU consumption during periods of inactivity, deterministic crash resilience, and multi-topology distribution.

The architecture is built on six fundamental design pillars:

1. **Lock-Free Multi-Producer / Multi-Consumer (MPMC) Fast Paths**:
   Eliminates centralized mutex locks, spinlock contention, and global head/tail Compare-And-Swap (CAS) bottlenecks. Instead, concurrent ticket allocation is decoupled from slot sequence turns, allowing arbitrary numbers of concurrent producers and consumers to advance independently.
2. **Deterministic Process Isolation & Zero-Trust Verification**:
   Unlike single-process concurrency queues (such as DPDK `rte_ring` or LMAX Disruptor) that operate under the assumption of mutually trusting threads, `librbipc` natively operates across distinct POSIX process boundaries (`memfd_create(2)`, `shm_open(3)`). The library provides defensive validation, lease tracking, and crash recovery mechanisms to protect against malicious, deadlocked, or crashed processes.
3. **Four-Tier Hybrid Synchronization**:
   Hot paths execute completely in user space with zero kernel system calls and zero hardware memory fences on commit and release. Under contention or vacancy, synchronization gracefully escalates through bounded micro-pauses, clock-gated hardware monitor-waits (`UMWAIT`, `WFET`), asymmetric Dekker memory barriers (`sys_membarrier`), and vectorized Linux 5.16+ `sys_futex_waitv` kernel sleep.
4. **Vectorized Amortization (B-Queue & SIMD Scanning)**:
   Atomic ticket allocation, memory fences, and sequence checks are amortized across batches of contiguous slots via B-Queue scatter-gather vector operations (`rbipc_reserve_write_batch`, `rbipc_read_acquire_batch`), with ergonomic descriptor-based commit/release wrappers (`rbipc_commit_write_iovecs`, `rbipc_read_release_rovecs`) and partial-batch abort (`rbipc_abort_write_batch`). Slot availability is checked in parallel using 512-bit AVX-512 (8 slots/cycle), 256-bit AVX2 (4 slots/cycle), SSE4.1, or 128-bit ARM64 NEON vector sequence scanners.
5. **Cache-Bypassing Non-Temporal Streaming Stores**:
   Large message transfers exceeding hardware-calibrated cache thresholds (dynamically set to 3/4 of L3 cache size with a 256 KiB floor) leverage CPU streaming store instructions (`_mm512_stream_si512`, `_mm256_stream_si256`, `_mm_stream_si128`, `stnp`), writing directly through Write-Combining (WC) buffers into memory. This eliminates Read-For-Ownership (RFO) bus transactions and prevents cache pollution of active application working sets.

6. **Progressive Hardware Feature Unlocking**:
   At startup and runtime, `librbipc` inspects host CPU capabilities (`CPUID`, `getauxval`) and kernel interfaces. Advanced hardware features—such as Intel WAITPKG (`UMWAIT`), ARM64 `FEAT_WFxT`, Intel MPK (`WRPKRU`), Linux `mseal`, `io_uring`, and `sys_futex_waitv`—are dynamically activated when present, falling back cleanly to portable POSIX primitives when absent.

---

## 2. Memory Layout & Cache-Line Geometry

All inter-process state in `librbipc` resides in a single, contiguous shared-memory segment. The memory layout is strictly partitioned and cache-line aligned (64 bytes on x86-64 and ARM64) to eliminate false sharing between independent cores and CPU sockets.

```txt
+-------------------------------------------------------------------------+
|        Shared Memory Segment Layout (ABI v3, RBIPC_CACHE_LINE Aligned)  |
+-------------------------------------------------------------------------+
| [1] Control Header (rbipc_shm_header_t, 12 * RBIPC_CACHE_LINE = 768 B)  |
|     - Cache Line  0: Magic, ABI v3, Flags, Layout Geometry, CRC32C      |
|     - Cache Lines 1-2: write_ticket (+ spatial prefetcher guard line)   |
|     - Cache Lines 3-4: read_ticket  (+ spatial prefetcher guard line)   |
|     - Cache Lines 5-8: futex_seq, futex_waiters, write_futex_seq,       |
|                        write_waiters (1 isolated cache line each)       |
|     - Cache Line  9: Compacted Cold Lifecycle & Lease Configuration     |
|     - Cache Line 10: Telemetry & Crash-Recovery Audit Counters          |
|     - Cache Line 11: Dedicated Signaling, Wait-Free & UINTR Coordination|
+-------------------------------------------------------------------------+
| [2] Slot Descriptor Array (rbipc_slot_t[capacity])                      |
|     - Exactly RBIPC_CACHE_LINE bytes/slot (64 B or 128 B)               |
|     - sequence, state, producer_pid, len, consumer_pid, acquire_ts      |
+-------------------------------------------------------------------------+
| [2b] Optional Wait-Free Help Array (when RBIPC_FLAG_WAIT_FREE)          |
|     - rbipc_help_slot_t[RBIPC_HELP_MAX_PEERS] (Nikolaev wCQ helping)    |
+-------------------------------------------------------------------------+
| [2c] Optional SoA Contiguous Arrays (when RBIPC_FLAG_SOA)               |
|     - _Atomic uint64_t soa_seqs[capacity] (cache-line aligned)          |
|     - _Atomic uint32_t soa_lens[capacity] (cache-line aligned)          |
+-------------------------------------------------------------------------+
| [3] Payload Data Buffer Array (uint8_t[capacity * aligned_slot_size])   |
|     - Page/hugepage-aligned contiguous data buffers                     |
|     - Optional 2x virtual memory mirroring for wrap-around continuity   |
+-------------------------------------------------------------------------+
```

### 2.1 The Control Header (`rbipc_shm_header_t`, ABI v3)

In ABI v3 (`RBIPC_VERSION = 3`), the control header occupies **12 cache lines** (`12 * RBIPC_CACHE_LINE`, i.e., 768 bytes on 64-byte x86-64/ARM64 hosts or 1,536 bytes on 128-byte Apple/ThunderX/PowerPC hosts) at byte offset 0 of the shared memory region, enforced by compile-time `static_assert` invariants:

- **Cache Line 0 (Static Metadata & Verification)**: Magic (`RBIPC_MAGIC`), ABI version (`3`), mode flags (including `RBIPC_FLAG_SOA` and `RBIPC_FLAG_CACHE_REMAP`), capacity, mask, aligned slot size, offsets, and hardware CRC32C.
- **Cache Lines 1–4 (2×-Line-Separated Monotonic Fast-Path Tickets)**: `write_ticket` (line 1 + spatial guard line 2) and `read_ticket` (line 3 + spatial guard line 4) are separated by `2 * RBIPC_CACHE_LINE` (128 B on x86-64/ARM64) to eliminate Intel L2 adjacent-cache-line spatial prefetcher false sharing. Threads additionally maintain a 4-slot ABA-free thread-local **FastForward shadow bound cache** (`rbipc_io_tls_shadow()`, keyed by monotonic `ring->handle_id`) to eliminate cross-thread false sharing even when sharing one handle.
- **Cache Lines 5–8 (Isolated Futex Notification Subsystem)**: `futex_seq`, `futex_waiters`, `write_futex_seq`, and `write_waiters` each occupy a dedicated cache line.
- **Cache Line 9 (Compacted Cold Lifecycle & Configuration)**: Consolidates 5 rarely-mutated fields (`shutdown_flag`, `active_producers`, `active_consumers`, `eventfd_waiters`, `lease_timeout_ns`) onto a single cache line.
- **Cache Line 10 (Telemetry & Audit Counters)**: `poisoned_slots_count`, `dead_producers_recovered`, `dead_consumers_recovered`, `leases_revoked_count`, and `ticket_holes_healed`.
- **Cache Line 11 (Dedicated Signaling, Wait-Free & UINTR Coordination)**: Dedicated `eventfd_signaled` (replacing legacy bit-30 overloading on `eventfd_waiters`), `active_help_requests` (replacing legacy `help_slots[0].reserved0` overloading), `uintr_waiter_mask` (64-peer UINTR waiter bitmask), and `uintr_peer_count`.

When `RBIPC_FLAG_CACHE_REMAP` (`RBIPC_MODE_CACHE_REMAP`) is enabled and `capacity >= 2 * (RBIPC_CACHE_LINE / sizeof(uint64_t))`, logical tickets are mapped to physical slot/SoA indices via a bijective bit-rotation (`rbipc_ring_slot_idx` / `rbipc_hdr_slot_idx`, with precomputed `remap_line_mask` and `remap_shift_lo`) that rotates the low cache-line-index bits into the high bits, placing consecutive tickets on disjoint cache lines in `soa_seqs` to eliminate write-write `HITM` false sharing under single-slot MPMC (`batch=1`) contention (measured **+51.9%** 1P-1C / **+8.1%** 2P-2C on `Ptr-8B` Skylake i5-6300U). Payload buffers in `data_map` remain linear (`ticket & cached_capacity_mask`) because every slot is already `RBIPC_CACHE_LINE`-aligned (zero false sharing), preserving hardware stream prefetching, TLB locality, and 2× `RBIPC_VMem` wrap-around continuity. For vectorized batch workloads (`batch >= 8`), omit `RBIPC_FLAG_CACHE_REMAP` so `soa_seqs` stays contiguous for AVX2/AVX-512 SIMD scanning (4 contiguous cache lines vs. 32 disjoint lines per Batch-32).

When `RBIPC_FLAG_SOA` is enabled, two cache-line-aligned contiguous arrays are appended to the metadata region immediately after `slots` (and optional `help_slots`): `_Atomic uint64_t soa_seqs[capacity]` (8 sequences per 64 B cache line) followed by `_Atomic uint32_t soa_lens[capacity]` (16 lengths per 64 B cache line). When paired with `RBIPC_FLAG_TRUSTED`, `soa_seqs` and `soa_lens` become authoritative on the hot path—enabling zero-slot-touch unpacked SoA and single-instruction `_mm256_loadu_si256` / `_mm512_loadu_si512` / `vld1q_u64` SIMD batch scanning. In Zero-Trust + SoA mode, `soa_seqs` is mirrored atomically alongside `slots[idx].sequence` across all I/O and audit crash-recovery paths.

### 2.2 Slot Descriptor Layout (`rbipc_slot_t`)

Each slot descriptor is padded and aligned to exactly `RBIPC_CACHE_LINE` bytes (`static_assert(sizeof(rbipc_slot_t) == RBIPC_CACHE_LINE)`):

```c
typedef struct {
  RBIPC_ALIGNAS(RBIPC_CACHE_LINE) RBIPC_ATOMIC(uint64_t) sequence;
  RBIPC_ATOMIC(uint32_t) state;
  RBIPC_ATOMIC(uint32_t) producer_pid;
  RBIPC_ATOMIC(uint32_t) len;
  RBIPC_ATOMIC(uint32_t) consumer_pid;
  RBIPC_ATOMIC(uint64_t) acquire_timestamp_ns;
#if RBIPC_CACHE_LINE > 32U
  uint8_t _pad[RBIPC_CACHE_LINE - 32U];
#endif
} rbipc_slot_t;
```

- In **Tier 1 (Zero-Trust)**: Producers and consumers verify both `sequence` turn progression and the explicit `state` transition (`EMPTY` $\to$ `RESERVED` $\to$ `COMMITTED`), recording process IDs and acquisition timestamps for audit and recovery. (The intermediate `RESERVING` state is written in production only by the PubSub publisher path — a blind in-progress mark whose correctness is anchored in the seqlock sequence word, not the Tier-1 state field; the single-slot and batch fast paths transition directly from `EMPTY` to `RESERVED`.)
- In **Tier 2 (Trusted Mode)**: `state`, PIDs, and timestamps are bypassed. Slot lifecycle is governed strictly by the monotonic `sequence` turn counter.
- In **Tier 3 (Packed Mode)**: Sequence turn (48 bits), payload length (12 bits), and slot state (4 bits) are compressed into the single 64-bit `sequence` word.

### 2.3 Transparent HugePages & Virtual Memory Mirroring

To minimize Translation Lookaside Buffer (TLB) misses:

- **Autonomous Dynamic THP**: `librbipc` aligns allocations to 2 MB boundaries and advises the Linux virtual memory subsystem via `madvise(addr, len, MADV_HUGEPAGE)`. On modern Linux kernels, the Transparent Hugepage daemon (khugepaged) promotes these anonymous shared mappings to 2 MB Page Middle Directory (PMD) entries.
- **HugeTLB Static Pages (`RBIPC_FLAG_HUGETLB`)**: Applications requiring deterministic latency can pass `RBIPC_FLAG_HUGETLB` to allocate backed 2 MB or 1 GB HugeTLB pages via `memfd_create(..., MFD_HUGETLB | MFD_HUGE_2MB)`, reducing TLB lookups by 512×.
- **Virtual Memory Double-Mapping**: Contiguous ring buffer mirroring creates two consecutive virtual address mappings of the same physical payload pages. This allows linear zero-copy scatter-gather operations across circular buffer wrap-around boundaries without manual chunk splitting.

---

## 3. Execution Modes & Trust Hierarchy

`librbipc` supports distinct execution tiers configured via creation flags (`RBIPC_FLAG_*`). This allows developers to select the exact balance of performance, process isolation, and payload packing required for their deployment environment.

```txt
+-------------------------------------------------------------------------------+
|                        librbipc Execution Mode Hierarchy                      |
+-------------------------------------------------------------------------------+
| Tier 1: Zero-Trust Isolation (Flag: 0)                                        |
|   - Adversarial multi-process isolation, PID tracking, CAS-elided validation  |
|   - Consumer lease enforcement, automatic slot poisoning & hole healing       |
+-------------------------------------------------------------------------------+
| Tier 2: Trusted Mode (Flag: RBIPC_FLAG_TRUSTED)                               |
|   - Single-tenant / trusted container environments                            |
|   - Pure Vyukov turn sequence parity (matches DPDK rte_ring semantics)         |
|   - Eliminates intermediate state machines; 2 atomic stores (len + sequence)    |
+-------------------------------------------------------------------------------+
| Tier 3: Packed Descriptor Mode (Flag: RBIPC_FLAG_PACKED)                      |
|   - Bit-packed 64-bit descriptor: [48-bit seq | 12-bit len | 4-bit state]     |
|   - Single atomic 64-bit store publication and release                        |
|   - Maximum payload size: 4095 bytes (ideal for low-latency messaging)        |
+-------------------------------------------------------------------------------+
| Combined Mode (Flags: RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED)                  |
|   - Combines pure turn sequencing with 64-bit descriptor packing              |
|   - Single-instruction commit/release for payloads <= 4095 B                  |
+-------------------------------------------------------------------------------+
| Bounded Wait-Free Helping Mode (Flag: RBIPC_FLAG_WAIT_FREE)                   |
|   - Nikolaev wCQ O(P) announcement array for preemptible threads              |
|   - Starvation-free guarantees under heavy OS CPU oversubscription            |
|     (active since v3.1.0 — production post side wired, see §3.5)              |
+-------------------------------------------------------------------------------+
```

### 3.1 Tier 1: Zero-Trust Multi-Process Isolation (Default, `0`)

In adversarial multi-tenant deployments or multi-process architectures where processes may crash, stall, or terminate unexpectedly, Tier 1 enforces zero-trust safety:

- **CAS-Elided Validation**: Uses monotonic ticket reservation paired with slot state transitions.
- **Process PID Attribution**: The reserving producer writes its PID into `slot->producer_pid`. If the producer crashes before committing, background consumers detect the dead process via `pidfd_open(2)` or `kill(pid, 0)` and mark the slot as `RBIPC_SLOT_POISONED`.
- **Consumer Lease Tracking**: Consumers update `slot->acquire_timestamp_ns`. If a consumer stalls or crashes past the configured lease duration (`rbipc_set_lease_timeout`), the supervisory audit engine revokes the slot and restores ring availability.

### 3.2 Tier 2: Trusted Mode (`RBIPC_FLAG_TRUSTED`)

When processes run within a mutually trusted perimeter (such as microservices in the same security enclave or high-performance financial execution engines), the overhead of PID recording, lease timestamps, and multi-field state machines can be safely eliminated:

- Slot transitions rely entirely on Dmitry Vyukov's MPMC turn algorithm:
  - **Slot Vacant for Producer**: `sequence == ticket`
  - **Slot Ready for Consumer**: `sequence == ticket + 1`
  - **Slot Recycled by Consumer**: `sequence == ticket + capacity`
- Reduces slot metadata writes from 5 fields (state, PIDs, timestamp, length, sequence) down to 2 atomic stores (`len` + `sequence`, or 1 single atomic store when combined with `RBIPC_FLAG_PACKED`), cutting latency and eliminating cache contention.

### 3.3 Tier 3: Packed Descriptor Mode (`RBIPC_FLAG_PACKED`)

For messages up to 4095 bytes, Tier 3 packs sequence, length, and state into a single 64-bit atomic integer:

$$\text{sequence\_word} = (\text{sequence} \ll 16) \mid ((\text{length} \ \& \ 0\text{xFFF}) \ll 4) \mid (\text{state} \ \& \ 0\text{xF})$$

- **Publication**: `rbipc_slot_commit_packed` publishes the message with a single 64-bit atomic store with `memory_order_release`.
- **Acquisition**: `rbipc_slot_unpack_seq` and `rbipc_slot_unpack_len` extract sequence and length directly without reading separate struct fields.
- **Cachefootprint**: Keeps descriptor metadata entirely within the CPU core's register file and L1 cache.

### 3.4 Combined Mode (`RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED`)

Combining Tier 2 and Tier 3 delivers the optimal configuration for small, ultra-low-latency IPC:

- Single-instruction publication via packed 64-bit descriptors.
- Zero PID or lease bookkeeping overhead.
- Direct turn sequence progression achieving sub-100 ns round-trip latency.

### 3.5 Wait-Free Helping Mode (`RBIPC_FLAG_WAIT_FREE`) — active since v3.1.0

For systems running under strict real-time deadlines or extreme core oversubscription, `librbipc` implements the **Nikolaev wCQ (Wait-Free Cyclic Queue)** helping algorithm, fully wired into production as of v3.1.0 (ROADMAP 20.6; the engine shipped dormant in v3.0.0 per the 20.5g decision):

- **Post side (production)**: every WRITE commit on a WAIT_FREE ring goes through `rbipc_waitfree_write_commit_help()` (`src/io/rbipc_io.c` → `rbipc_write_timeout`): the producer stages the payload into the slot buffer, announces the pending turn in its help-table entry (descriptor: ticket + length), attempts its own commit, and retires the announcement. Symmetrically, every read release goes through `rbipc_waitfree_read_release_help()` (`rbipc_read_timeout`): the consumer posts a `RBIPC_HELP_OP_READ_RELEASE` request **after** its payload copy and attempts its own release. `hdr->active_help_requests` (cache line 11) counts pending announcements.
- **Help side (armed at all 12 slow-path sites)**: before suspending on a futex, a WAIT_FREE-ring thread calls `rbipc_waitfree_cooperative_help()` — 5 sites in `src/io/rbipc_io.c`, 6 in `src/io/rbipc_batch.c`, plus the write-reserve slow path. The scan exits in one acquire-load when no request is pending (the steady-state fast-path skip), otherwise claims a POSTED entry and executes it: for WRITE, it publishes the commit of the staged payload (`rbipc_commit_write_nohelp`); for READ_RELEASE, it performs the release (`rbipc_read_release`) on the stalled consumer's behalf.
- **Arbitration**: poster-vs-helper-vs-poisoner races resolve through the existing slot state/sequence CAS — a helper that wins the commit race is reported to the poster as success, a poisoner that wins as `RBIPC_ERR_BUSY` (the caller re-reserves, matching the non-helped path). The abort-vs-helper interaction is `rbipc_waitfree_cancel_write_help()` (M-d protocol), which now has real production posts to neutralize. Because the lifecycle state word is turn-agnostic, the release-side vacate claim carries a post-claim sequence re-verification with a provably-convergent undo (`rbipc_slot_release_claim_undo`), and the acquisition side heals the one provable torn state (`rbipc_slot_heal_committed_state`: EMPTY at `sequence == ticket + 1`); `rbipc_slot_mark_reserved` and the hole healer accept a stale COMMITTED at a verified-vacant sequence, so no interleaving of a preempted releaser with turn recycling can corrupt or stall the ring.
- **Staging contract**: a POSTED WRITE descriptor implies the payload is already in the slot buffer (the reservation verified vacancy before staging), so helpers commit without a staging copy; `inline_staging` is no longer part of the protocol and remains reserved ABI v3 geometry.
- **Guarantee and boundaries**: helping assists threads stalled *mid-operation* (preempted between reservation and commit, or between payload copy and release); it cannot conjure ring space for a producer blocked on a FULL ring. A peer's assistance is bounded by the $\mathcal{O}(P)$ announcement scan, delivering the deterministic step bound that eliminates starvation and $p99.999$ tail spikes under OS preemption. Two documented fail-open boundaries: when the 64-entry help table is saturated, posters fall back to the plain (correct, non-helped) commit/release path; and cross-process READ-release help is not renderable on leased rings (the lease CAS expects the poster's pid) — such requests revert to POSTED and complete when the poster is scheduled.

### 3.6 Hardware Write-Isolation (`RBIPC_FLAG_ISOLATED`) & the MPK Read Latch

Under `RBIPC_FLAG_ISOLATED`, the payload data region is mapped into a dedicated Intel Memory Protection Keys (MPK/PKU) domain via `pkey_alloc(2)` and the mapping is additionally sealed (`mseal(2)`, Linux 6.10+). The default PKRU state for every thread disables both access (AD) and write (WD) for the data key, so any stray pointer dereference into the shared region faults deterministically with `SEGV_PKUERR` instead of silently corrupting ring state; write access exists only inside the scoped `rbipc_mpk_allow_write()` / `rbipc_mpk_deny_write()` window (or its RAII `RBIPC_MPK_WRITE_SCOPE` guard), with per-key nesting depth so interleaved windows across multiple isolated rings never clobber each other's protection bits.

**One-Way Read Latch (`rbipc_mpk_allow_read`)**: Isolated reads are zero-copy — `rbipc_sub_poll()`, `rbipc_sub_poll_batch()`, `rbipc_io_finish_read()`, and the batch read-acquisition path return raw pointers into the protected data region that the caller dereferences **after** the call returns (e.g. the descriptors of `rbipc_sub_poll_batch` are consumed post-return). Read access must therefore remain enabled across the call boundary, and issuing `rbipc_mpk_allow_read()` is a deliberate **one-way per-thread latch**:

- It clears only the PKRU **AD** bit for the data key; the **WD** bit stays set (`src/memory/rbipc_mpk.h` documents the contract; the implementation toggles `RBIPC_PKRU_ACCESS_BIT` exclusively).
- There is intentionally **no `deny_read()` counterpart**: write isolation is preserved on every path by the WD bit, which is dropped only inside the scoped write window. A deny on any post-latch exit would fault the already-returned zero-copy descriptors with `SEGV_PKUERR` — a new bug, not a hardening.
- Its purpose is to prevent spurious `SEGV_PKUERR` faults in **pre-existing** sibling threads (created before `pkey_alloc()`, which start with both AD=1 and WD=1 for the newly allocated key).
- Consequently every post-latch exit path — including the poisoned/oversized early breaks in `rbipc_sub_poll` / `rbipc_sub_poll_batch` — leaves PKRU state identical to the normal success exit (AD cleared once, WD still set), so the write-integrity isolation contract holds unconditionally.

---

## 4. Synchronization Engine: 4-Tier Zero-Spin Architecture

Traditional IPC mechanisms face a strict dilemma: busy-spinning yields sub-microsecond latency but wastes 100% of CPU cores, while standard semaphore/mutex locks avoid CPU waste but incur thousands of nanoseconds in kernel context switches.

`librbipc` resolves this trade-off through an adaptive 4-tier synchronization hierarchy:

```txt
Fast Path: Slot Available
   │
   ├──► User-Space Direct Access (0 Syscalls, 0 Fences)
   │
Slow Path: Contention or Starvation
   │
   ├──► Tier 0: Bounded Micro-Spin ([32, 256] pause/yield cycles, ~1,000 ns)
   │
   ├──► Tier 1: Hardware-Assisted Wait (Intel UMWAIT C0.1 2 µs / C0.2 5 µs / ARM64 WFET)
   │
   ├──► Tier 2: Asymmetric Dekker Barrier (Linux sys_membarrier, 0 fences on fast path)
   │            Vectorized Linux 5.16+ sys_futex_waitv (Direct slot monitoring)
   │
   └──► Tier 3: Passive Kernel Sleep (Linux SYS_futex)
                Idle CPU utilization drops to ~0.2% (measured on laptop & home_pc)
```

### 4.1 Tier 0: Dynamically Calibrated Bounded Micro-Spin

When a thread encounters a slot whose sequence turn is in-flight, it enters a short, hardware-calibrated pause loop (`RBIPC_WAIT_ADAPTIVE`):

- At startup (`rbipc_get_hardware_profile`), `librbipc` warms up the core (64 `PAUSE` iterations), benchmarks 256 iterations of `rbipc_cpu_pause()` (`_mm_pause` on x86-64, `yield` on ARM64, `pause` on RISC-V) against `CLOCK_MONOTONIC`, and computes a spin budget targeting ~1,000 ns (clamped to `[32, 256]`), automatically adapting across Skylake (~140-cycle `PAUSE`), Alder/Raptor Lake (~40-cycle `PAUSE`, including `powersave`-governor idle-clock starts), AMD Zen, and ARM64 without brittle CPUID model tables.
- Catches near-instantaneous memory publication from adjacent cores without relinquishing CPU pipeline slots or incurring OS scheduling overhead.

### 4.2 Tier 1: Hardware-Assisted Monitor Wait

If the micro-spin loop expires and hardware support is detected:

- **Intel WAITPKG (`UMONITOR` + `UMWAIT`)**: Arms hardware cache-line monitoring on the sequence address (`UMONITOR`) and enters the low-latency C0.1 (`RBIPC_WAIT_ADAPTIVE`, 2 µs window via `RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS`) or C0.2 (`RBIPC_WAIT_HW_MONITOR`, 5 µs window via `RBIPC_HW_WAIT_TIMEOUT_NS`) power state (`UMWAIT`) using kHz-precision TSC deadlines (`rbipc_tsc_freq_khz()`), resuming in user space without kernel intervention when the monitored cache line is modified or the TSC deadline expires.
- **ARM64 FEAT_WFxT (`WFET`)**: Leverages timed event wait instructions matched against virtual counter `CNTVCT_EL0`, pausing execution until cache-line invalidation or timer expiration.

### 4.3 Tier 2: Asymmetric Dekker Synchronization (`sys_membarrier`)

To eliminate hardware memory fence instructions (`MFENCE`) on the high-frequency commit/release fast paths, `librbipc` implements asymmetric memory barriers:

- **Fast Path (Commit & Release)**: Uses lightweight release semantics (`memory_order_release`) paired with `rbipc_sync_fast_wake_fence()`. When expedited `sys_membarrier` (`MEMBARRIER_CMD_GLOBAL_EXPEDITED`) is registered, this emits only a zero-cost compiler barrier (`atomic_signal_fence(memory_order_seq_cst)`); in restricted environments where `sys_membarrier` is unavailable (e.g., seccomp sandboxes), it automatically degrades to a full `atomic_thread_fence(memory_order_seq_cst)` so Dekker ordering remains sound without `MEMBARRIER_CMD_GLOBAL` RCU stalls.
- **Slow Path (Waiter Sleep)**: Before sleeping, the waiting thread registers itself in `hdr->futex_waiters` or `hdr->write_waiters` and invokes Linux `sys_membarrier(MEMBARRIER_CMD_GLOBAL_EXPEDITED, 0, 0)`. This system call forces a hardware memory barrier across all registered CPU cores, ensuring sequential consistency without penalizing producers and consumers on the fast path.

### 4.4 Tier 3: Vectorized `sys_futex_waitv` & `SYS_futex`

When a thread must enter deep suspension:

- **Linux 5.16+ `futex2` (`sys_futex_waitv`)**: Wakes up directly on slot sequence changes. Vectorized monitoring checks the slot sequence turn (`slot->sequence`), the cooperative `shutdown_flag`, and proxy sequence counters simultaneously in a single system call.
- **Legacy Linux 2.6+ `SYS_futex`**: Falls back to 32-bit proxy words (`hdr->futex_seq`, `hdr->write_futex_seq`) using direct user-space `atomic_fetch_add_explicit(..., memory_order_release)` paired with `FUTEX_WAKE` (deliberately avoiding `FUTEX_WAKE_OP` signed-overflow hazards at $2^{31}$).
- **Result**: Idle CPU utilization drops to **0.2%** (measured in `benchmarks/results/laptop/competitors_benchmark.json` and `benchmarks/results/home_pc/competitors_benchmark.json`).

---

## 5. High-Throughput I/O & Subsystems

### 5.1 Zero-Copy Single-Slot I/O

The core I/O API operates entirely without intermediate buffer allocations:

```c
// Producer: Zero-Copy Write Reservation
void *buf = NULL;
uint64_t ticket = 0;
int rc = rbipc_reserve_write(ring, payload_len, &buf, &ticket);
if (rc == RBIPC_OK) {
  // Populate payload directly into shared memory
  populate_data(buf, payload_len);
  rbipc_commit_write(ring, ticket, payload_len);
}

// Consumer: Zero-Copy Read Acquisition
const void *in_buf = NULL;
uint32_t in_len = 0;
uint64_t read_ticket = 0;
int rc = rbipc_read_acquire(ring, &in_buf, &in_len, &read_ticket);
if (rc == RBIPC_OK) {
  // Consume data directly from shared memory
  process_data(in_buf, in_len);
  rbipc_read_release(ring, read_ticket);
}
```

### 5.2 B-Queue Vector Batching & SIMD Scanning

Single-slot operations incur atomic instruction overhead for every message. For maximum throughput, `librbipc` provides **B-Queue Scatter-Gather Vector Batching**:

- **Atomic Reservation Amortization**: `rbipc_reserve_write_batch` reserves up to $K$ contiguous slots with a single `atomic_fetch_add` on `write_ticket`.
- **Batched Waiter Notification**: Producers commit all $K$ slots and issue a single waiter check and futex wakeup.
- **SIMD Sequence Scanning**: Available slot sequences are scanned using 512-bit AVX-512 (`_mm512_cmpeq_epi64_mask`, checking 8 slots per CPU cycle), 256-bit AVX2 (`_mm256_cmpeq_epi64`, checking 4 slots per CPU cycle), SSE4.1, or ARM64 NEON intrinsics.
- **Ergonomic Descriptor-Based Commit, Abort & Release**: `rbipc_commit_write_iovecs()` and `rbipc_read_release_rovecs()` commit and release batches directly from the `rbipc_iovec_t` / `rbipc_rovec_t` descriptors populated by `rbipc_reserve_write_batch` / `rbipc_read_acquire_batch` (each descriptor already carries the slot's `ticket` and written byte length, eliminating auxiliary `tickets[]` / `lens[]` stack arrays and extraction loops; `rbipc_read_release_rovecs` handles poisoned slots with `buf == NULL` seamlessly). `rbipc_abort_write_batch()` safely poisons the uncommitted tail of a partially populated batch so consumers never stall on a missing sequence number, emitting a single coalesced CXL fence, MPK write-deny, futex wake, and reactor signal for the entire batch.
- **Geometry Introspection**: Attach-time validated geometry is queryable without touching the live shared header via `rbipc_get_slot_size()` (maximum payload bytes per slot) and `rbipc_get_capacity()` (power-of-two slot count), matching the `cached_slot_size` / `cached_capacity` values used for all internal indexing.

### 5.3 Non-Temporal Streaming Stores

For bulk payloads, `librbipc` provides cache-bypassing non-temporal streaming copies (`rbipc_stream_copy`):

- **Hardware-Calibrated Threshold**: Activates dynamically when payload size exceeds 3/4 of L3 cache size (with a calibrated 256 KiB minimum floor) to avoid cache thrashing.
- **Microarchitectural Acceleration**: Employs 512-bit AVX-512 (`_mm512_stream_si512`), 256-bit AVX2 (`_mm256_stream_si256`), 128-bit SSE2 (`_mm_stream_si128`), or ARM64 non-temporal pairs (`stnp`).
- Bypasses L1, L2, and L3 caches, writing directly to DRAM via CPU Write-Combining buffers.
- Concludes with an `_mm_sfence()` store fence (or `dmb ishst` on ARM64) to ensure global memory visibility before sequence turn commitment.
- Prevents high-bandwidth IPC streams from evicting application hot-sets, hash tables, and instruction caches.

### 5.4 Asynchronous Eventfd Reactor

For integration into event loops (`epoll`, `poll`, `io_uring`):

- `rbipc_enable_eventfd(ring, &out_fd)` binds an internal non-blocking `eventfd(2)` descriptor to ring buffer notifications.
- **Reactor topology contract (single shared eventfd, single draining waiter)**: the signal path writes to the *committing handle's* bound descriptor and is coalesced by the shared NAPI-style latch (`hdr->eventfd_signaled`), so all participating handles must bind the **same** eventfd object — create it in one process and transmit it to peers via SCM_RIGHTS (§5.6), or bind the peer-created fd via `rbipc_set_eventfd()`. Handles bound to different eventfd objects only ever wake their own reactor (a reactor waiting on a second eventfd object stalls until a commit from a handle bound to that object), and a second concurrent drainer would consume the peer's counter value and miss the edge. Drain exclusively from the designated reactor thread via `rbipc_eventfd_drain()`.
- When reactor waiters are registered, producers emit a single NAPI-style edge-coalesced `write(event_fd, &1, 8)` by latching bit 30 (`RBIPC_EVENTFD_SIGNALED_BIT = 1U << 30U`) of `hdr->eventfd_waiters`, skipping redundant syscalls across bursts until the consumer calls `rbipc_eventfd_drain(ring)` to drain and re-arm the latch with `memory_order_seq_cst`.
- **Inter-Process Descriptor Transmission**: Because file descriptors are private to each process's file table, raw `eventfd` integers cannot be shared directly via shared memory. In multi-process topologies, the creating process transmits the descriptor across a UNIX domain socket via ancillary messages (`SCM_RIGHTS`) using `rbipc_ipc_send_fds()` / `rbipc_ipc_recv_fds()`, and the peer process attaches it to its ring handle via `rbipc_set_eventfd()`.

### 5.5 Lock-Free 1-to-N Multicast Publish-Subscribe

`librbipc` extends the ring buffer into a lock-free multicast topic broker (`rbipc_pubsub.h`):

- A single publisher broadcasts messages across $N$ independent consumers.
- Each subscriber maintains an independent `rbipc_sub_t` handle tracking its local cursor sequence.
- **Wait-Free Polling & Seqlock Tear-Free Validation**: Subscribers read messages non-destructively without modifying ring state via `rbipc_sub_poll()`, verify post-read integrity against fast-publisher wrap-around via `rbipc_sub_validate()`, or use the combined seqlock-verified copy helper `rbipc_sub_read_copy()`.
- **Automatic Lag Clamping**: If a slow subscriber falls behind the publisher by more than `capacity` slots, the library automatically clamps its cursor to the oldest available valid slot, notifying the application of skipped messages via `RBIPC_ERR_OVERFLOW`.
- **Publication ownership arbitration (CAS on the seqlock word)**: `rbipc_pubsub_publish_slot` validates the publish with a CAS from the reservation's in-progress word (`pack(ticket, 0, RESERVED)` / `ticket`) to the committed turn, so a publisher stalled longer than the ring capacity — overtaken and overwrite-wrapped by later publishers — fails closed (`RBIPC_ERR_BUSY` from `rbipc_publish_commit` / `rbipc_publish_abort`; per-turn in `rbipc_publish_batch`) instead of regressing the seqlock word to a stale turn. The blind in-progress mark stays: the seqlock word is the pubsub arbiter, and a mark lost to an overtaking publisher is harmless because the stale reservation's CAS can no longer succeed.
- **Subscriber slow-path crash recovery (dormant wCQ heal)**: PubSub publishers never run the audit engine, so a publisher dying between the write-ticket FAA and the commit would freeze subscribers at `RBIPC_ERR_EMPTY` forever. The subscriber slow path (`rbipc_sub_poll` / `rbipc_sub_poll_batch`) heals the two death windows: an in-progress mark owned by a provably dead publisher is poisoned via the pidfd-audited `rbipc_audit_recover_dead_producer_ex` (no grace period — a live slow publisher is never disturbed), and a stale hole (death between the FAA and the mark) is poisoned after the audit hole-heal grace with a CAS on the seqlock word itself, then reported as `RBIPC_ERR_POISONED`.
- **Seqlock tear re-validation**: on non-packed rings `state`/`len` live in separate words from the sequence, so the ready path re-loads the sequence word and requires it to be unchanged after reading state/len — a returned record is never a mixed-generation tear (packed rings derive state/len from the sequence word itself and cannot tear).

### 5.6 UNIX Domain Socket SCM_RIGHTS FD Passing

For capability-based security architectures:

- Anonymous shared memory rings created via `memfd_create` possess no `/dev/shm` filesystem path.
- `rbipc_ipc_send_fds` and `rbipc_ipc_recv_fds` transmit up to 253 file descriptors (`RBIPC_IPC_MAX_FDS`, stack fast path up to 8) across UNIX domain sockets via `SCM_RIGHTS`.
- Allows completely unprivileged processes running inside Linux namespaces/containers to share memory without shared filesystem mounts.

### 5.7 Hardware DMA Offload (Intel DSA)

On hosts with Intel Data Streaming Accelerator (DSA) work queues (`/dev/dsa/wq*`), bulk payload writes can be offloaded from the CPU: `rbipc_write_dma()` reserves a slot, dispatches the copy to a DSA work queue via `movdir64b`, polls the 32-byte-aligned completion record with acquire ordering, and publishes the sequence turn on completion. The API family covers three scheduling policies — blocking (`rbipc_write_dma`), bounded-timeout (`rbipc_write_dma_timeout`), and non-blocking (`rbipc_write_dma_nonblock`, returning `RBIPC_ERR_FULL` immediately when the ring is full instead of waiting) — and every entry point falls back transparently to the vectorized non-temporal streaming pipeline (`rbipc_write_stream*`, §5.3) whenever DSA is unavailable, the payload is small, or the submission/completion fails.

**Submission-instruction and work-queue compatibility**: submission uses `MOVDIR64B` exclusively. `ENQCMD` is never used: it requires the submitting process to hold an SVA-bound PASID (the instruction auto-fills the descriptor PASID from `MSR_IA32_PASID`, which the kernel sets only for SVA-bound processes — submitting with PASID 0 raises `#GP`), and user space cannot obtain a PASID without an `iommu_sva` bind that the library does not perform. Only **dedicated** work queues (sysfs `mode == dedicated`, PASID-less `MOVDIR64B` submission) are opened; shared work queues are skipped, and a host with only shared queues uses the streaming fallback.

**Bounded device-completion wait**: on `rbipc_write_dma_timeout` the caller's deadline bounds both the ring-reservation wait and the completion poll. On a completion timeout the payload is **not** published: the turn is left reserved (the in-flight transfer may still be writing the slot buffer, so neither a CPU fallback copy nor a commit would be safe) and the abandoned heap-allocated completion record is parked on an internal orphan list, reclaimed by a later dispatch once hardware has written its status — the record is never freed while hardware may still hold its address. The blocked turn is recovered by the audit engine when the process exits. `rbipc_write_dma` (blocking) waits without a deadline; in `rbipc_write_dma_nonblock` the non-blocking flag applies to ring-space acquisition only.

---

## 6. Fault Tolerance & Deterministic Crash Recovery

`librbipc` guarantees that a process crash cannot permanently hang, corrupt, or deadlock surviving ring buffer peers:

1. **Dead Peer Detection via `pidfd_open(2)`**:
   When a thread detects an overdue or uncommitted slot, it queries the owning process using Linux `pidfd_open(2)` and non-blocking `poll(2)`. Unlike legacy `kill(pid, 0)` checks—which report exited-but-unreaped zombie processes as alive—`poll()` on a `pidfd` reliably reports `POLLIN` on terminated/zombie peers (while falling back to `kill(pid, 0)` on kernels `< 5.3`). Cost note (accepted design): the dead-consumer sweep invoked inside blocking batch/single-slot waits probes each candidate slot's owning PID individually, so its cost is bounded by the ring capacity per wait iteration, not per message. All slot recovery paths (`rbipc_slot_recover_dead_consumer_ex`, `rbipc_slot_recover_expired_lease_ex`, `rbipc_slot_poison_ex`) additionally guard sequence transitions via Compare-And-Swap on `slot->sequence` to eliminate ABA turn corruption, and the ticket-hole healer poisons through `rbipc_slot_poison_ex(..., unclaimed_only=true)`, which arbitrates the claim in the producer mark's own CAS domain (a producer that marks between the healer's unclaimed snapshot and the poison keeps ownership — the hole self-heals — instead of having its RESERVED turn stolen, which failed its commit with `RBIPC_ERR_BUSY` and stranded consumers).
2. **Slot Poisoning (`RBIPC_SLOT_POISONED`)**:
   If a producer process crashes while holding a write reservation, the audit subsystem marks the slot as poisoned. Surviving consumers skip the poisoned slot cleanly, avoiding indefinite stalls on uncommitted sequences. Every release path (packed and unpacked, single and batch) clears all Tier-1 ownership fields (`state`, `producer_pid`, `consumer_pid`, `acquire_timestamp_ns`) before the release store publishes vacancy, so a recycled turn can never present stale ownership to the audit engine's dead-producer recovery or lease revocation.
3. **Orphaned Ticket-Hole Healing**:
   If an in-flight reservation is abandoned, the audit engine advances the sequence turn after an expiration deadline, preserving monotonic sequence continuity across the ring.
   **Producer-side ownership arbitration**: a live producer that is preempted longer than the healing grace deadline shares the slot with the healer. Ownership is arbitrated by two Compare-And-Swap linearization points in the producer path: `rbipc_slot_mark_reserved` CASes `EMPTY -> RESERVED` (a healer steal fails the mark, and the producer re-reserves on a fresh ticket), and `rbipc_slot_commit` CASes the state to `COMMITTED` before publishing `sequence = ticket + 1` (a poisoner win fails the commit with `RBIPC_ERR_BUSY` instead of publishing over the poison or storing a backward sequence into a recycled slot). Batch reservations compact around CAS-failed slots (`out_reserved` shrinks) and the blocking batch path re-claims fresh tickets internally when every claimed turn was stolen (reserve does not fail fatally — callers treat reserve errors as fatal and a returned error would drop messages and strand consumers); `rbipc_write_timeout` re-delivers the message on a fresh reservation. Blocking reservation waits additionally classify claimed turns whose descriptor word already moved *ahead* of the ticket as **stolen** (`rbipc_slot_turn_stolen`: healer poison + consumer skip-release, or a wait-free helper's empty commit — such a turn never becomes vacant again, so the batch wait loop excludes it from the reservation and the single-write wait re-claims a fresh ticket), while a word still *behind* the ticket (previous generation held: the normal ring-full wait) keeps waiting (`rbipc_slot_turn_writable` is the exact writable-word check used before each batch mark). Consumers observe a stolen turn as the documented `rovecs[i].buf == NULL` / `RBIPC_ERR_POISONED` skip contract. The single-item acquire API (`rbipc_read_acquire` / `rbipc_read_acquire_timeout` / `rbipc_read_acquire_nonblock`) releases a claimed ticket internally whenever it reports `RBIPC_ERR_POISONED` (every POISONED exit of the acquire core happens after the read-ticket claim, and the poisoner has already advanced the turn's sequence past it, so the claim can never yield a message; the reported ticket is the skipped turn, informational) — a caller that simply retries can no longer wedge the ring by skipping the release, because a missed release left the slot `POISONED` forever: every producer crossing the slot on a later wrap failed its ownership mark (POISONED fails closed) and abandoned the turn, and the consumer holding the slot's next turn then waited for a sequence that could never advance (the Phase 20.7 untrusted 8P/8C sustained-load wedge; `rbipc_read_timeout` has always self-released the same way). Pubsub is exempt from this protocol by design: its per-slot seqlock sequence word (in-progress marker) is the arbiter, so its publisher mark stays a blind store. The healer-side mirror closes the same race from the poisoner's side: `rbipc_audit_check_and_heal_ticket_hole_ex` poisons through `rbipc_slot_poison_ex` / `rbipc_slot_poison_packed_ex` in `unclaimed_only` mode, where the poison CASes the claim state itself (single `EMPTY -> POISONED` state CAS non-packed; state CAS then packed word CAS with state restore on a concurrent packed commit) instead of trusting its `state == EMPTY` snapshot — so a producer that claims and marks the turn inside the snapshot→poison window keeps ownership and the hole self-heals, while dead-producer recovery and owner aborts retain the orphaned-RESERVED poison semantics. **Release-side ownership proof**: the untrusted release paths (`rbipc_slot_release_ex`, `rbipc_slot_release_packed`, both untrusted branches of `rbipc_batch_release_slots_impl`) verify the word still carries the committed turn (`ticket + 1`) and publish vacancy with a CAS `ticket + 1 -> ticket + capacity` (packed: verify the turn field, then CAS the loaded word to `pack(ticket + capacity, 0, EMPTY)`), returning `RBIPC_ERR_TIMEOUT` and leaving the slot untouched on failure — so consumer releases and the audit engine's CAS-based revocation/recovery releases arbitrate on the same word instead of a blind store rewinding a recycled turn (double releases and release/revocation races previously published backward sequences, the consumer-half mirror of the BUG-1 commit-side corruption). Trusted paths keep the blind stores (no audit engine to arbitrate against).
4. **Time-Bounded Consumer Leases**:
   Applications can configure consumer lease timeouts (`rbipc_set_lease_timeout`). If a consumer acquires a slot and fails to release it within the lease duration (due to a deadlock, infinite loop, or crash), background threads revoke the lease, log the failure to ring telemetry, and recycle the slot.
5. **Memory Sealing (`F_ADD_SEALS` & Linux 6.10+ `sys_mseal`)**:
   Shared memory file descriptors are sealed against shrinking or growth (`F_SEAL_SHRINK | F_SEAL_GROW`) via `fcntl(2)`, eliminating `SIGBUS` hazards caused by peer truncation. On Linux 6.10+, virtual memory areas are further protected via `sys_mseal` to prevent unauthorized modification of VMA mapping flags.

---

## 7. Microarchitectural Optimization & Mechanical Sympathy

To maximize throughput on modern superscalar processors (Intel Skylake+, AMD Zen+, ARM Neoverse), `librbipc` applies low-level microarchitectural optimizations designed to minimize branch misprediction penalties, eliminate instruction cache thrashing, and maximize execution port occupancy.

### 7.1 Branchless Arithmetic & Predicated Instruction Selection (CMOV)

Conditional jump instructions (`jcc` on x86, `b.cond` on ARM) introduce speculative branch execution. On modern out-of-order execution pipelines, a branch misprediction flushes instruction decode queues and speculative registers, incurring a 14–20 cycle pipeline penalty:

1. **Branchless Power-of-Two Rounding with Operand Clamping**:
   In `rbipc_round_up_pow2_32` and `rbipc_round_up_pow2_64` (`src/platform/cstd/rbipc_math.h`), the boundary condition $v \le 1$ must be evaluated before invoking hardware leading-zero count intrinsics (`__builtin_clz`/`__builtin_clzll`), because counting leading zeros of zero yields undefined behavior on older x86 instruction encodings (BSR flag undefinedness).
   Rather than emitting a conditional jump, the operand is clamped using a predicated ternary expression:

   ```c
   uint32_t sub = (v > 1U) ? (v - 1U) : 1U;
   uint32_t clz = (uint32_t)__builtin_clz(sub);
   uint32_t res = 1U << (32U - clz);
   return (v <= 1U) ? 1U : res;
   ```

   Compilers lower this sequence directly to `sub`, `bsr`/`lzcnt`, and predicated conditional moves (`cmovbe`/`cmovnb`), entirely eliminating conditional branch instructions from the machine code.

2. **Branchless Capacity Range Folding**:
   Validation of ring buffer capacity (`src/core/rbipc_predicate.h`) requires verifying that $\text{MIN} \le \text{capacity} \le \text{MAX}$ and that $\text{capacity}$ is a power of two. Standard implementations emit three distinct conditional branches.
   `librbipc` replaces this logic with single-cycle unsigned arithmetic range folding:
   $$\begin{aligned}
     (\text{capacity} - \text{MIN}) \le (\text{MAX} - \text{MIN}) \quad \land \quad (\text{capacity} \ \& \ (\text{capacity} - 1)) = 0
   \end{aligned}$$
   Using bitwise conjunction (`&`), the logic executes as integer subtraction, comparison, and masking without allocating Branch Target Buffer (BTB) entries.

3. **Arithmetic Shift Selection in Descriptor Unpacking**:
   In `rbipc_slot_is_vacant_any`, `rbipc_slot_is_ready_any`, and `rbipc_seq_is_behind_any`, slot sequences are extracted from either 64-bit sequence words (Tiers 1 and 2) or packed 48-bit bitfields (Tier 3).
   Rather than branching on `is_packed`, the extraction computes:

   ```c
   uint64_t seq = word >> ((unsigned int)is_packed * RBIPC_PACKED_SEQ_SHIFT);
   ```

   Because `RBIPC_PACKED_SEQ_SHIFT` is 16, the product is folded into a single bitwise shift (`shll $4`), producing deterministic straight-line execution across heterogeneous slot formats.

### 7.2 Multi-Table Slicing-by-8 CRC32C Engine

While x86-64 SSE4.2 and ARM64 CRC extensions provide single-cycle hardware instructions (`crc32q`/`crc32x`), software fallback implementations have historically relied on byte-by-byte Sarwate table lookups. In Sarwate's formulation, each iteration incurs a strict data dependency on the preceding byte's accumulator:
$$\text{crc}_{i+1} = T[(\text{crc}_i \oplus b_i) \ \& \ \text{0xFF}] \oplus (\text{crc}_i \gg 8)$$
This serialization limits execution throughput to ~320 MB/s on modern superscalar cores.

`librbipc` implements Intel's **Slicing-by-8** algorithm (`src/platform/arch/rbipc_crc32c_tables.h` and `src/platform/arch/rbipc_arch.h`), decomposing 8 consecutive bytes across 8 precomputed 256-entry lookup tables (8 KiB total table footprint):
$$\begin{aligned}
  w_1 &= \text{crc} \oplus \text{read\_u32}(p) \\
  w_2 &= \text{read\_u32}(p + 4) \\
  \text{crc} &= T_7[w_1 \ \& \ \text{0xFF}] \oplus T_6[(w_1 \gg 8) \ \& \ \text{0xFF}]
              \oplus T_5[(w_1 \gg 16) \ \& \ \text{0xFF}] \oplus T_4[w_1 \gg 24] \\
             &\oplus T_3[w_2 \ \& \ \text{0xFF}] \oplus T_2[(w_2 \gg 8) \ \& \ \text{0xFF}]
              \oplus T_1[(w_2 \gg 16) \ \& \ \text{0xFF}] \oplus T_0[w_2 \gg 24]
\end{aligned}$$

Microarchitectural characteristics:
- **L1 Data Cache Locality**: The entire 8 KiB table fits within standard 32 KiB L1D caches (consuming 25% of L1D capacity), ensuring 0 L2/LLC cache misses.
- **Instruction-Level Parallelism (ILP)**: All 8 table lookups within an unrolled iteration are mutually independent, enabling modern out-of-order execution engines to issue multiple parallel loads across superscalar load ports (Ports 2 and 3 on Intel Core).
- **Throughput**: Software CRC throughput scales from **320 MB/s to 1,740–2,262 MB/s** (a **5.7× empirical speedup**).

### 7.3 Two's Complement Alignment Identifiers

In cache-line alignment calculations for streaming copies (`src/memory/rbipc_stream.c`), determining the byte count required to advance an unaligned pointer $d$ to the next multiple of a power-of-two alignment boundary $A$ is typically written as:
$$\text{offset} = (A - (d \ \& \ (A - 1))) \ \& \ (A - 1)$$
`librbipc` simplifies this computation using two's complement modular arithmetic:
$$\text{offset} = (-d) \ \& \ (A - 1)$$
This reduces register pressure and instruction count to a single arithmetic negation (`neg`) and bitwise AND (`and`), accelerating memory stream alignment setup.

### 7.4 Invariant Hoisting & Loop Unswitching

In high-frequency vector operations, evaluating invariant control flags inside loops imposes branch prediction overhead and prevents automatic vectorization.

1. **B-Queue Vector Batch Loops (`src/io/rbipc_batch.c`)**:
   In `rbipc_batch_commit_slots` and `rbipc_batch_release_slots`, ring mode checks (`ring->is_packed`, `ring->is_trusted`, `ring->is_cxl`) remain constant for the entire lifetime of a ring buffer handle.
   By hoisting conditional checks outside the loops (loop unswitching), the inner loop executes pure, uniform atomic updates over contiguous descriptors, eliminating $(2 \times N)$ branch evaluations per batch of size $N$.
2. **Slot Table Initialization (`src/core/rbipc_slot.c`)**:
   `rbipc_slot_init_table_ex` unswitches descriptor layout formatting, allowing compilers to unroll and auto-vectorize 64-byte descriptor initialization loops.
3. **Branchless Slot State Histograms (`src/core/rbipc_ring.c`)**:
   In `rbipc_get_slot_stats`, multi-branch `switch` statements over slot state words are replaced with direct table indexing:
   ```c
   state_counts[state & 7U]++;
   ```
   This translates directly to a bitwise mask and increment instruction, eliminating indirect jump table lookups.

### 7.5 Compiler Invariant Propagation & Microarchitectural Attributes

All internal macros are centralized in `src/platform/cstd/rbipc_attr.h`:
- `RBIPC_ASSUME(expr)`: Exposes algebraic invariants (e.g., non-zero alignment, power-of-two bounds) to compiler value range propagation engines (`__builtin_assume` on Clang, `__attribute__((assume))` or `if (!(expr)) __builtin_unreachable()` on GCC).
- `RBIPC_ASSUME_ALIGNED(ptr, align)`: Informs optimizer vectorizers that pointers meet 64-byte cache-line alignment constraints, permitting unmasked aligned vector instructions (`vmovaps`/`vmovdqa64`).
- `RBIPC_RESTRICT`: Enforces C99 `restrict` pointer aliasing guarantees across producer and consumer vector buffers.
- `RBIPC_LIKELY` / `RBIPC_UNLIKELY`: Guides static branch layout via `__builtin_expect`, packing common-case fast-path instructions contiguously into L1 Instruction cache while placing cold paths (e.g., CXL flushes, audit scans, futex sleeps) into out-of-line memory blocks.

### 7.6 Wait-Free Helping Contention Minimization (Nikolaev wCQ)

Under Nikolaev's bounded wait-free helping model (`src/core/rbipc_waitfree.c`), concurrent threads attempt to assist lagging producers and consumers.
To prevent CAS retry storms:
- The cooperative helper path profiles helper state transitions using branch prediction hints (`RBIPC_LIKELY(state != RBIPC_HELP_POSTED)`).
- CAS operations on help records are flagged `RBIPC_UNLIKELY`, directing the compiler to prioritize the conflict-free fast path and defer contention backoff out-of-line.

### 7.7 Invariant Reciprocal Multiplication in Microsecond Conversions

In time-conversion fast paths (`src/sync/rbipc_futex.c`), transforming nanosecond durations to `struct timespec` requires division by $10^9$.
Standard hardware integer division instructions (`div` on x86, `sdiv` on ARM) require 30–90 clock cycles.
Compilers replace division by invariant constants with fixed-point reciprocal multiplication and shifts:
$$\text{sec} = \lfloor \text{ns} \times M \rfloor \gg S$$
Remainder nanoseconds are subsequently computed via multiplication and subtraction:
$$\text{rem} = \text{ns} - (\text{sec} \times 10^9)$$
reducing execution latency to 3–4 clock cycles.

### 7.8 Native Instruction Tuning & Compiler Hardware Specialization (`-march=native`)

By compiling with `-march=native`, GCC and Clang inspect the host CPU features via CPUID at compile time and target the native microarchitectural instruction set directly (e.g., AVX2, FMA, BMI1, BMI2, POPCNT). Rather than restricting the instruction selection pipeline to a baseline x86-64-v1 ABI, the compiler:
1. Generates unmasked 256-bit AVX/AVX2 vector instructions without scalar conversion overhead.
2. Leverages hardware bit-manipulation extensions (BMI1/BMI2: `andn`, `bextr`, `rorx`, `shlx`), eliminating multi-instruction register shifts and flags clobbering.
3. Calibrates branch target alignment, out-of-order execution port scheduling, and instruction fetch bandwidth specifically for the host core topology.

Empirically, native compiler specialization lifted B-Queue vector batch throughput from 45.07 Mops/s to **55.53 Mops/s (GCC)** and **60.20 Mops/s (Clang)**, with average per-message transfer latencies dropping to **16.61–18.01 ns**.

### 7.9 Portable Hardware Capability Probing (CPUID Leaf 7 CXL CLWB Dispatch)

In Compute Express Link (CXL) coherent disaggregated memory fabrics, modified cache lines must be pushed to memory controllers to guarantee cross-socket visibility.
On x86-64, the optimal instruction is `clwb` (Cache Line Write Back), which flushes dirty cache lines directly to persistent/CXL fabric without evicting them from processor caches. Its fallbacks are `clflushopt` and `clflush`.

Prior implementations relying on compiler builtins like `__builtin_cpu_supports("clwb")` fail on multiple toolchain versions because Clang and earlier GCC distributions do not define string identifiers for cache management extensions.
`librbipc` resolves this toolchain limitation in `src/memory/rbipc_cxl.h` by querying hardware CPUID directly via `__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)`:
- EBX bit 24: `CLWB` supported.
- EBX bit 23: `CLFLUSHOPT` supported.
- Fallback: Legacy `CLFLUSH`.

The capability is probed once and cached using an atomic acquire/release state variable (`clwb_cap`), ensuring lock-free, zero-overhead execution across heterogeneous compiler environments. Every single-slot or batched `CLWB`/`CLFLUSHOPT` sequence is concluded with `rbipc_clwb_fence()` (`sfence` on x86-64, `dsb sy` on ARM64) to guarantee writeback ordering to the CXL memory controller.

### 7.10 Hardware Adaptability & Cross-Architecture Verification (QEMU)

`librbipc` decouples compile-time ABI geometry (`RBIPC_CACHE_LINE`, derived from deterministic per-architecture 32/64/128/256-byte baselines or an explicit `-DRBIPC_CACHE_LINE=<N>` override — intentionally avoiding compiler-tuning-dependent `__GCC_DESTRUCTIVE_SIZE` / `std::hardware_destructive_interference_size` to prevent `-Winterference-size` warnings and cross-compiler/cross-process shared-memory ABI layout drift, and folded in little-endian into `header_crc` so `rbipc_attach()` deterministically rejects mismatched-cache-line peers even on small single-page rings) from runtime hardware discovery (`rbipc_get_hardware_profile()`, dynamic `rbipc_huge_page_size()`, dynamic `PAUSE` latency calibration, and once-initialized SIMD/stream ISA dispatch). Hardware-specific paths unavailable on a single development host are verified via the reproducible Docker/QEMU matrix (`Dockerfile.qemu`):

```mermaid
flowchart LR
    Src["librbipc ISO C23 Sources"] --> Native["Native x86-64 (GCC & Clang)"]
    Src --> San["Sanitizers (ASan, UBSan, TSan) + clang-tidy"]
    Src --> Qx86["qemu-x86_64 -cpu max (CLWB, WAITPKG, PKU, AVX2)"]
    Src --> Qarm64["qemu-aarch64 64B (NEON, weak memory ordering, WFET)"]
    Src --> Qarm128["qemu-aarch64 128B (-DRBIPC_CACHE_LINE=128U)"]
```

| Verification Target | Makefile Target | Hardware / Memory-Model Coverage |
| :--- | :--- | :--- |
| Native x86-64 (GCC/Clang) | `make test` | Full unit + E2E + chaos + concurrency suite (strictly C-only) |
| Local C99–C2y Matrix | `make test-cstd-matrix` | Sweeps `-std=c99`, `-std=c11`, `-std=c17`, `-std=c23`/`c2x`, `-std=c2y` |
| Docker Multi-Compiler Matrix | `make docker-matrix` | Ubuntu 24.04 (`Dockerfile`): GCC 12/13/14 & Clang 17/18/19 × C99–C2y |
| Docker Alpine / musl Matrix | `make docker-musl` | Alpine Linux (`Dockerfile.musl`): musl libc + GCC (C99–C2y) / Clang (C99–C23) |
| Docker Fedora Bleeding-Edge C2y | `make docker-fedora` | Fedora (`Dockerfile.fedora`): GCC 16 (C99–C2y) + Clang 23 (C11–C2y), `<stdcountof.h>` & N3353 |
| C++11–C++23 & `gnu99` Interop | `make docker-cpp-compat` | Public header namespace cleanliness (`-std=gnu99` + `<stdatomic.h>`) & C++11–C++23 `extern "C"` verification |
| Sanitizers & Static Analysis | `make asan tsan clang-tidy` | Memory safety, UB, data races, static checks (GCC & Clang in CI) |
| QEMU x86-64 (`-cpu max`) | `make qemu-x86-avx512` | Portable `MARCH=` build + extended x86 CPUID features |
| QEMU AArch64 (64 B line) | `make qemu-arm64` | ARM64 NEON, weak release-acquire ordering, `dc cvac`+`dsb sy`, `.arch_extension wfxt` |
| QEMU AArch64 (128 B line) | `make qemu-arm64-128b` | 128-byte cache-line ABI (`sizeof(rbipc_slot_t) == 128`, Apple/ThunderX geometry) |

### 7.11 Layered ISO C Standard Architecture (`C2y/C26 → C23 → C11/C17 → C99`)

`librbipc` compiles cleanly with `-Wall -Wextra -Wpedantic -Werror` across **every modern ISO C standard from C99 through the C2y (working C26) draft**, while **always preferring the latest standard supported by the active compiler**. The `Makefile` probes `-std=c2y → -std=c23 → -std=c2x → -std=c17 → -std=c11 → -std=c99` automatically (e.g., Clang 19+ selects `-std=c2y`, GCC 14 selects `-std=c23`, GCC 13 selects `-std=c2x`, legacy toolchains select `-std=c17`/`c11`/`c99`).

Each language and library facility is layered across the namespace-clean public header [include/rbipc.h](include/rbipc.h) (which defines only `RBIPC_*` macros and never includes `<stdatomic.h>` or `<assert.h>`) and internal headers [src/platform/cstd/rbipc_cstd.h](src/platform/cstd/rbipc_cstd.h), [src/platform/cstd/rbipc_attr.h](src/platform/cstd/rbipc_attr.h), and [src/platform/cstd/rbipc_math.h](src/platform/cstd/rbipc_math.h) with zero runtime overhead and **100% binary-identical ABI v3 shared-memory layout** across all standards:

| Facility | C2y (C26 Draft) / C23 | C11 / C17 / Provisional C2x | C99 (GCC / Clang) |
| :--- | :--- | :--- | :--- |
| **Atomics** (`RBIPC_ATOMIC(T)`) | Core `_Atomic(T)` + internal `<stdatomic.h>` | Core `_Atomic(T)` + internal `<stdatomic.h>` | `__atomic_*` memory-model builtins (`T` with identical size/alignment) |
| **Null Pointer** | Native `nullptr` (`nullptr_t`) | Native if `!__is_identifier(nullptr)` else `((void *)0)` | `((void *)0)` macro |
| **Zero-Init** (`RBIPC_ZERO_INIT`) | Native `{}` (N2900) | `{0}` | `{0}` |
| **Alignment** (`RBIPC_ALIGNAS`/`ALIGNOF`) | Native `alignas`/`alignof` | `_Alignas`/`_Alignof` + internal `<stdalign.h>` | `__attribute__((aligned(x)))` / `__alignof__(T)` |
| **Static Assert** (`RBIPC_STATIC_ASSERT`) | Native `static_assert` | `_Static_assert` + internal `<assert.h>` | `__extension__ _Static_assert` |
| **Thread-Local** (`RBIPC_THREAD_LOCAL`) | Native `thread_local` | `_Thread_local` | `__thread` |
| **Booleans** | Native `bool`/`true`/`false` | `<stdbool.h>` | `<stdbool.h>` |
| **Enum Underlying Type** (`RBIPC_ENUM_TYPE(T)`) | `: T` (N3029) | Unspecified `int` | Unspecified `int` |
| **Unused Params** (`RBIPC_UNUSED_PARAM`) | Unnamed parameter `T` (N2510) | `RBIPC_MAYBE_UNUSED T name` | `RBIPC_MAYBE_UNUSED T name` |
| **Attributes** (`RBIPC_NODISCARD`/`MAYBE_UNUSED`/`NORETURN`) | Feature-tested `[[...]]` (`RBIPC_HAS_C_ATTRIBUTE`) | Feature-tested `[[...]]` -> GNU `__attribute__` / `_Noreturn` | GNU `__attribute__((warn_unused_result/unused/noreturn))` |
| **Array Count** (`RBIPC_COUNTOF`) | C2y `<stdcountof.h>` `countof(arr)` (N3369) | `sizeof(arr) / sizeof((arr)[0])` | `sizeof(arr) / sizeof((arr)[0])` |
| **Unreachable** (`RBIPC_UNREACHABLE`) | C23 `<stddef.h>` `unreachable()` (N2826) | `__builtin_unreachable()` | `__builtin_unreachable()` |
| **Bit Ops & Checked Math** (`rbipc_math.h`) | `<stdbit.h>` & `<stdckdint.h>` (when `__has_include`) | `__builtin_{clz,ctz,popcount}` & `__builtin_*_overflow` | `__builtin_{clz,ctz,popcount}` & `__builtin_*_overflow` (portable C99 SW fallback) |

Public headers (`include/*.h`) remain strictly namespace-clean (verified with `-std=gnu99` consumers including `<stdatomic.h>` first) and preserve full ISO C++11–C++23 compatibility (`extern "C"`, C++23 `<stdatomic.h>` `_Atomic(T)` → C++11 `std::atomic<T>`, `alignas`, `[[nodiscard]]`), verified inside Docker via `make docker-cpp-compat`. Run `make test-cstd-matrix` locally to verify every standard supported by `$(CC)`.

### 7.12 Architectural Decision Records (ADRs)

#### ADR-1: Threading & Concurrency Runtime Evaluation

An empirical evaluation of threading models was conducted across dedicated comparison branches (`main`, `exp/threads-c11`, and `exp/threads-clone-futex`):

| Candidate | Branch / Scope | C99–C2y & libc Portability | CPU Affinity / Naming | ThreadSanitizer (GCC 16 & Clang 23) | Verdict |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Lock-free atomics + direct Linux syscalls** | `main` (`src/`) | Full C99–C2y, glibc & musl; **0 `pthread_*` calls in `src/`** | N/A (caller-controlled) | Clean (46/46 current-suite binaries PASS; 38/38 at evaluation time) | **Adopted for `src/`** — zero mutex/runtime coupling |
| **POSIX `<pthread.h>`** | `main` (`tests/`, `tools/`, `benchmarks/`) | Full C99–C2y, glibc & musl | Native (`pthread_setaffinity_np`, `sched_setaffinity`) | Clean (46/46 current-suite binaries PASS; 38/38 at evaluation time) | **Retained for harnesses/tools** |
| **ISO C11/C23 `<threads.h>`** | `exp/threads-c11` (`cfe412b`) | C11+ only (requires heap-allocating trampoline shim for C99) | None (no affinity or naming API) | **SEGFAULT (`exit 66`) on BOTH GCC 16 and Clang 23** — glibc `thrd_create` calls internal `__pthread_create_2_1`, bypassing TSan's `pthread_create` interceptor | **Rejected for `main`** (preserved on branch for reference) |
| **Direct `clone(2)` + `futex(2)`** | `exp/threads-clone-futex` (`e197df1`) | Linux-only; bypasses glibc/musl TCB/TLS setup | Full (`sched_setaffinity`, custom stack + `PROT_NONE` guard) | Invisible to TSan; leaves `__libc_single_threaded == 1` in glibc, breaking `errno`/`malloc`/`thread_local` safety | **Rejected for general workers** (preserved on branch for reference) |
| **Cooperative / M:N fibers & reactors** | `main` (`*_nonblock`, `eventfd`, `io_uring`) | Full C99–C2y | Managed by host runtime | Clean | **Supported natively** via `RBIPC_WAIT_ZERO_SPIN`, non-blocking batch APIs, NAPI-coalesced `eventfd`, and `io_uring` |

**Protocol-compliant re-collection (2026-12-19, SLURM `--exclusive`)**: The multi-core comparison was re-collected under the §2.3 determinism protocol (job script `7a169e7` warmup + repetition additions): `--exclusive` allocation on node `dijkstra01` (Intel Core i9-14900, kernel 6.1.195, gcc 11.5.0 `-O3 -march=native -flto=auto`, glibc 2.34, in-job CPU warmup 2000 ms, 3 repetitions per configuration with median/min/max, dataset SHA256SUMS verified 114/114, cleanup verified on login + compute nodes). The SLURM installation caps every allocation at **8 CPUs with fixed affinity `0,2,4,6,8,10,12,14`** (the 8 P-cores of the hybrid i9-14900; nodes are misconfigured as `Sockets=24`), so the planned 8P-8C topology is **impossible** on this cluster and 4P-4C is the ceiling. Results (`exp/threads-c11` `cfe412b` vs `exp/threads-clone-futex` `e197df1`, 1M iterations/config/rep):

| Topology | Mode | `threads-c11` median | `clone-futex` median |
| :--- | :--- | :--- | :--- |
| 1P-1C | Batch-32 | 43.47 Mops/s | **44.63 Mops/s** |
| 1P-1C | Ptr-8B | **6.20 Mops/s** | 5.16 Mops/s |
| 1P-1C | Copy-64B | 4.29 Mops/s | **6.82 Mops/s** |
| 2P-2C / 4P-4C | all modes | 2.92–4.39 Mops/s | 2.92–4.68 Mops/s |

The 1P-1C batch numbers (the only configuration where both models deliver sane throughput) differ by **+2.7%** in favor of `clone-futex` — within the observed min/max spread of both branches and therefore **not a model-selection signal**. The 2P-2C/4P-4C configurations collapsed to 2.9–4.7 Mops/s (11–15× below the same run's 1P-1C numbers and ~50× below the published laptop/SLURM multi-core tables) **identically on both branches**, which identifies an allocation-slice/`--pin` interaction artifact of the 8-CPU cgroup slice rather than a threading-model property; these multi-core numbers are **not published as performance data**. ADR-1's model-selection verdict above rests on portability, TSan visibility, and affinity criteria and is **unaffected**: `main`'s lock-free atomics + direct syscall model remains adopted. A publishable multi-core ADR-1 table requires an allocation whose affinity set matches the `--pin` topology mapping (follow-up recorded in ROADMAP 19.8).

#### ADR-2: Driver/NAPI-Inspired Edge-Coalesced `eventfd` Signaling & Inline Spin Loops

Inspired by Linux kernel NAPI and wireless driver (`iwl_pcie`) interrupt amortization:
1. **Amortized Edge-Coalesced Reactor Signaling (Not Per-Packet)**: Previously, `rbipc_reactor_signal()` issued a `write(event_fd, &1, 8)` syscall on every commit/release whenever an `eventfd` was attached. In ABI v3, the dedicated Cache Line 11 field `hdr->eventfd_signaled` acts as a lockless edge-coalescing latch (replacing the ABI v2 bit-30 overloading on `hdr->eventfd_waiters`). Subsequent commits observe the latched flag via a relaxed load and perform **0 syscalls and 0 atomic RMWs** until the reactor invokes `rbipc_eventfd_drain()`, which drains the descriptor and re-arms the latch with `memory_order_seq_cst` ordering.
2. **Spinning vs. Sleeping for Tiny Critical Sections**: A thread context switch costs ~1–5 µs plus cache coldness, whereas a calibrated spin pause costs tens of nanoseconds. `rbipc_io_spin_wait_vacant()` and `rbipc_io_spin_wait_ready()` in `src/io/rbipc_io.c` now inline direct atomic sequence checks (eliminating indirect predicate function-pointer calls on every PAUSE iteration), matching `src/io/rbipc_batch.c`.

#### ADR-3: Layered Directory Architecture & Early-Exit-Safe RAII Scope Guards

`src/` is organized into explicit abstraction layers so ABI, architecture, and C-standard boundaries are self-evident from the directory hierarchy:
- **`src/platform/cstd/`**: ISO C99–C2y polyfills (`rbipc_cstd.h`), compiler/C23 attributes (`rbipc_attr.h`), checked math/bitops (`rbipc_math.h`), and RAII-style lexical scope guards (`rbipc_scope.h`).
- **`src/platform/arch/`**: Unified architecture facade (`rbipc_arch.h`) dispatching to `rbipc_arch_x86.h`, `rbipc_arch_arm64.h`, `rbipc_arch_generic.h` (RISC-V/portable), and `rbipc_crc32c_tables.h`.
- **`src/platform/hw/`**: Runtime hardware topology probing (`rbipc_hardware.{c,h}`).
- **`src/abi/`**: Versioned shared-memory wire ABI invariants (`rbipc_abi.h`, `rbipc_abi_v3.h`).
- **`src/{memory,sync,core,io,ipc,audit}/`**: Cohesive domain layers above the platform and ABI foundation.

`src/platform/cstd/rbipc_scope.h` implements a `for`-init + `__attribute__((cleanup(...)))` hybrid (`RBIPC_SCOPE_GUARD`, `RBIPC_ERRNO_SCOPE`, `RBIPC_FD_GUARD`, and `RBIPC_MPK_WRITE_SCOPE` in `rbipc_mpk.h`) that guarantees cleanup runs on normal exit, `return`, `break`, `continue`, and `goto`, with `.clang-format` `ForEachMacros` support under LLVM 23.

### 7.13 Test Suite Architecture & Residual Coverage Ceiling

`librbipc` pairs 39 legacy unit/E2E tests with 6 modular **ThrowTheSwitch Unity v2.6.1** exhaustive unit, integration, and E2E suites (`tests/vendor/unity/`, archived into dev-only `build/vendor/libunity.a` so `lib/librbipc.so` and `lib/librbipc.a` remain strictly zero-dependency). Coverage is measured via `make coverage` using `gcov -b -l` and multi-TU line-union merging in `scripts/coverage_summary.py`.

On a single x86-64 AVX2 Linux host, native coverage reaches **80.07% (3,687 / 4,605 executable lines)**, with core subsystems at **82–100%** (`rbipc_reactor.h` 100%, `rbipc_io.h` 100%, `rbipc_error.c` 98.5%, `rbipc_reactor.c` 94.9%, `rbipc_audit.c` 90.9%, `rbipc_ring.c` 89.5%, `rbipc_io.c` 88.2%, `rbipc_uring.c` 87.9%, `rbipc_slot.c` 86.8%, `rbipc_batch.c` 83.9%, `rbipc_ipc.c` 82.0%, `rbipc_sync.c` 81.3%). Reaching 100% in a single host run is structurally impossible for two documented reasons:

| Uncovered Category | Files & Approx. Lines | Why Unreachable on a Single AVX2 Host | How to Exercise |
| :--- | :--- | :--- | :--- |
| **Hardware-Specific Accelerators & ISA Extensions** | `rbipc_dma.c/.h` (~77), `rbipc_mpk.c/.h` (~62), `rbipc_cxl.c/.h` (~23), `rbipc_sync.c` WAITPKG (~33), `rbipc_simd.c` AVX-512 (~71), `rbipc_stream.c` AVX-512/SSE2 (~41), `rbipc_hardware.c` / `rbipc_arch*.h` CPUID/CRC fallbacks (~72) | Mutually exclusive runtime ISA dispatchers (a single CPU executes only its highest tier) or silicon features absent on non-server laptops (`Intel DSA /dev/dsa/wq*`, `PKU/CR4.PKE`, `CLWB`, `WAITPKG`, `AVX-512`, `ARM64 NEON/WFET`). | Bare-metal Sapphire Rapids / Raptor Lake hosts (e.g., SLURM i9-14900 off-hours for `CLWB`+`PKU`+`WAITPKG`+`io_uring`+`futex_waitv`) and Docker QEMU (`make qemu-x86-avx512`, `make qemu-arm64`, `make qemu-arm64-128b`). |
| **Defensive Kernel / OOM Failure Guards** | `rbipc_ring.c`, `rbipc_shm.c`, `rbipc_vmem.c`, `rbipc_ipc.c`, `rbipc_futex.c` (~200–250) | Defensive checks for `posix_memalign`/`malloc == NULL`, `mmap == MAP_FAILED`, `ftruncate`/`fcntl(F_ADD_SEALS)` kernel errors, `sys_membarrier` seccomp denial, and legacy non-`futex_waitv` kernels. | Triggered only under fault injection (`LD_PRELOAD` allocator/syscall interposition) or restricted seccomp/older-kernel environments. |

### 7.14 Academic and Industrial References

1. Fog, Agner (2024). *Optimizing Subroutines in Assembly Language: An Optimization Guide for x86 Platforms*. Copenhagen University College of Engineering.
2. Granlund, Torbjörn, & Montgomery, Peter L. (1994). *Division by Invariant Integers using Multiplication*. ACM SIGPLAN Notices, 29(6), 61–72.
3. Intel Corporation (2024). *Intel 64 and IA-32 Architectures Software Developer’s Manual*, Volume 2A: Instruction Set Reference, A-L (Order Number: 253666-083US).
4. Kounavis, Michael E., & Berry, Frank L. (2005). *Novel Table Lookup-Based Techniques for High-Performance CRC Generation*. IEEE Symposium on Computers and Communications (ISCC 2005).
5. Lemire, Daniel, Kavalieros, Owen, & Shi, Han (2019). *Faster Remainder by Direct Computation: Applications to Compilers and Software Libraries*. Software: Practice and Experience, 49(6), 951–970.
6. Muchnick, Steven S. (1997). *Advanced Compiler Design and Implementation*. Morgan Kaufmann Publishers.
7. Nikolaev, Ruslan (2019). *A Bounded, Wait-Free Queue with Constant Time Complexity*. IEEE Transactions on Computers, 68(11), 1642–1655.
8. Vyukov, Dmitry (2010). *Bounded MPMC Queue*. 1024cores.net.
9. Warren, Henry S. Jr. (2012). *Hacker's Delight* (2nd ed.). Addison-Wesley Professional.

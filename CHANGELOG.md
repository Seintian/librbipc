# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [1.2.0] - 2026-12-12

### [1.2.0] - Added

- Seqlock-verified multicast subscriber APIs `rbipc_sub_validate()` and
  `rbipc_sub_read_copy()` (`LIBRBIPC_1.2` symbol version) for tear-free
  detection of fast-publisher wrap-around overwrites.
- Portable build configuration (`MARCH ?= native` in `Makefile`) and Docker
  QEMU cross-architecture verification harness (`Dockerfile.qemu`,
  `make qemu-x86-avx512`, `make qemu-arm64`, `make qemu-arm64-128b`).
- Repository git hooks (`.githooks/pre-commit`, `.githooks/pre-push`),
  resumable implementation roadmap (`ROADMAP.md`), and agent workflow skill.

### [1.2.0] - Changed

- Single-slot blocking I/O now caches FastForward shadow peer ticket bounds
  (`cached_read_ticket` / `cached_write_ticket`), improving 1P-1C throughput
  by +26.6% and 4P-4C MPMC throughput by +91.2%.
- Adaptive micro-spin budget is dynamically calibrated at startup by measuring
  actual `PAUSE` latency rather than hardcoded Skylake CPUID tables.
- SIMD slot scanning uses a once-initialized atomic function pointer instead
  of per-call `__builtin_cpu_supports()` dispatch chains.
- Synchronized `ARCHITECTURE.md` with exact 13-cache-line header geometry,
  Dekker fallback semantics, `pidfd_open` zombie-detection behavior, and the
  QEMU verification matrix.

### [1.2.0] - Fixed

- **Batch I/O**: Restored per-slot `memory_order_release` on non-packed batch
  commit/release, replaced TOCTOU lease check with CAS on `consumer_pid`,
  omitted redundant packed release stores and unconditional `clock_gettime()`.
- **Crash & Lease Recovery**: Closed ABA turn races in dead-consumer,
  expired-lease, and slot-poison recovery; fixed 48-bit wraparound in
  `rbipc_audit_revoke_expired_leases()`.
- **Hardware Subsystems**: Aligned Intel DSA `rbipc_dma_desc_t` (`op` at byte
  7, `CRAV|RCR`), fixed `ENQCMD` dispatch, 3-state WQ init, and stack-local
  atomic completion polling; added `sfence`/`dsb sy` after CXL `CLWB` and
  fixed CXL error double-close; gated UINTR on kernel syscall availability;
  closed MPK batch write-window, attach `pkey`, and nested `WRPKRU` leaks.
- **Wait-Free (wCQ)**: Eliminated premature payload overwrite, shared-handle
  help-slot collision, unbounded `IN_PROGRESS` spin, and false `RBIPC_OK`.
- **Sync & Futex**: Closed Dekker fallback when `sys_membarrier` is
  unavailable, removed `MEMBARRIER_CMD_GLOBAL` RCU stalls, fixed
  `rbipc_futex2_has_u64()` probe, `time_t` saturation, pre-5.16 shutdown/slot
  fallbacks, `RBIPC_LEAF` UB on callback functions, and ARM64 `wfet`
  `.arch_extension` compilation.
- **Packed / IPC / Platform**: Fixed 48-bit wraparound in predicates and SIMD
  scanners, packed 4096-byte silent truncation, shutdown acquire ordering,
  `SCM_RIGHTS` `cmsghdr` alignment/CLOEXEC/FD leaks, PubSub MPK/CXL guards,
  `/proc/meminfo` `"kB\n"` hugepage parsing, ARM64 TSC floor, and streaming
  alignment guards.

## [1.1.0] - 2026-11-05

### [1.1.0] - Added

- Real Intel DSA MOVDIR64B dispatch in the DMA write path. The DMA engine now
  builds a 64-byte hardware descriptor, submits it to a work-queue portal via
  `MOVDIR64B`, and polls the completion record, falling back to the
  non-temporal streaming pipeline when DSA is unavailable or submission fails.
- Wait-free producer post wired into the blocking write path: when the ring is
  full, the producer posts a READ help request for the oldest unread slot
  before sleeping, reducing wake latency for wait-free consumers.

### [1.1.0] - Changed

- Doxyfile version now derives from the Makefile `VERSION` single source of
  truth instead of a hardcoded value.
- Dropped the unnecessary `-lrt` from `LDFLAGS` (glibc >= 2.17 provides
  `clock_gettime`/`shm_open` in libc).
- `gen_compile_commands.py` now emits complete entries for multi-source
  benchmark binaries.
- Bounded the DSA work-queue initialization wait with the library's
  `RBIPC_SPIN_COUNT_DEFAULT` spin budget and portable `rbipc_cpu_pause()`,
  replacing an unbounded spin with a branchless result selection.

### [1.1.0] - Fixed

- `ARCHITECTURE.md` header/slot layout drift vs the actual ABI.
- `README.md` automated test suite count (31 -> 38).
- `BENCHMARKS.md` data inconsistency between "Trusted 8B Pointer" and
  "Combined Mode" rows.
- Redundant `slot->state` store in the packed-mode batch commit path.
- `README.md` formatting for clarity and consistency.

## [1.0.0] - 2026-11-05

### [1.0.0] - Added

- Lock-free, zero-dependency shared-memory ring buffer IPC library in ISO C23.
- Single-slot zero-copy I/O (`rbipc_reserve_write` / `rbipc_commit_write` /
  `rbipc_read`).
- B-Queue vector batching with software prefetching and futex waiter
  elimination.
- Zero-spin passive IPC with Linux futex and kernel bottleneck elimination.
- MPMC multi-producer/multi-consumer contention scalability.
- Pub/Sub multicast with per-subscriber lag tracking.
- Hardware-assisted DMA offload engine (Intel DSA) with streaming fallback.
- Memory protection keys (MPK) and memory sealing (mseal) isolation.
- CXL memory support with capability probing.
- UINTR (user interrupts), io_uring, and eventfd integration.
- Comprehensive test suite (38 binaries) and benchmark suite.

[Unreleased]: https://github.com/Seintian/librbipc/compare/v1.1.0...HEAD
[1.1.0]: https://github.com/Seintian/librbipc/releases/tag/v1.1.0
[1.0.0]: https://github.com/Seintian/librbipc/releases/tag/v1.0.0

# `librbipc` — Resumable Implementation Roadmap & TODO Map

> **Purpose**: Single source of truth for auditing, fixing, verifying, and optimizing `librbipc` through atomic conventional commits. Designed for **effortless interruption recovery**: every iteration records its status, pre-/post-implementation gates, QEMU/hardware verification targets, documentation updates, and landed commit SHA.

---

## Session Resume State

- **Last Landed Commit**: `v1.2.0` (`b90ab94`) published → `v2.0.0` (`01d3c8c`, `82d5422`, `988cb8c`, `099d99b`, `5bb58c8` + release.yml fix)
- **Active Phase**: Complete (`v1.2.0` + `v2.0.0` published)
- **Next Uncompleted Iteration**: None (optional `3.4` Strategy VTable deferred to remote SLURM multi-socket evaluation)
- **Host Verification Environment**: WSL2 Linux 6.18.33.2 (`x86_64`, Intel i5-10400F 5C/10T, AVX2, GCC 14.2.0, Clang 19.1.7, clang-tidy 19, Docker available)
- **Emulation Environment**: Docker-hosted `qemu-x86_64` (AVX-512 / WAITPKG / CLWB / PKU / MOVDIR64B / ENQCMD), `qemu-aarch64` (ARM64 NEON / WFET / weak memory ordering / 64 B & 128 B cache lines)
- **Cluster Environment (Multi-Socket / High-Core MPMC)**: Remote SLURM (`ssh <user>@<slurm-host>` → compute nodes, off-hours only; **scratch in `/tmp` or `$TMPDIR` only, never `$HOME`; check `quota -v` before/after; delete everything on session exit**)

### Standing Invariants (Apply to EVERY Iteration)
1. **Atomic Commits**: One logical change per commit with conventional commit message (`fix(...)`, `perf(...)`, `refactor(...)`, `build(...)`, `docs(...)`).
2. **Hardware Adaptability**: Never hardcode host-specific geometry (cache line size, page size, huge page size, TSC GHz, PAUSE cycles, ISA extensions). Respect target compile-time architecture (`RBIPC_CACHE_LINE`, `__GCC_DESTRUCTIVE_SIZE`, etc.) and runtime probing.
3. **QEMU Hardware Verification**: Every ISA/hardware-specific code path (AVX-512, WAITPKG, CLWB, ENQCMD, PKU, ARM64 NEON/WFET/128B cache lines) MUST be exercised under QEMU emulation (or real hardware on SLURM) before marking an iteration `[x]`.
4. **Documentation Parity**: Every behavioral, architectural, layout, or performance change MUST update `ARCHITECTURE.md`, `BENCHMARKS.md` / `PROFILING_ANALYSIS.md`, and Doxygen comments in the same or immediately paired commit, maintaining rigorous academic tone and up-to-date Mermaid diagrams/tables.
5. **Resume Protocol**: On resume, read this file, run `git status -s && git log --oneline -n 5`, verify the last `[x]` commit matches `HEAD`, and immediately continue from the first `[ ]` or `[/]` item.

---

## Progress Tracker

### Phase 0 — Build Portability, QEMU Emulation Harness & Dev Workflow
- [x] **0.1** `build(ci): make -march configurable, fix pkg-config CI gate, and add QEMU Docker targets` — Commit: `2691848` (+ ARM64 compile fix `5ef8955`)
  - **Pre-Turn**: Verify current `Makefile` (`-march=native` hardcoded), `ci.yml:52` (`|| true`), `scripts/docker_build.sh` (non-TTY `-it` issue). Capture baseline `bench_librbipc_isolated` metrics.
  - **Implementation**:
    - Parameterize `MARCH ?= native` in `Makefile` (`ARCH_FLAGS = $(if $(MARCH),-march=$(MARCH),)`) so `PORTABLE=1` / `MARCH=` produces portable `librbipc.so` across heterogeneous CPUs/SLURM nodes while keeping `-march=native` default for local perf.
    - Remove `|| true` from `pkg-config --validate librbipc` in `.github/workflows/ci.yml`.
    - Make `scripts/docker_build.sh` auto-detect TTY (`[ -t 0 ] && -it || -i`).
    - Add `Dockerfile.qemu` (Ubuntu 24.04 + `qemu-user`, `gcc-aarch64-linux-gnu`, `g++-aarch64-linux-gnu`, `libc6-dev-arm64-cross`, `gcc`, `clang`) and `Makefile` targets `qemu-x86-avx512`, `qemu-arm64`, `qemu-arm64-128b` (`-DRBIPC_CACHE_LINE=128`).
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make CC=clang clean all test`, `pkg-config --validate`, and verify `Dockerfile.qemu` builds and runs `test_unit_simd_parity` under `qemu-x86_64 -cpu SapphireRapids` and `qemu-aarch64`.

- [x] **0.2** `chore(dev): add pre-commit/pre-push hooks and repo-scoped agent workflow guide` — Commit: `5cff87a`
  - **Pre-Turn**: Inspect `.clang-format`, `.clang-tidy`, `.git/hooks`.
  - **Implementation**:
    - Add `.githooks/pre-commit` (format check + fast unit smoke) and `.githooks/pre-push` (gcc/clang build, test, clang-tidy, pkg-config).
    - Document hook installation (`git config core.hooksPath .githooks`) and SLURM/QEMU verification workflow.
  - **Post-Turn Gate**: Dry-run both hooks; verify zero false failures.

---

### Phase 1 — P0 Critical Fixes (Data Corruption, Crash/`#UD`/`#GP`, Memory Ordering, Security)

- [x] **1.1** `fix(batch): restore release-acquire ordering and atomic lease checks in batch I/O` — Commit: `09cb860`
  - **Bugs/Opts**: `B06`, `B17`, `O6`, `O7`, `O9`
  - **Pre-Turn**: Add TSan/concurrency regression test in `tests/io/test_io_batch.c` covering Tier 1/2 batch commit/release + concurrent lease revocation; record baseline `bench_librbipc_isolated --batch`.
  - **Implementation**:
    - In `src/io/rbipc_batch.c` (`rbipc_batch_commit_slots`, `rbipc_batch_release_slots`): emit per-slot `memory_order_release` on `slot->sequence` whenever non-sequence fields (`len`, `state`, PIDs) are written inside the loop (retaining coalesced pre-loop fence strictly for `is_trusted && is_packed`).
    - Drop redundant 4-field metadata clears in packed release (`rbipc_slot_release_packed`, `rbipc_batch_release_slots`) matching commit `38ae03e`.
    - Guard `rbipc_clock_monotonic_ns()` in `rbipc_batch_populate_acquired()` behind `!is_trusted && !is_packed && lease_timeout_ns > 0`.
    - Replace plain `atomic_load` on `consumer_pid` in `rbipc_batch_release_slots()` with CAS (`atomic_compare_exchange_strong_explicit`).
  - **Post-Turn Gate**: `make asan`, `make tsan`, `make clang-tidy`, `qemu-aarch64` batch test (weak memory ordering!), and `bench_librbipc_isolated --batch` (verify >= baseline throughput).

- [x] **1.2** `fix(slot,audit): close ABA races in dead-consumer, lease-revocation, and poison recovery` — Commit: `317485e`
  - **Bugs**: `B08`
  - **Pre-Turn**: Add concurrent ABA + 48-bit wrap (`turn == 0`) tests in `tests/audit/test_unit_lease.c` and `tests/core/test_unit_slot.c`.
  - **Implementation**:
    - Guard `rbipc_slot_recover_expired_lease_ex()`, `rbipc_slot_recover_dead_consumer_ex()`, and `rbipc_slot_poison()` with expected `slot->sequence` verification/CAS so recycled slots held by the same PID cannot be clobbered.
    - Fix `rbipc_audit_revoke_expired_leases()` `target_ticket` calculation for 48-bit wraparound (`(turn - 1) & RBIPC_PACKED_SEQ_TURN_MASK`) and stale-sequence detection.
  - **Post-Turn Gate**: `make asan`, `make tsan`, `make clang-tidy`, `test_e2e_chaos`, `test_e2e_crash`.

- [x] **1.3** `fix(mpk): close batch write-window leak, attach pkey leak, and nested WRPKRU clobber` — Commit: `c833ed3`
  - **Bugs**: `B09`
  - **Pre-Turn**: Add tests in `tests/memory/test_unit_mpk_mseal.c` for batch write-deny, 20 attach/detach pkey-leak cycles, and nested two-ring write windows.
  - **Implementation**:
    - Call `rbipc_mpk_deny_write(ring)` in `rbipc_commit_write_batch()`.
    - Free `data_pkey`/`ctrl_pkey` in `rbipc_mpk_destroy()` unconditionally (pkeys are process-local, not creator-only).
    - Fix `rbipc_mpk_allow_write()`/`deny_write()` to toggle only the target key's bit on live `rbipc_rdpkru()` with per-key nesting depth, preserving other keys.
    - Clean up `data_pkey` and preserve `is_sealed` accurately on partial `mseal` failure.
  - **Post-Turn Gate**: `make asan`, `make clang-tidy`, `test_unit_mpk_mseal` on host and `qemu-x86_64 -cpu SapphireRapids` (PKU enabled).

- [x] **1.4** `fix(dma): align Intel DSA descriptor layout, ENQCMD dispatch, init state, and completion polling` — Commit: `8d70936`
  - **Bugs**: `B01`, `B02`, `B03`
  - **Pre-Turn**: Add `static_assert`s verifying Intel DSA spec v1.2 offsets (`offsetof(rbipc_dma_desc_t, op) == 7`, `alignof(rbipc_dma_completion_t) == 32`) and multi-thread `rbipc_write_dma` test in `tests/io/test_unit_dma.c`.
  - **Implementation**:
    - Fix `rbipc_dma_desc_t` layout (`uint32_t flags_op` with 24-bit flags + byte-7 opcode, `IDXD_OP_FLAG_CRAV | IDXD_OP_FLAG_RCR`), `_Alignas(32)` on `rbipc_dma_completion_t`.
    - Replace broken `movdir64b + setz` with proper `enqcmd` (returning `ZF == 0` accepted using initialized `uint8_t`) for SWQ and separate `movdir64b` helper (no `RFLAGS` read) for DWQ.
    - Fix `rbipc_dsa_wq_get()` to 3-state init (`0=uninit, 1=init, 2=ready, -1=failed`).
    - Move completion record to stack-local `_Alignas(32)` struct with `_Atomic uint8_t status` polled via `atomic_load_explicit(..., memory_order_acquire)` + `rbipc_cpu_pause()`.
  - **Post-Turn Gate**: `make asan`, `make tsan`, `make clang-tidy`, `qemu-x86_64 -cpu SapphireRapids` (`MOVDIR64B`/`ENQCMD` CPUID probe).

- [x] **1.5** `fix(cxl,uintr): add CLWB sfence, fix CXL creation cleanup, and gate UINTR on kernel support` — Commit: `e197c27`
  - **Bugs**: `B04`, `B05`, `B22`
  - **Pre-Turn**: Add CXL error-path FD-safety test (`test_unit_cxl.c`) and UINTR safety test (`test_unit_uintr.c`).
  - **Implementation**:
    - Add `rbipc_clwb_fence()` (`sfence` on x86, `dsb sy` on ARM64) after all single-slot and batch `rbipc_clwb()` flushes (`rbipc_cxl.h`, `rbipc_ring.c`, `rbipc_io.c`, `rbipc_batch.c`).
    - Fix `rbipc_create_cxl()` double-`close(fd)` and erroneous `shm_unlink("/dev/dax...")` on error; validate `slot_size` and flags consistently with `rbipc_create_ex()`.
    - Gate `rbipc_uintr_available()` on actual kernel UINTR syscall support (not CPUID-only) so `SENDUIPI` can never `#UD` on Sapphire Rapids+ without kernel UINTR.
  - **Post-Turn Gate**: `make asan`, `make clang-tidy`, `qemu-x86_64 -cpu SapphireRapids` (CLWB + UINTR probe), `qemu-aarch64` (`dc cvac` + `dsb sy`).

- [x] **1.6** `fix(waitfree): eliminate payload corruption, per-handle races, and false-OK in wCQ` — Commit: `b49bb53`
  - **Bugs**: `B07`
  - **Pre-Turn**: Add shared-handle MPMC TSan stress test in `tests/core/test_unit_waitfree.c` verifying zero data corruption under full-ring contention.
  - **Implementation**:
    - Never `memcpy` into `slot_payload` before `seq == tmasked` (stage small payloads in `inline_staging` only).
    - Move `help_slot_index` to `_Thread_local` per-thread registration (preventing shared-handle collision and `pid % 64` peer clobbering).
    - Bound helper wait (no infinite `while (state == IN_PROGRESS)` spin) and return `RBIPC_ERR_TIMEOUT`/`RBIPC_ERR_BUSY` when unresolved instead of false `RBIPC_OK`.
    - Fix `rbipc_io_handle_write_backoff()` wait-free integration (do not post `OP_READ` with a write ticket).
  - **Post-Turn Gate**: `make asan`, `make tsan`, `make clang-tidy`, `qemu-aarch64`.

---

### Phase 2 — P1 Synchronization, Wraparound, IPC & Platform Portability Fixes

- [x] **2.1** `fix(sync,futex): close Dekker fallback, proxy_seq lost-wakeup, futex2 u64 probe, and LEAF UB` — Commit: `4c972cf` (+ QEMU pre-5.16 fallback `ec242c0`)
  - **Bugs/Opts**: `B10`, `B11`, `B12`, `B13`, `B14`, `O2`
  - **Pre-Turn**: Add regression tests for `futex2_has_u64` probe, large `timeout_ns` saturation, rapid-wakeup zero-spin latency, and HW monitor predicate.
  - **Implementation**:
    - Remove `RBIPC_LEAF` from callback-invoking functions (`rbipc_sync_backoff_adaptive`, `rbipc_sync_hardware_wait*`).
    - Avoid `MEMBARRIER_CMD_GLOBAL` RCU stalls; cache whether expedited `sys_membarrier` succeeded and emit `atomic_thread_fence(memory_order_seq_cst)` on fast-path wake check if unavailable.
    - Snapshot `proxy_seq` *before* post-registration condition check to eliminate lost wakeups.
    - Fix `rbipc_futex2_has_u64()` (`ret == 0 || (ret < 0 && errno == EAGAIN)`) and clamp `timeout_ns` addition against `time_t` overflow.
    - Eliminate dual futex syscall (`O2`): wake slot first, wake proxy only if 0 woken.
    - Fix `rbipc_sync_backoff_adaptive` HW wait address and pass real slot predicates in `rbipc_batch.c`.
  - **Post-Turn Gate**: `make asan`, `make tsan`, `bench_idle_strategies`, `qemu-x86_64 -cpu SapphireRapids` (WAITPKG), `qemu-aarch64` (WFET).

- [x] **2.2** `fix(packed,io): fix 48-bit wraparound in predicates/SIMD, 4096B truncation, and shutdown drain` — Commit: `176f248`
  - **Bugs**: `B15`, `B16`, `B18`
  - **Pre-Turn**: Add 48-bit wrap tests (`ticket = (1ULL << 48) - 4`) in `test_unit_predicates.c` and `test_unit_simd_parity.c`; test `slot_size = 4095` packed ring; test FAA shutdown drain in `TRUSTED` mode.
  - **Implementation**:
    - Fix `rbipc_seq_is_behind_any()` for 48-bit modular sign extension `(int64_t)((a - b) << 16) < 0`.
    - Mask `vtgt` to 48 bits on wrap in `avx512`/`avx2`/`avx`/`sse41` SIMD scanners.
    - Enforce `len <= RBIPC_PACKED_MAX_LEN` when `ring->is_packed` in `rbipc_reserve_write_timeout` and `rbipc_commit_write`.
    - Use `memory_order_acquire` in `rbipc_ring_is_drained_on_shutdown()`; handle over-claimed FAA write tickets cleanly on shutdown.
  - **Post-Turn Gate**: `make asan`, `make tsan`, `qemu-x86_64 -cpu SapphireRapids` (AVX-512), `qemu-aarch64` (NEON).

- [x] **2.3** `fix(ipc,pubsub): fix SCM_RIGHTS alignment/FD leaks and PubSub MPK/CXL/seqlock safety` — Commit: `fcfa654`
  - **Bugs**: `B19`, `B23`
  - **Pre-Turn**: Add `SCM_RIGHTS` >8-FD UBSan + FD-leak test (`test_unit_ipc.c`) and PubSub `ISOLATED`/seqlock test (`test_unit_pubsub.c`).
  - **Implementation**:
    - Align `cmsg` buffers with `_Alignas(struct cmsghdr)`, fix `!cmsg` leak and `RBIPC_IPC_STACK_FDS`, use `MSG_CMSG_CLOEXEC`, check `MSG_CTRUNC`, and own received `event_fd` (`owns_eventfd = true`) in `rbipc_recv_fd_ex()`.
    - Add MPK `allow_write`/`deny_write`, `CXL` `clwb_fence`, and `RBIPC_PACKED_MAX_LEN` checks to `rbipc_pubsub.c`.
    - Add `rbipc_sub_validate()` / `rbipc_sub_read_copy()` for tear-free verification (export in `scripts/librbipc.sym`).
  - **Post-Turn Gate**: `make asan`, `make tsan`, `make valgrind` (via Docker), `make clang-tidy`.

- [x] **2.4** `fix(platform,memory): fix /proc/meminfo hugepage parse, fractional TSC, stream align, and overflows` — Commit: `228ae61`
  - **Bugs**: `B20`, `B21`, `B24`, `B25`, `B26`, `B27`, `B29`
  - **Pre-Turn**: Add tests for `/proc/meminfo` `"kB\n"`, ARM64 24 MHz timer math, `RBIPC_SIMULATE_L3_CACHE_SIZE=0` unaligned stream copy, `2 * data_size` overflow, negative env strings, and `RBIPC_CACHE_LINE=128`.
  - **Implementation**:
    - Fix `rbipc_huge_page_size()` trailing `\n` handling; replace hardcoded `RBIPC_HUGE_PAGE_2MB` in `ring`/`shm`/`vmem` with `rbipc_huge_page_size()`; clear `RBIPC_FLAG_HUGETLB` if `ftruncate` falls back.
    - Store exact `tsc_freq_hz` (or fixed-point) alongside `tsc_ticks_per_ns` so ARM64 (<500 MHz) and non-integer x86 frequencies never truncate to 0.
    - Guarantee `rbipc_stream_copy()` alignment >= vector width (64 B for AVX-512, 32 B for AVX2, 16 B for SSE2) and enforce threshold floor in env override; use dynamic threshold on ARM64.
    - Centralize `static _Atomic` probes into `rbipc_hardware.c` (fix L2/L3 `0` re-probe sentinel).
    - Fix `2 * data_size` & `+ help_bytes` overflow checks, `page_size` power-of-two validation, negative `strtoull` rejection, `i386` CRC32C guard, non-GCC `round_up_pow2(0)`, and `le32toh`/`le64toh` reads.
  - **Post-Turn Gate**: `make asan`, `make clang-tidy`, `qemu-aarch64` (64 B & 128 B cache lines), `qemu-x86_64 -cpu SapphireRapids`.

---

### Phase 3 — Benchmarked Performance, Architectural Refinements & Documentation Sync

- [x] **3.1** `perf(sync,io): dynamic PAUSE calibration and contention-aware prefetching` — Commit: `5d7008a` (4P-4C MPMC +44.8%: 10.57 → 15.31 Mops/s; skipped `active_producers` prefetch gate after empirical benchmark showed cold cache-line penalty)
  - **Opts**: `O3`, `O5`
  - **Pre-Turn**: Capture baseline `bench_librbipc_isolated` (1P-1C, 4P-4C) on WSL2 (+ SLURM compute nodes 8P-8C / 16P-16C if available).
  - **Implementation**: Measure actual `PAUSE` latency at startup in `rbipc_hardware.c`, wire `rbipc_sync_spin_count()` into `io`/`batch`/`pubsub`, and gate `PREFETCHW` on `active_producers <= 1`.
  - **Post-Turn Gate**: Empirical benchmark comparison (keep only if >= +5% MPMC or lower cache misses with 0% SPSC regression).

- [x] **3.2** `perf(io): FastForward shadow peer ticket caching on single-slot hot path` — Commit: `3d1d12e` (1P-1C: 20.02 → 25.34 Mops/s +26.6%; 4P-4C MPMC: 10.57 → 20.21 Mops/s +91.2% vs baseline)
  - **Pre-Turn**: Baseline 1P-1C & 4P-4C throughput and latency percentiles.
  - **Implementation**: Cache `cached_rt`/`cached_wt` locally in blocking FAA fast path, refreshing from `hdr` only when bound is reached.
  - **Post-Turn Gate**: Verify throughput/latency gain + TSan clean + `qemu-aarch64`.

- [x] **3.3** `perf(simd,stream): function-pointer ISA dispatch and AoS scalar vs SIMD empirical audit` — Commit: `4d3fed0` (B-Queue batch-32: 84.44 → 85.44 Mops/s, 11.70 ns/op; single atomic fn-ptr dispatch replaces per-call CPUID chain)
  - **Opts**: `O1`
  - **Pre-Turn**: Benchmark 4×-unrolled scalar vs. SSE4.1/AVX/AVX2/AVX-512 on WSL2 & SLURM/QEMU across batch sizes 4–64.
  - **Implementation**: Replace per-call `__builtin_cpu_supports` chains with once-initialized function pointers; retain only variants that empirically beat scalar.
  - **Post-Turn Gate**: `bench_architecture_suite`, `test_unit_simd_parity`, `qemu-x86_64 -cpu SapphireRapids`, `qemu-aarch64`.

- [ ] **3.4** `refactor(io): Strategy-pattern ops vtable per execution tier` — Commit: `_pending_`
  - **Pre-Turn**: Baseline `size lib/librbipc.a` and per-tier latency/throughput.
  - **Implementation**: Bind `const rbipc_ops_t *ops` on `rbipc_ring_t` at `create`/`attach` for `{ZeroTrust, Trusted} × {Plain, Packed}` + slow-path decorator.
  - **Post-Turn Gate**: Verify latency/throughput parity or improvement; revert if indirect call regresses p50.

- [x] **3.5** `docs(arch): synchronize ARCHITECTURE.md, BENCHMARKS.md, and Doxygen with verified architecture` — Commit: `0382778` (verified: GCC, Clang, ASan/UBSan, TSan, clang-tidy, QEMU `x86_64 -cpu max`, QEMU `aarch64` 128B cache-line geometry)
  - **Bugs**: `B31`
  - **Pre-Turn**: Audit all docs against final code (`rbipc_shm_header_t` exact 832 B / 13-line layout, `pidfd_open` zombie vs. PID-recycling accuracy, QEMU verification matrix, updated Mermaid architecture & sync diagrams, updated benchmark tables).
  - **Implementation**: Update `ARCHITECTURE.md`, `BENCHMARKS.md`, `README.md`, and Doxygen comments; verify `make docs` (via Docker Doxygen) emits 0 warnings.
  - **Post-Turn Gate**: Clean Doxygen build, markdownlint-clean docs, full CI matrix (`gcc`, `clang`, `asan`, `tsan`, `clang-tidy`, `valgrind`, `qemu-x86-avx512`, `qemu-arm64`, `qemu-arm64-128b`).

- [x] **3.6 / 4.x (`v2.0.0` MAJOR ABI v2)** — Commits: `01d3c8c` (compacted header + 128B hot-ticket separation, batch-32: 89.59 Mops/s / 11.16 ns/op), `82d5422` (`rbipc_uring_create_ex`), `988cb8c` (opt-in `RBIPC_FLAG_SOA` single-load SIMD), `099d99b` + `5bb58c8` (`v2.0.0` release).
  - **Opts**: `O8`, `O1`
  - **Pre-Turn**: Branch `rfc/abi-v2-soa`; prototype SoA `sequence[capacity]` (8 B/slot) + compacted `rbipc_shm_header_t` + 128 B hot-ticket spacing.
  - **Post-Turn Gate**: Benchmark on WSL2 + Remote SLURM cluster (multi-socket `perf c2c`); merge only if empirical gains justify `RBIPC_VERSION = 2`.

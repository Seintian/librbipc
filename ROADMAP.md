# `librbipc` — Resumable Implementation Roadmap & TODO Map

> **Purpose**: Single source of truth for auditing, fixing, verifying, and optimizing `librbipc` through atomic conventional commits. Designed for **effortless interruption recovery**: every iteration records its status, pre-/post-implementation gates, QEMU/hardware verification targets, documentation updates, and landed commit SHA.

---

## Session Resume State

- **Last Landed Commit**: 19.10 `feat(benchmarks)` environment fingerprint native in every harness emitter + env-helper unit tests (`73e7df0`); previously released as **v3.2.0** (tag on the 20.7 `fix(io)` acquire-side poison self-release `7e94f27` + docs commits `39196e6`/`35d0aa5`)
- **Active Phase**: Phases `0`–`17` complete on `v3.0.0`; Phase 18 remediation complete; **Phase 19 triage complete (19.10 landed)**; **Phase 20 per-public-API remediation complete (20.5a–20.8, 20.7)** — **no `[ ]` items remain in ROADMAP.md**
- **Next Uncompleted Iteration**: **none — the roadmap is fully completed.** Next session should plan the next phase (candidates: post-v3.2.0 stabilization, the 20.7-style untrusted-mode sweep at other oversubscription ratios, or new feature work per the long-term architecture goals); cluster confirmation of 20.7 was recorded on dijkstra01 (3/3 PASS)
- **Pre-Phase-5 Baseline (WSL2 i5-10400F 5C/10T, GCC 14.2.0, 500k iters, `bench_librbipc_isolated`)**:
  - Batch-32 `[TRUSTED][PACKED]` 1P-1C: **90.72 Mops/s** (11.02 ns/op)
  - Ptr-8B `[TRUSTED][PACKED]` 1P-1C: **21.00 Mops/s** (47.62 ns/op)
  - Ptr-8B `[TRUSTED][PACKED]` 2P-2C: **17.66 Mops/s** (56.63 ns/op)
  - Batch-32 `[TRUSTED][PACKED]` 2P-2C: **17.31 Mops/s** (57.78 ns/op)
- **Post-Phase-5 Verified Results (WSL2 i5-10400F 5C/10T, GCC 14.2.0 `-flto=auto`, Clang 19.1.7, ASan/UBSan, TSan, clang-tidy, clang-format)**:
  - Batch-32 `[TRUSTED][PACKED][SOA]` 1P-1C: **110.34 Mops/s** (9.06 ns/op, **+21.6%** vs AoS baseline)
  - Batch-32 `[TRUSTED][SOA]` (unpacked `soa_lens`) 1P-1C: **105.89 Mops/s** (9.44 ns/op)
  - Batch-32 `[TRUSTED][PACKED]` (AoS) 1P-1C: **89.41 Mops/s** (11.18 ns/op)
  - Ptr-8B `[TRUSTED][PACKED]` 2P-2C: **18.75 Mops/s** (53.32 ns/op, **+6.2%** vs baseline)
  - Batch-32 `[TRUSTED][PACKED]` 2P-2C: **17.38 Mops/s** (57.55 ns/op)
  - Full CI matrix: GCC 38/38, Clang 38/38, ASan/UBSan 38/38, TSan 38/38 (with UB-free atomic SoA SIMD), `clang-tidy` 0 errors, `clang-format` 0 violations, `inspect_codebase.py` 99/99 symbols (0 leaks).
- **Host Verification Environment (current Home PC, 2026-12-20)**: WSL2 Debian 13 trixie (kernel 6.18.33.2-microsoft-standard-WSL2) on i5-10400F — **6C/12T physical, 10 vCPUs exposed** via `.wslconfig` `processors=10` (the "5C/10T" label in `benchmarks/results/README.md` is this VM cap, not the silicon); GCC 14.2.0 (`-std=c23` probed), Clang/LLVM 23.1.8 (`clang-format`/`clang-tidy` from apt.llvm.org, matching the repo standard), gitleaks 1.8.1, pkg-config 1.9.8, Doxygen 1.9.8, valgrind 3.24.0, Docker available. Heavy/absolute benchmarks remain on SLURM: the WSL2 vCPU↔physical-core mapping is opaque to the guest and `bench-env-check` cannot verify governor/AC state (no cpufreq/power_supply sysfs in the guest). Historical laptop host: Linux 7.3.6-1-cachyos (`x86_64`, GCC 16.2.1 `-std=c2y`/`-std=c99`, Clang 23.1.5, LLVM 23 toolchain, Doxygen 1.18.0, Docker available); historical Phase 5 baseline on WSL2 Linux 6.18.33.2 (`i5-10400F`, GCC 14.2.0, Clang 19.1.7)
- **Emulation Environment**: Docker-hosted `qemu-x86_64` (AVX-512 / WAITPKG / CLWB / PKU / MOVDIR64B / ENQCMD), `qemu-aarch64` (ARM64 NEON / WFET / weak memory ordering / 64 B & 128 B cache lines)
- **Cluster Environment (Multi-Socket / High-Core MPMC)**: Remote SLURM (`ssh <user>@<slurm-host>` → compute nodes, off-hours only; **scratch in `/tmp` or `$TMPDIR` only, never `$HOME`; check `quota -v` before/after; delete everything on session exit**)

### Standing Invariants (Apply to EVERY Iteration)
1. **Atomic Commits**: One logical change per commit with conventional commit message (`fix(...)`, `perf(...)`, `refactor(...)`, `build(...)`, `docs(...)`).
2. **Hardware Adaptability**: Never hardcode host-specific geometry (cache line size, page size, huge page size, TSC GHz, PAUSE cycles, ISA extensions). Respect deterministic compile-time architecture baselines (`RBIPC_CACHE_LINE`, without unstable `__GCC_DESTRUCTIVE_SIZE`) and runtime probing (`sysconf`, CPUID, `CTR_EL0`).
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

- [x] **3.4** `refactor(io): Strategy-pattern ops vtable per execution tier` — Status: **Skipped (Won't Do)**
  - **Rationale**: Static branch prediction + LTO inlining on `ring->is_trusted`/`is_packed`/`is_soa` achieves 5–6 ns/op without indirect-call BTB/pipeline penalty; keeping direct inlined dispatch preserves peak throughput.

- [x] **3.5** `docs(arch): synchronize ARCHITECTURE.md, BENCHMARKS.md, and Doxygen with verified architecture` — Commit: `0382778` (verified: GCC, Clang, ASan/UBSan, TSan, clang-tidy, QEMU `x86_64 -cpu max`, QEMU `aarch64` 128B cache-line geometry)
  - **Bugs**: `B31`
  - **Pre-Turn**: Audit all docs against final code (`rbipc_shm_header_t` exact 832 B / 13-line layout, `pidfd_open` zombie vs. PID-recycling accuracy, QEMU verification matrix, updated Mermaid architecture & sync diagrams, updated benchmark tables).
  - **Implementation**: Update `ARCHITECTURE.md`, `BENCHMARKS.md`, `README.md`, and Doxygen comments; verify `make docs` (via Docker Doxygen) emits 0 warnings.
  - **Post-Turn Gate**: Clean Doxygen build, markdownlint-clean docs, full CI matrix (`gcc`, `clang`, `asan`, `tsan`, `clang-tidy`, `valgrind`, `qemu-x86-avx512`, `qemu-arm64`, `qemu-arm64-128b`).

- [x] **3.6 / 4.x (`v2.0.0` MAJOR ABI v2)** — Commits: `01d3c8c` (compacted header + 128B hot-ticket separation, batch-32: 89.59 Mops/s / 11.16 ns/op), `82d5422` (`rbipc_uring_create_ex`), `988cb8c` (opt-in `RBIPC_FLAG_SOA` single-load SIMD), `099d99b` + `5bb58c8` (`v2.0.0` release), `ce11b92` (release CI SONAME), `564768f` (`soa_seqs` authoritative in trusted mode), `e70c1e8` (`soa_lens` contiguous unpacked SoA).
  - **Opts**: `O8`, `O1`
  - **Pre-Turn**: Branch `rfc/abi-v2-soa`; prototype SoA `sequence[capacity]` (8 B/slot) + compacted `rbipc_shm_header_t` + 128 B hot-ticket spacing.
  - **Post-Turn Gate**: Benchmark on WSL2 + Remote SLURM cluster (multi-socket `perf c2c`); merge only if empirical gains justify `RBIPC_VERSION = 2`.

---

### Phase 5 — Exhaustive Multi-Layer Audit Remediation, SoA Completion & DevOps Hardening

> Every iteration below is atomic, resumable (`[ ]` pending, `[/]` in progress, `[x]` landed + SHA), and gated by pre- and post-iteration tests & benchmarks.

- [x] **5.0** `chore(agent,hooks): add AGENTS.md, migrate skill to .agents/skills, add hooks.json, and harden git hooks` — Commit: `6f4ae80`
  - **Findings**: Workspace discovery gap (`.gemini/skills/` not auto-discovered by Antigravity; missing root `AGENTS.md` and `.agents/hooks.json`), unquoted `${STAGED_FILES}` in `.githooks/pre-commit`, missing Clang test & `pkg-config --validate` in `.githooks/pre-push`.
  - **Implementation**: Add `AGENTS.md`, `.agents/skills/librbipc-dev/SKILL.md`, `.agents/hooks.json` + `.agents/hooks/check_format.sh`, harden `.githooks/*`, and record Phase 5 resumable plan in `ROADMAP.md`.
  - **Post-Turn Gate**: Verify `hooks.json` syntax, hook executable permissions, and clean `git status`.

- [x] **5.1** `fix(platform,memory): fix WRPKRU memory clobber, MPK mseal/MT/musl, CRC32C endian/UB, HugeTLB vmem/shm, and TSC/RISC-V portability` — Commit: `deccad7`
  - **Pre-Turn**: Baseline GCC/Clang tests + `bench_librbipc_isolated`.
  - **Implementation**:
    - `src/memory/rbipc_mpk.h`: add `"memory"` clobber to `rdpkru`/`wrpkru`.
    - `src/memory/rbipc_mpk.c`: skip `pkey_free(data_pkey)` when `is_sealed`; guard glibc `pkey_*` for musl/non-x86_64; handle `ENOSPC` in `rbipc_mpk_available()`; clear `AD` bit alongside `WD` in `rbipc_mpk_allow_write()`.
    - `src/platform/rbipc_arch.h`: eliminate strict aliasing UB & big-endian corruption in `rbipc_crc32c_sw`/`arm` (`memcpy` + `le32toh`/`le64toh`); guard `_SC_LEVEL*` with `#ifdef`; fix RISC-V `pause` HINT encoding; check `clock_gettime`; save/restore `errno` in `rbipc_huge_page_size()`.
    - `src/platform/rbipc_hardware.c`: clamp Method 1/2 `tsc_ticks_per_ns >= 1`; guard `l3 * 3` overflow; reject `0` in `ONLINE_CORES`/`TSC_FREQ` overrides.
    - `src/memory/rbipc_shm.c/.h`: track `used_hugetlb` on `memfd_create` fallback; check `trunc_size < total_size` overflow; fix off-by-one `slot_size` bound; align `rbipc_shm_seal` docstring.
    - `src/memory/rbipc_vmem.c`: hugepage-aligned double-mapping reservation when `data_size >= huge_page_size`; add `SIZE_MAX / 2` guard & `mseal`-tolerant unmap in `rbipc_vmem_unmap_double()`.
    - `src/memory/rbipc_cxl.c/.h`: add `O_CLOEXEC`, add `RBIPC_FLAG_SOA` to `known_flags`, include `<stdatomic.h>` unconditionally.
    - `src/memory/rbipc_stream.c`: scope `rbipc_stream_copy_avx2_blocks` inside `#if defined(__GNUC__) || defined(__clang__)`.
    - Tests: exercise actual streaming threshold (`>= 256 KB`) in `test_unit_stream.c`; replace hardcoded `RBIPC_HUGE_PAGE_2MB` in `test_unit_shm.c`.
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make asan`, `make clang-tidy`, and `bench_librbipc_isolated`.

- [x] **5.2** `fix(sync,futex,uintr): fix Dekker wake fence, futex_word TOCTOU, -EINTR collision, ARM64 LDAXR alignment, deadline overflow, and UINTR guard` — Commit: `0fe7bc6`
  - **Pre-Turn**: Capture pre-iteration `test_unit_sync` + `bench_librbipc_isolated`.
  - **Implementation**:
    - `src/sync/rbipc_sync.c/.h`: insert `rbipc_sync_fast_wake_fence()` in `rbipc_sync_dispatch_wake()`; saturate `deadline_ns` addition in `rbipc_sync_state_init()`; enforce deadline in `rbipc_sync_backoff_adaptive()`; move `rbipc_get_tsc_ticks_per_ns()` before `UMONITOR`; fix ARM64 `ldaxr %w0` 32-bit alignment + `sevl; wfe`; pass pre-scan `expected_futex_val` into `rbipc_sync_wait_registered_or_shutdown()`.
    - `src/sync/rbipc_futex.c/.h`: map `-EINTR` to `RBIPC_OK` and unknown negative errnos to `RBIPC_ERR_SYS` (closing `-EINTR == RBIPC_ERR_FULL` collision); fix `rbipc_futex_has_waitv()` seccomp `EPERM` probe; snapshot `proxy_seq` before re-check in fallback path; avoid `FUTEX2_SIZE_U64` wait/wake mismatch; fix 32-bit `time_t` saturation.
    - `src/sync/rbipc_uintr.c`: guard `SENDUIPI` against unregistered `#GP(0)` and allow valid vector `0` when registered.
    - Tests: revive dead NULL-waiters sub-test in `test_unit_sync.c:86`, replace `{}` with `{0}`, add `-EINTR` & deadline-overflow tests.
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make tsan`, `make clang-tidy`, and `bench_librbipc_isolated`.

- [x] **5.3** `fix(core,io,audit): fix Zero-Trust SoA recovery hangs, release lease guard, batch stale-ticket deadlock, FAA shutdown deadlock, and WAIT_FREE+ISOLATED` — Commit: `6f40efd`
  - **Pre-Turn**: Capture pre-iteration tests + `bench_librbipc_isolated` (1P-1C & 2P-2C).
  - **Implementation**:
    - `src/audit/rbipc_audit.c/.h`: mirror `soa_seqs[idx]` (+ CXL `clwb`/`clwb_fence`) on every recovery/poison/lease-revocation; fix `rbipc_audit_check_and_heal_ticket_hole()` packed `slot->state` check; use `le32toh`/`le64toh`.
    - `src/io/rbipc_batch.c`: fix line 693 `rbipc_batch_scan_ready()`; reload stale ticket on `avail == 0` in write/read batch loops; snapshot `futex_seq` before post-registration scan; call `rbipc_waitfree_cooperative_help(ring)`; fix CXL flushes (`soa_seqs` in Zero-Trust+SoA, drop redundant `soa_lens` flush on release).
    - `src/io/rbipc_io.c/.h`: guard `soa_seqs` store/flush/wake on `if (!released) return RBIPC_ERR_TIMEOUT;`; avoid clobbering `soa_lens`/`slot->state` before CAS check in `rbipc_abort_write()`; fix FAA shutdown abandonment; return `RBIPC_ERR_POISONED` in `TRUSTED|PACKED` single-slot read; prefetch `seq_ptr`/`len_ptr` in `TRUSTED|SOA`; stamp/CAS `consumer_pid` in Zero-Trust+Packed; fix CXL flushes.
    - `src/core/rbipc_waitfree.c`: wrap payload `memcpy` in MPK allow/deny when `ring->is_isolated`; prevent help-slot leak on timeout and reclaim dead `owner_pid` entries.
    - `src/core/rbipc_ring.c`: fix `rbipc_get_slot_stats()` for `TRUSTED|PACKED|SOA` and `TRUSTED` unpacked; reject invalid wait policy `3`; flush `shutdown_flag` on CXL.
    - `src/io/rbipc_simd.c`, `rbipc_dma.c`, `rbipc_uring.c`: TSan-safe SoA SIMD guard; fix signed `start_t + k` overflow UB; bounded spin + `IDXD_OP_FLAG_CC` in DSA dispatch; zero `io_uring_params` on retry.
    - Tests: add Zero-Trust+SoA, `TRUSTED|SOA` unpacked (`soa_lens`), `abort_write`+SoA, `get_slot_stats`+SoA, MPMC batch contention, `WAIT_FREE|ISOLATED`, `test_e2e_chaos` progress check, and SoA SIMD parity tests.
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make CC=clang clean all test`, `make asan`, `make tsan`, `make clang-tidy`, and `bench_librbipc_isolated`.

- [x] **5.4** `fix(ipc,pubsub): fix PubSub wrap-around abort deadlock, seqlock torn reads, NULL-arg hang, SoA/CXL support, and SCM_RIGHTS MSG_CTRUNC FD leak` — Commit: `5fbb95e`
  - **Pre-Turn**: Capture pre-iteration `test_unit_pubsub` / `test_unit_ipc` + `bench_librbipc_isolated`.
  - **Implementation**:
    - `src/ipc/rbipc_pubsub.c`: PubSub-specific poison helper for wrap-around `rbipc_publish_abort()`; seqlock pre-write sequence invalidation for tear-free `rbipc_sub_validate()`/`rbipc_sub_read_copy()`; NULL output validation in `rbipc_sub_read()`; `RBIPC_FLAG_SOA` and full `RBIPC_FLAG_CXL` support.
    - `src/ipc/rbipc_ipc.c`: close all received FDs on `MSG_CTRUNC`; add `MSG_NOSIGNAL`, `#include <stdlib.h>`, `CMSG_LEN(0)`, and `errno` preservation.
    - `include/rbipc_pubsub.h` & `include/rbipc.h`: align `rbipc_sub_create()` docstring, add `RBIPC_NODISCARD` on `rbipc_stream_copy()`, remove `RBIPC_PURE` from `rbipc_shm_hugetlb_available()`, fix Doxygen blocks & `RBIPC_CACHE_LINE` comment.
    - Tests: add wrap-around abort, concurrent seqlock copy, NULL-arg `rbipc_sub_read`, SoA PubSub, and `MSG_CTRUNC` FD-leak tests.
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make asan`, `make tsan`, `make clang-tidy`, and `bench_librbipc_isolated`.

- [x] **5.5** `fix(tools,benchmarks): add ABI v2 SoA support, fix hugepages MADV_DONTNEED corruption, MPMC benchmark deadlocks, and portability` — Commit: `b2397c7`
  - **Pre-Turn**: Build all tools & benchmarks cleanly.
  - **Implementation**:
    - `tools/rbipc_stat.c`: add `is_soa` to JSON/Prometheus/Human output; default `opt_slots = false` + `--no-slots`; fix `-w` missing-arg handling; run `--audit` inside `--watch`.
    - `tools/rbipc_telemetry_stress.c`: clean up resources on error and check `pthread_create()`.
    - `benchmarks/architecture/arch_hugepages.c`: fix `data_base` mask corruption and pre-fault `ring_std` before timer `t2`.
    - `benchmarks/bench_librbipc_isolated.c` & `benchmarks/suite/suite_mpmc.c`: fix `lcm(num_prods, num_cons)` / `(total/np)*np` MPMC deadlocks; add `--soa` flag; guard x86 `pause`; fix `BENCH_MODE_COPY` & volatile sink.
    - `benchmarks/architecture/arch_pubsub.c`, `arch_simd.c`, `arch_batching.c`, `comp_throughput.c`, `comp_latency.c`, `idle/idle_common.h`: fix 8B multiplier & delivered count, guard x86 SIMD/asm, fix core pinning, attach rings after `fork()`.
  - **Post-Turn Gate**: Build & smoke-test all benchmarks (including `--soa`) and tools; `make clang-tidy`.

- [x] **5.6** `fix(build,ci,scripts): fix Makefile C++ EXTRA_CFLAGS/valgrind/docs/changelog/format/LTO, Doxyfile, Dockerfiles, CI, and Python scripts` — Commit: `e9167ca`
  - **Pre-Turn**: Capture pre-iteration build/install/pkg-config checks.
  - **Implementation**:
    - `Makefile`: pass `$(EXTRA_CFLAGS)` + `CXXFLAGS` to C++ test rule; fix `valgrind`/`docs`/`format` error masking; add `| $(BUILDDIR)` to `docs`; make `changelog` non-destructive; remove `-flto` from sanitizer/coverage `LDFLAGS` & fix parallel `clean test` race; remove hardcoded `-checks=` in `clang-tidy`; fix `compile_commands.json` prereqs & `CXX`/`MARCH`; update `DIST_FILES` & comment; remove duplicate `.PHONY` and stray `.d` files in `bin/`.
    - `librbipc.pc.in`, `Doxyfile`, `Dockerfile`, `.github/workflows/ci.yml`, `.github/workflows/release.yml`, `scripts/*`, `.editorconfig`, `.gitignore`, `.clangd`.
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make CC=clang clean all test`, `make install/uninstall` + `pkg-config --validate`, `make clang-tidy`, `python3 scripts/inspect_codebase.py`.

- [x] **5.7** `docs(arch,readme,changelog): synchronize README, ARCHITECTURE, BENCHMARKS, PROFILING_ANALYSIS, and CHANGELOG with ABI v2 + SoA` — Commit: `61fdbb1`
  - **Pre-Turn**: Verify code/API/benchmark parity against docs.
  - **Implementation**: Reconcile `README.md`, `ARCHITECTURE.md`, `BENCHMARKS.md`, `PROFILING_ANALYSIS.md`, and `CHANGELOG.md` (fix `rbipc_destroy_ring`, 11-line header diagram + `help_slots`/`soa_seqs`/`soa_lens`, SCM_RIGHTS 253, spin count `[8, 64]`, Tier 2 store count, `hdr->futex_waiters`, subsystem count 7, and `[Unreleased]` links).
  - **Post-Turn Gate**: Final full verification matrix (`gcc`, `clang`, `asan`, `tsan`, `clang-tidy`, `inspect_codebase.py`, `bench_librbipc_isolated` with and without `--soa`).

- [x] **5.8** `refactor(core,memory,io,sync,platform): strip all remaining structural and logical workarounds across src/` — Commit: `0b8aa4b`
  - **Pre-Turn**: Capture pre-iteration tests & benchmarks.
  - **Implementation**:
    - `src/core/rbipc_ring.c` & `rbipc_internal.h`: return exact `int` status from `rbipc_ring_alloc_handle()` (no `NULL` -> `RBIPC_ERR_NOMEM` masking); unify HugeTLB fallback cleanly in `rbipc_create_ex()` (no silent fallback inside `rbipc_shm_create_ex()` that mis-stamps `is_hugetlb`); extract single-source-of-truth `RBIPC_KNOWN_CREATE_FLAGS` and `rbipc_calc_soa_ptrs()`; check `rbipc_shm_seal(fd)` return value properly.
    - `src/memory/rbipc_vmem.c` & `rbipc_mpk.c`: return `RBIPC_ERR_NOTSUP` from `rbipc_vmem_seal()` when unsupported (remove redundant `rbipc_mseal_available()` workaround); remove dead `ctrl_pkey`.
    - `src/memory/rbipc_stream.c`: handle `rbipc_abort_write()` return value cleanly in `rbipc_write_stream_timeout()`.
    - `src/io/rbipc_io.c`: remove bogus 48-iteration lag-spin & ticket-leak in `rbipc_io_complete_read_acquisition()`; call `rbipc_waitfree_cooperative_help(ring)` in `rbipc_io_handle_read_backoff()`.
    - `src/io/rbipc_dma.c`: replace hardcoded `/dev/dsa/wq0.0` with `/dev/dsa/wq*` enumeration; replace arbitrary `10000000U` spin count with monotonic deadline; drop unused fn-ptr wrapper & dead `rbipc_dma_movdir64b`.
    - `src/platform/rbipc_hardware.h/.c`: remove dead Skylake/Kaby Lake CPUID model macros; use `rbipc_clock_monotonic_ns()` in `rbipc_detect_tsc_ticks_per_ns()`.
    - `src/sync/rbipc_uintr.c/.h`: align `rbipc_uintr_available()` and Doxygen with actual implementation (return `false` until full UITT registration is wired).
  - **Post-Turn Gate**: Full verification matrix (`gcc`, `clang`, `asan`, `tsan`, `clang-tidy`, `bench_librbipc_isolated` with and without `--soa`).

---

### Phase 6 — Repository-Wide Modernization & Obsolete Code Removal

> Every iteration below is atomic, resumable (`[ ]` pending, `[/]` in progress, `[x]` landed + SHA), and gated by pre- and post-iteration tests, sanitizers, static analysis, and benchmarks.

- [x] **6.1** `refactor(platform,memory,sync,io): adopt ISO C23 stdbit, stdckdint, alignas, and modern attributes` — Commit: `79a05c3`
  - **Pre-Turn**: Pre-Phase-6 baseline captured (`2f7bcb7`: Batch-32 SoA+Packed 110.34 Mops/s, AoS+Packed 89.41 Mops/s, 2P-2C Ptr-8B 18.75 Mops/s; GCC/Clang/ASan/TSan 38/38 PASS).
  - **Implementation**:
    - `src/platform/rbipc_math.h`: adopt ISO C23 `<stdbit.h>` (`stdc_bit_ceil`, `stdc_has_single_bit`, `stdc_count_ones`, `stdc_trailing_zeros`) and `<stdckdint.h>` (`RBIPC_CKD_ADD`, `RBIPC_CKD_SUB`, `RBIPC_CKD_MUL` with `__builtin_*_overflow` C11/C++20 fallback).
    - `src/platform/rbipc_attr.h` & `include/rbipc.h`: add C23/C++20 `RBIPC_MAYBE_UNUSED` / `RBIPC_NORETURN`.
    - Replace legacy `_Alignas` with ISO C23/C++20 `alignas` in `src/core/rbipc_waitfree.h`, `src/io/rbipc_dma.h`, `src/ipc/rbipc_ipc.c`.
    - Replace manual overflow checks with `RBIPC_CKD_ADD`/`RBIPC_CKD_MUL` in `src/memory/rbipc_shm.c`, `src/memory/rbipc_vmem.c`, `src/sync/rbipc_sync.c`, `src/sync/rbipc_futex.c`, `src/platform/rbipc_hardware.c`.
    - Replace raw `__builtin_ctz` in `src/io/rbipc_simd.c` with `rbipc_ctz_32`.
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make CC=clang clean all test`, `make asan`, `make tsan`, `make clang-tidy`, `clang-format --dry-run --Werror`, `bench_librbipc_isolated`.

- [x] **6.2** `refactor(src,tests): remove dead and obsolete functions, macros, and redundant includes` — Commit: `13bad0b`
  - **Implementation**:
    - Remove dead functions with 0 callers: 7 `rbipc_hardware_*` wrappers (`rbipc_hardware.{h,c}`), 3 legacy non-`_ex` audit wrappers (`rbipc_audit.{h,c}`), 2 legacy non-`_ex` slot recovery wrappers (`rbipc_slot.{h,c}`), `rbipc_dma_movdir64b`, `rbipc_senduipi`, `rbipc_cpu_tpause`, `rbipc_ring_is_valid`, `rbipc_slot_is_{vacant,ready}_packed`.
    - Remove obsolete `FUTEX_WAKE_OP` family (`rbipc_futex_wake_op` + `RBIPC_FUTEX_OP_*` + `FUTEX_OP_*` and its orphaned test).
    - Remove dead macros (`RBIPC_DSA_WQ_PATH`, `RBIPC_CPUID_EDX_UINTR_BIT`, `RBIPC_HELP_FAST_TRIES`, `RBIPC_STREAM_THRESHOLD`, `FUTEX2_SIZE_U8/U16`, `FUTEX2_PRIVATE`, unused fallback macros in `rbipc_shm.c`/`rbipc_mpk.c`/`rbipc_uring.c`).
    - Clean redundant `#include`s and orphaned Doxygen in `rbipc_uintr.c`, `rbipc_arch.h`, `rbipc_sync.h`.
  - **Post-Turn Gate**: GCC/Clang/ASan/TSan/`clang-tidy`/`clang-format`/`inspect_codebase.py` (99/99 ABI parity) + `bench_librbipc_isolated`.

- [x] **6.3** `refactor(src,tests,tools,benchmarks): use ISO C23 {} initializers, replace deprecated POSIX APIs, and remove C++ test` — Commits: `0c6432e`, `0216787`
  - **Implementation**:
    - Replace deprecated POSIX `usleep()` → `nanosleep()` and unsafe `strcpy()` → `memcpy()`/`snprintf()` in `tests/`.
    - Replace unseeded `rand()` in `tests/audit/test_e2e_chaos.c` with deterministic xorshift64.
    - Modernize `tests/core/test_unit_cpp_compat.cpp` to C++20 (`std::jthread`, `std::array`, `std::string_view`, `constexpr`).
    - Fix dead branch/leaks/unchecked returns/`PRIu64` in `tools/rbipc_telemetry_stress.c` and geometry-neutral HugePages/`PRIu64` in `tools/rbipc_stat.c`.
    - Modernize `benchmarks/bench_common.h`, `bench_suite.c`, `suite_latency.c`, `bench_librbipc_isolated.c`.
  - **Post-Turn Gate**: GCC/Clang/ASan/TSan/`clang-tidy`/`clang-format` + tools & benchmark smoke tests.

- [x] **6.4** `chore(scripts,build,ci): make repo C-only with docker-cpp-compat, remove dead scripts, and modernize DevOps` — Commit: `b24f6b9`
  - **Implementation**:
    - Deleted `scratch/`, `scripts/compare_benchmark_results.py`, `scripts/benchmark_runner_throttled.py`, and legacy `.gemini/` redirect.
    - Stripped C++ test rules from `Makefile`, `.clangd`, `Dockerfile.qemu`, `scripts/gen_compile_commands.py`; added `make docker-cpp-compat` for `extern "C"` header verification inside Docker.
    - Fixed `Doxyfile` `PREDEFINED`, replaced `bc -l` with `awk` in `Makefile`, synced `compile_flags.txt`, added `benchmarks/` to `.github/workflows/ci.yml` `clang-format` gate.
    - Modernized `scripts/*.py` (`pathlib.Path`, `encoding="utf-8"`, Python 3.10+ type hints, dynamic CPU count/version/`tempfile`, `.sym` 1-to-1 cross-check in `inspect_codebase.py`).
  - **Post-Turn Gate**: `make CC=gcc clean all test`, `make CC=clang clean all test`, `python3 scripts/inspect_codebase.py` (99/99 headers == `.sym` == `.so`), repo-wide `clang-format --dry-run --Werror` (0 violations).

- [x] **6.5** `docs: synchronize CHANGELOG and ROADMAP with Phase 6 modernization` — Commit: `_final_`
  - **Implementation**: Updated `CHANGELOG.md` and `ROADMAP.md` with Phase 6 commits and final verification matrix.
  - **Post-Turn Gate**: Full verification matrix — GCC 37/37 PASS, Clang 37/37 PASS, ASan/UBSan 37/37 PASS, TSan 37/37 PASS, `clang-tidy` 0 errors, repo-wide `clang-format` 0 violations, `inspect_codebase.py` 99/99 (0 leaks, 0 `.sym` mismatches), `bench_librbipc_isolated` verified (Batch-32 SoA+Packed 95.93–104.25 Mops/s, SoA unpacked 92.27 Mops/s, AoS+Packed 79.36–92.71 Mops/s, 2P-2C Batch-32 17.34 Mops/s).

---

### Phase 7 — Full ISO C23 Modernization & C11 Fallback Audit

- [x] **7.1** `refactor(include,src,tests,tools,benchmarks): adopt ISO C23 [[nodiscard]], thread_local, enum : uint32_t, unnamed params, and prune obsolete C11 fallbacks` — Commit: `9cc80d7`
  - **Implementation**:
    - Reorder `RBIPC_NODISCARD` before `RBIPC_API`/`RBIPC_INTERNAL`/`RBIPC_INLINE` and define `RBIPC_NODISCARD` as ISO C23 `[[nodiscard]]` (retaining `__attribute__((warn_unused_result))` only in public headers for downstream C11/C17 callers).
    - Replace `_Thread_local` → `thread_local`, adopt `enum : uint32_t` fixed underlying types, replace unused-parameter `(void)param;` casts with ISO C23 unnamed parameters (N2510), and remove obsolete `#include <stdbool.h>` across `src/`, `tests/`, `tools/`, `benchmarks/`.
    - Remove dead C11 fallback from `Makefile` (`|| echo -std=c11`) and dead C99/C11 branches in `src/platform/rbipc_attr.h`; enable `<stdbit.h>`/`<stdckdint.h>` detection for `__STDC_VERSION__ >= 202000L` (GCC 13 `-std=c2x` + GCC 14/Clang 18+ `-std=c23`).
  - **Post-Turn Gate**: GCC/Clang/ASan/TSan/`clang-tidy`/`clang-format`/`inspect_codebase.py`.

- [x] **7.2** `refactor(src,tests,tools,benchmarks): replace legacy NULL with ISO C23 nullptr` — Commit: `cf1de17`
  - **Implementation**: Replaced 1,001 code `NULL` tokens with ISO C23 `nullptr` across 89 files (`src/`, `tests/`, `tools/`, `benchmarks/`).
  - **Post-Turn Gate**: GCC 37/37, Clang 37/37, `clang-tidy` 0 errors, `clang-format` 0 violations.

- [x] **7.3** `docs: document ISO C23 policy and exact rationale for remaining fallbacks` — Commit: `_final_`
  - **Implementation**: Documented the ISO C23 requirement and exact rationale for the 3 remaining fallbacks (public header C11/C++20 consumers, `<stdckdint.h>` on GCC 13, `<stdbit.h>` on glibc < 2.39 / musl) in `ARCHITECTURE.md`, `README.md`, `CHANGELOG.md`, and `ROADMAP.md`.
  - **Post-Turn Gate**: Full verification matrix — GCC 37/37, Clang 37/37, ASan/UBSan 37/37, TSan 37/37, `clang-tidy` 0 errors, repo-wide `clang-format` 0 violations, `inspect_codebase.py` 99/99 (0 leaks), `bench_librbipc_isolated` verified (Batch-32 SoA+Packed 99.02 Mops/s / 10.10 ns/op, AoS+Packed 89.08 Mops/s / 11.23 ns/op).

---

### Phase 8 — Layered ISO C Standard Compatibility (`C2y/C26 → C23 → C11/C17 → C99`)

- [x] **8.1** `feat(platform,include): add layered ISO C2y/C23/C11/C99 compatibility layer and C99 atomics` — Commit: `38fba51`
  - **Implementation**:
    - Define `RBIPC_CSTD_C2Y`/`C23`/`C11`/`C99`, layered `RBIPC_ATOMIC(T)` + C99 `__atomic_*` `<stdatomic.h>` parity, layered `alignas`/`alignof`/`static_assert`/`RBIPC_THREAD_LOCAL`/`RBIPC_ZERO_INIT`/`RBIPC_ENUM_TYPE`/`RBIPC_UNUSED_PARAM`/`nullptr`, and layered attributes in `include/rbipc.h`, `src/platform/rbipc_attr.h`, and `src/platform/rbipc_math.h`.
    - Update `Makefile` `CSTD` auto-detection to prefer `-std=c2y` → `-std=c23` → `-std=c2x` → `-std=c17` → `-std=c11` → `-std=c99`.
  - **Post-Turn Gate**: Verify default GCC (`-std=c23`) and Clang (`-std=c2y`) builds & tests pass.

- [x] **8.2** `refactor(src,tests,tools,benchmarks): migrate codebase to layered C2y/C23/C11/C99 abstractions` — Commits: `f681662`, `8821dc1`
  - **Implementation**: Migrated `_Atomic T` → `RBIPC_ATOMIC(T)`, `= {}` → `= RBIPC_ZERO_INIT`, `thread_local` → `RBIPC_THREAD_LOCAL`, `enum : T` → `enum ... RBIPC_ENUM_TYPE(T)`, unnamed params → `RBIPC_UNUSED_PARAM(T, name)`, fixed `alignas(alignof(struct cmsghdr))` in `rbipc_ipc.c` and missing `<errno.h>` in `suite_common.h`.
  - **Post-Turn Gate**: Full 8-configuration matrix PASS (296/296 tests): GCC (`c99`, `c11`, `c17`, `c23`) and Clang (`c99`, `c11`, `c23`, `c2y`), all 7 benchmark binaries compiled cleanly in C99.

- [x] **8.3** `ci,docs: add C99/C11/C23/C2y matrix verification and document layered C compatibility` — Commit: `_final_`
  - **Implementation**: Added `test-cstd-matrix` to `Makefile`, updated `Doxyfile` `PREDEFINED`, `.github/workflows/ci.yml` (C99 + C11 + latest), `ARCHITECTURE.md` (§7.11), `README.md`, `CHANGELOG.md`, and `ROADMAP.md`.
  - **Post-Turn Gate**: Full verification matrix — GCC (`c99`/`c11`/`c17`/`c23`) 37/37, Clang (`c99`/`c11`/`c23`/`c2y`) 37/37, ASan/UBSan 37/37, TSan 37/37, `clang-tidy` 0 errors, repo-wide `clang-format` 0 violations, `inspect_codebase.py` 99/99 (0 leaks), `bench_librbipc_isolated` verified in both C23 and C99 (Batch-32 SoA+Packed **94.20 Mops/s / 10.62 ns/op** in C99).

---

### Phase 9 — Multi-Compiler & Multi-Standard CI / Docker Matrix

- [x] **9.1** `build(docker,make): add versioned AR resolution, multi-compiler Dockerfile, Dockerfile.musl, and docker-matrix/docker-musl targets` — Commits: `9fc46a0`, `3c3c959`
  - **Implementation**:
    - Resolved version-matched `gcc-ar-<ver>` / `llvm-ar-<ver>` in `Makefile` for LTO compatibility across versioned compilers (`gcc-12/13/14`, `clang-17/18/19`).
    - Refined `test-cstd-matrix` to sweep `-std=c99`, `-std=c11`, `-std=c17`, `-std=c23` (or `-std=c2x`), and `-std=c2y` without redundant runs.
    - Upgraded `Dockerfile` (Ubuntu 24.04) with `gcc-12/13/14` + `clang-17/18/19` + `llvm-17/18/19`; added `Dockerfile.musl` (Alpine Linux + musl libc); added `docker-matrix` and `docker-musl` targets.
  - **Post-Turn Gate**: Verified C++20 `extern "C"` interop on both `g++` and `clang++` (catching & fixing missing `-x none` and LTO archive bitcode flags) and verified versioned `AR` resolution.

- [x] **9.2** `ci: expand GitHub Actions matrix across GCC 12-14, Clang 17-19, Alpine/musl, C99-C2y, C++20 interop, and sanitizers` — Commits: `06e2178`, `3c3c959`
  - **Implementation**: Structured `.github/workflows/ci.yml` into 5 parallel jobs: `compiler-cstd-matrix` (GCC 12/13/14 + Clang 17/18/19 × C99..C2y + ABI parity + install/pkg-config), `musl-alpine` (Alpine musl × GCC/Clang × C99..C2y), `cpp-header-compat` (g++/clang++ C++20 `extern "C"`), `sanitizers` (ASan/UBSan + TSan on GCC & Clang), and `code-quality`.
  - **Post-Turn Gate**: YAML validated via `yaml.safe_load`, C++20 interop & C99–C2y sweeps verified locally.

- [x] **9.3** `docs: document CI and Docker multi-compiler/standard matrix` — Commit: `_final_`
  - **Implementation**: Updated `README.md`, `ARCHITECTURE.md`, `CHANGELOG.md`, and `ROADMAP.md`.

---

### Phase 10 — Layered Compatibility Gap Closure (Compilers × C99–C2y)

> Audit of Phases 8–9 (first real execution of `make docker-matrix`) found the layering was incomplete:
> - **G1** `RBIPC_CSTD_C23` keyed on `__STDC_VERSION__ >= 202000L`, which GCC 9–12 and Clang ≤ 17 also define for `-std=c2x` without C23 keywords (`nullptr`, `alignas`, `enum : T`, `{}`): **GCC 12 / Clang 17 default builds fail** (`expected identifier before ':'`, `-Wfixed-enum-extension`).
> - **G2** Public `rbipc.h` leaks standard-name polyfills (`nullptr`, `alignas`, `alignof`, `static_assert`, `atomic_*` typedefs/macros) into consumers: a `-std=gnu99` consumer including `<stdatomic.h>` fails (`conflicting types for 'atomic_bool'`).
> - **G3** `RBIPC_CSTD_C2Y` is defined but never used (no C2y layer at all); C23 `unreachable()` not layered.
> - **G4** `Makefile` hardcodes `-flto=auto` (GCC ≥ 10 only) and docs claim an untested GCC ≥ 4.7 / Clang ≥ 3.1 floor.
> - **G5** Matrix never covered pre-C23 `-std=c2x` compilers (GCC 9–11, Clang 14–16), bleeding-edge C2y compilers (GCC 15+/Clang 21+), nor C++11–C++2c header consumers.

- [x] **10.1** `fix(include,platform): feature-based C23 detection and namespace-clean public header via rbipc_cstd.h` — Commit: `ed442e0`
  - **Implementation**: Made `include/rbipc.h` strictly `RBIPC_*`-prefixed (no `nullptr`, `alignas`, `alignof`, `static_assert`, `atomic_*`, `<stdatomic.h>`, or `<assert.h>` in public C header), switched `RBIPC_CSTD_C23` to feature-based detection (fixing GCC 12 and Clang 17 provisional `-std=c2x`), added `RBIPC_HAS_C_ATTRIBUTE`, C++23 `<stdatomic.h>` layering, and internal `src/platform/rbipc_cstd.h` (gating `nullptr` on Clang's `__is_identifier(nullptr)`), plus added `<errno.h>` to `benchmarks/bench_common.h`.
- [x] **10.2** `fix(include): remove unstable __GCC_DESTRUCTIVE_SIZE from RBIPC_CACHE_LINE ABI layout` — Commit: `3a57e85`
  - **Implementation**: Removed compiler-tuning-dependent `__GCC_DESTRUCTIVE_SIZE` from `RBIPC_CACHE_LINE` to eliminate `-Winterference-size` diagnostics and cross-compiler/cross-process shared-memory ABI layout drift; enforced compile-time power-of-two `>= 32` validation via `RBIPC_STATIC_ASSERT`.
- [x] **10.3** `feat(platform,tests,benchmarks): add C2y countof, C23 unreachable, and replace deprecated octal literals` — Commit: `594bd2b`
  - **Implementation**: Added layered `RBIPC_COUNTOF` (C2y `<stdcountof.h>` `countof` -> `sizeof(a)/sizeof((a)[0])`) across 18 sites, layered `RBIPC_UNREACHABLE()` (C23 `unreachable()` -> `__builtin_unreachable()`), and replaced all unprefixed octal mode literals (`0660`, `0664`, `0755`, `0777`, `0077`, `07777U`) with POSIX `<sys/stat.h>` symbolic masks for C2y N3353 compliance.
- [x] **10.4** `build(make,docker): probe LTO capability per compiler and map musl/fedora Dockerfiles` — Commit: `d9bc283`
  - **Implementation**: Single-evaluated (`:=`) compiler LTO probing (`-flto=auto` -> `-flto` -> empty) and `CSTD` probing in `Makefile`; mapped `librbipc-musl` and `librbipc-fedora` in `scripts/docker_build.sh`.
- [x] **10.5** `ci,docker: add Fedora C2y job, C++11-C++23/gnu99 interop, pin ubuntu-24.04 clang-format-19, and fix container/musl edge cases` — Commits: `dcef7db`, `d03e15b`, `6947fb9`, `2f6b854`, `712dd35`, `7bd9947`
  - **Implementation**: Added `Dockerfile.fedora` + `docker-fedora` + CI `fedora-c2y` job (GCC 16 C99–C2y, Clang 23 C11–C2y); pinned CI to `ubuntu-24.04` with `clang-format-19`/`clang-tidy-19`; expanded `cpp-header-compat` & `docker-cpp-compat` with `-std=gnu99` `<stdatomic.h>` namespace cleanliness + C++11–C++23 sweep; fixed root-container `test_unit_cxl.c`, seccomp-blocked `test_unit_mpk_mseal.c`, and musl/Clang `rbipc_cmsg_nxthdr()` in `src/ipc/rbipc_ipc.c`.
- [x] **10.6** `docs: synchronize ARCHITECTURE, README, CHANGELOG, Doxyfile, and ROADMAP` — Commit: `35e797e`
  - **Post-Turn Gate**: Full verification matrix — Host GCC (`c99`/`c23`) 37/37, Host Clang (`c2y`) 37/37, ASan/UBSan 37/37, TSan 37/37, `clang-tidy` 0 errors, repo-wide `clang-format` 0 violations, `inspect_codebase.py` 99/99 (0 leaks), Ubuntu 24.04 Docker 6-compiler matrix (`gcc-12/13/14`, `clang-17/18/19`, 222/222 PASS), Fedora 45 (`gcc 16` C99–C2y 185/185 PASS, `clang 23` C23/C2y 74/74 PASS), Alpine/musl (`gcc` C99–C2y 185/185 PASS, `clang` C99–C23 148/148 PASS), `docker-cpp-compat` (`gnu99` + C++11–C++23 PASS), and `bench_librbipc_isolated` (`Batch-32 [TRUSTED][PACKED][SOA]`: **108.45 Mops/s / 9.22 ns/op** in C23, **110.75 Mops/s / 9.03 ns/op** in C99).

---

### Phase 11 — Threading Evaluation, NAPI Reactor Amortization, Layered Architecture & RAII Scope Guards

- [x] **11.1** Threading & concurrency comparison on dedicated branches — Branches: `exp/threads-c11` (`cfe412b`), `exp/threads-clone-futex` (`e197df1`)
  - Confirmed `src/` has 0 `pthread_*` calls; empirically found glibc `thrd_create` segfaults (exit 66) under both GCC 16 and Clang 23 TSan; documented full Trade-Off Matrix & ADR-1 in `ARCHITECTURE.md`.
- [x] **11.2** `perf(reactor,io): NAPI-style edge-coalesced eventfd signaling and direct inline spin loops` — Commit: `08376d9`
- [x] **11.3** `refactor(arch,abi,platform): organize codebase into layered cstd, arch, hw, and abi directories` — Commit: `66bdb05`
- [x] **11.4** `feat(platform,memory,audit): add early-exit-safe RAII scope guards and upgrade formatter config to LLVM 23` — Commits: `b711672`, `b5b3a86`
- [x] **11.5** `docs(doxygen): resolve all 19 Doxygen 1.18 warnings across headers and internals` — Commit: `d03a64b`
- [x] **11.6** `docs: record Phase 11 ADRs, workflow updates, and SLURM i9-14900 hardware verification` — Commits: `c9cb88e`, `b08603a`
  - **SLURM Compute-Node Verification (Intel Core i9-14900 24C, Linux 6.17, GCC 11.5.0 `-flto=auto`, real hardware `mseal(2)` + `PKU/OSPKE` + `WAITPKG` + `CLWB`)**:
    - Full test suite PASS in both `-std=c2x` (default) and `-std=c99` (`test_unit_mpk_mseal` real PKU/mseal PASS, `test_unit_sync` `waitpkg=1` PASS, `test_unit_scope` PASS, `test_unit_reactor` NAPI coalescing PASS).
    - `bench_librbipc_isolated` (500k iters):
      - Batch-32 `[TRUSTED][SOA]` 1P-1C: **200.90 Mops/s** (**4.98 ns/op**)
      - Batch-32 `[TRUSTED][PACKED][SOA]` 1P-1C: **191.87 Mops/s** (**5.21 ns/op**, **+40.5%** vs AoS)
      - Batch-32 `[TRUSTED][PACKED]` (AoS) 1P-1C: **136.55 Mops/s** (**7.32 ns/op**)
      - Ptr-8B `[TRUSTED][PACKED]` 1P-1C: **14.20 Mops/s** (70.44 ns/op)
      - Ptr-8B `[TRUSTED][PACKED]` 2P-2C: **9.96 Mops/s** (100.36 ns/op)
      - Batch-32 `[TRUSTED][PACKED]` 2P-2C: **10.36 Mops/s** (96.50 ns/op)
      - Batch-32 `[TRUSTED][PACKED][SOA]` 2P-2C: **8.92 Mops/s** (112.06 ns/op)
      - Batch-32 `[TRUSTED][PACKED][SOA]` 4P-4C: **9.49 Mops/s** (105.41 ns/op)
      - Ptr-8B `[TRUSTED][PACKED]` 4P-4C: **12.50 Mops/s** (79.99 ns/op)
      - Batch-32 `[TRUSTED][PACKED][SOA]` 8P-8C: **1.91 Mops/s** (524.87 ns/op)
    - **QEMU Cross-Arch / ISA Emulation (Docker `librbipc-qemu`, Ubuntu 24.04)**: `make qemu-x86-avx512` (`qemu-x86_64 -cpu max`), `make qemu-arm64` (`aarch64-linux-gnu-gcc` + `qemu-aarch64`, 64 B), and `make qemu-arm64-128b` (`-DRBIPC_CACHE_LINE=128U`, 128 B) — **all 3 targets 100% PASS**.

---

### Phase 12 — Deep Audit Remediation (Security, Concurrency, Correctness, Tooling & Optimizations)

- [x] **12.1** `fix(security,core,io,pubsub,waitfree): harden SHM bounds, attach TOCTOU, cached geometry, and MPK read access` — Commit: `4f39500`
  - **Findings**: `SEC-01` (validate SHM `len <= cached_slot_size` on single/batch/PubSub reads), `SEC-02` (guard `len <= cached_slot_size` in `rbipc_waitfree_help_write`), `SEC-03` (`capacity_mask == capacity - 1`, `fstat` size check, eliminate attach TOCTOU), `SEC-04` (replace hot-path `hdr->slot_size`/`hdr->capacity` reads with `cached_*`), `SEC-05` (`rbipc_mpk_allow_read` for pre-existing sibling threads on isolated rings), `SEC-06` (reject `"/."` and `"/.."` in `rbipc_is_valid_shm_name`).
- [x] **12.2** `fix(concurrency,waitfree,reactor,slot,pubsub,batch): close recursion, lost-wakeup, ABA, and weak-ordering races` — Commit: `7bbed6e`
  - **Findings**: `CONC-01` (`rbipc_commit_write_nohelp` + `RBIPC_THREAD_LOCAL` reentrancy guard), `CONC-02` (`seq_cst` Store-Load fence in `rbipc_reactor_signal`), `CONC-03` (two-word ABA revert/re-check in `rbipc_slot_poison` and `rbipc_slot_recover_*`), `CONC-04` (shutdown FAA drain poisoning), `CONC-05` (ARM64 seqlock store-store fence in `rbipc_pubsub_mark_in_progress`), `CONC-06` (release ordering on `soa[idx]` in Tier 1 packed+SoA batch commit).
- [x] **12.3** `fix(core,batch,io,cxl,waitfree): resolve packed alignment, lease recovery, trusted abort, CXL flags, and endianness bugs` — Commit: `583559b`
  - **Findings**: `BUG-01` (packed `iovecs[i].max_len` clamp to `RBIPC_PACKED_MAX_LEN`), `BUG-02` (untrusted packed batch PID/lease stamping & CAS release), `BUG-03` (untrusted packed poisoned slot `mark_acquired`), `BUG-04` (trusted unpacked `rbipc_abort_write` `UINT32_MAX` poison sentinel), `BUG-05` (reject `HUGETLB`/`SHM_ANON`/`SHM_NAMED` in `rbipc_create_cxl`), `BUG-06` (unknown `help->op` & `owner_pid` in wait-free), `INC-01`–`INC-03`, `INC-05`–`INC-07`.
- [x] **12.4** `build(docs,ci): fix Doxygen 1.18 qindex links in postprocess_docs.py and add test-abi-geometry to CI` — Commit: `a4d8a87`
  - **Findings**: `BUG-07` (`make docs` 0 warnings, 214 HTML pages verified, 0 broken links under Doxygen 1.18.0), `INC-09` (`make test-abi-geometry` in `.github/workflows/ci.yml`).
- [x] **12.5** `perf(simd,batch,waitfree,sync): vectorized SoA loads, ARM64 fence gating, FAA batching, wCQ fast-path skip, and kHz TSC precision` — Commits: `163d130`, `81a74ee`
  - **Findings**: `OPT-01` (`_mm256_loadu_si256` / `_mm512_loadu_si512` under `!RBIPC_TSAN_ENABLED`, verified via `objdump -d lib/librbipc.so`: 10 instructions → 1 `vpcmpeqq`/1 `vmovdqu`), `OPT-02` (conditional `atomic_thread_fence(memory_order_acquire)` when `avail > 0`), `OPT-04` (bounded FAA fast path for unbounded `rbipc_reserve_write_batch_timeout`), `OPT-05` (`help_slots[0].reserved0` active-help counter for 1-load wCQ fast-path skip), `OPT-06` (`rbipc_tsc_freq_khz()` precision).
- [x] **12.6** `docs: record Phase 12 verification (local, QEMU, SLURM i9-14900) and update CHANGELOG/ROADMAP` — Commit: `9a388b4`
  - **Local Verification Matrix (GCC 16.2.1 `-std=c2y` & `-std=c99`, Clang 23.1.5 `-std=c2y`)**:
    - `make format-check` (LLVM 23): **0 violations**; `make clang-tidy` (LLVM 23): **0 errors** across 22 TUs; `python3 scripts/inspect_codebase.py`: **99/99 symbols, 0 internal leaks**; `make docs` (Doxygen 1.18.0 + `postprocess_docs.py`): **0 warnings, 214 HTML pages, 0 broken links**.
    - `make CC=gcc test-abi-geometry` & `make CC=clang test-abi-geometry` (64 B & 128 B): **PASS**; `make CC=clang clean all test`: **PASS**; `make CC=gcc CSTD=-std=c99 clean all test`: **PASS**; `make CC=gcc asan` (ASan/UBSan): **PASS**; `make CC=gcc tsan` (TSan): **PASS**.
  - **QEMU Cross-Arch / ISA Emulation (Docker `librbipc-qemu`, Ubuntu 24.04)**: `make qemu-x86-avx512`, `make qemu-arm64` (64 B), and `make qemu-arm64-128b` (128 B) — **all 3 targets 100% PASS**.
  - **SLURM Compute-Node Hardware Verification & Benchmarks (Intel Core i9-14900 24C/32T, Linux `6.1.184-1.el9.elrepo.x86_64`, GCC 11.5.0 `-O3 -march=native -flto=auto`, real `WAITPKG` `waitpkg=1` + `PKU/OSPKE` + `CLWB`, 500k iters, 2048-slot ring, `RBIPC_WAIT_ADAPTIVE`, `bin/bench_librbipc_isolated`, RAM-staged in `/tmp`, `$HOME` quota `+0` blocks / `+0` files)**:
    - Full test suite: **100% PASS**.
    - Batch-32 `[TRUSTED][PACKED][SOA]` 1P-1C (64 B payload): **173.90 Mops/s**
    - Batch-32 `[TRUSTED][SOA]` 1P-1C (64 B payload): **158.07 Mops/s**
    - Batch-32 `[TRUSTED][PACKED]` (AoS) 1P-1C (64 B payload): **134.53 Mops/s**
    - Batch-32 `[TRUSTED][PACKED][SOA]` 2P-2C: **9.29 Mops/s** (vs. Phase 11 `8.92 Mops/s`, **+4.1%**)
    - Batch-32 `[TRUSTED][PACKED]` (AoS) 2P-2C: **10.06 Mops/s**
    - Batch-32 `[TRUSTED][PACKED][SOA]` 4P-4C: **10.52 Mops/s** (vs. Phase 11 `9.49 Mops/s`, **+10.9%**)
    - Batch-32 `[TRUSTED][PACKED]` (AoS) 4P-4C: **11.21 Mops/s**
    - Batch-32 `[TRUSTED][PACKED][SOA]` 8P-8C: **1.34 Mops/s**
    - Ptr-8B `[TRUSTED][PACKED]` 4P-4C: **12.13 Mops/s**

---

### Phase 13 — SLURM Hardware & Benchmark Harness Performance Remediation

- [x] **13.1** `perf(core,io,batch): move FastForward shadow bounds to thread-local cache to eliminate shared-handle false sharing` — Commit: `fee1e86`
  - **Implementation**: Added process-unique monotonic `handle_id` in `struct rbipc_ring` (`src/core/rbipc_internal.h`, `src/core/rbipc_ring.c`) and a 4-slot ABA-free `RBIPC_THREAD_LOCAL` shadow cache `rbipc_io_tls_shadow()` in `src/io/rbipc_io.h`, wired into `src/io/rbipc_io.c` and `src/io/rbipc_batch.c`.
- [x] **13.2** `perf(hw,sync,io,batch): warm up spin calibration (floor 32, target 1000 ns) and tune ADAPTIVE UMWAIT window to 2 us` — Commit: `1492e9c`
  - **Implementation**: Added a 64-`PAUSE` warmup before the 256-iteration `rbipc_detect_spin_count()` probe (`src/platform/hw/rbipc_hardware.c`) targeting `1,000 ns` clamped to `[32, 256]` (preventing `powersave`-governor under-calibration to 16); introduced `RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS = 2000ULL` (`2 us` for `ADAPTIVE` `C0.1`, preserving `5000ULL` for `HW_MONITOR` `C0.2`) across `src/sync/rbipc_sync.h`, `src/sync/rbipc_sync.c`, `src/io/rbipc_io.c`, `src/io/rbipc_batch.c`, and `src/ipc/rbipc_pubsub.c`.
- [x] **13.3** `fix(bench): implement true Batch-32 MPMC, per-thread handles, warmup, and --pin affinity in bench_librbipc_isolated` — Commit: `834c184`
  - **Implementation**: Unified `producer_fn`/`consumer_fn` in `benchmarks/bench_librbipc_isolated.c` so `--batch --mpmc N N` executes true Batch-32 (`rbipc_reserve_write_batch` / `rbipc_read_acquire_batch`) instead of falling back to single-slot `batch=1`; added per-thread attached handles (`rbipc_attach_ex`), `--pin` (1-to-1 affinity onto CPUs from `sched_getaffinity`), `--hw-monitor`, and automatic `--warmup` (`10,000` ops when `iters >= 100,000`).
- [x] **13.4** `docs: record Phase 13 verification (local, QEMU, SLURM i9-14900) and update ROADMAP/CHANGELOG` — Commit: `35d14c2`
  - **Local Verification Matrix (GCC 16.2.1 `-std=c2y` & `-std=c99`, Clang 23.1.5 `-std=c2y`)**:
    - `make format-check` (LLVM 23): **0 violations**; `make clang-tidy` (LLVM 23): **0 errors** across 22 TUs; `python3 scripts/inspect_codebase.py`: **99/99 symbols, 0 internal leaks**; `make docs` (Doxygen 1.18.0 + `postprocess_docs.py`): **0 warnings, 215 HTML pages verified, 0 broken links**.
    - `make CC=gcc test-abi-geometry` (64 B & 128 B): **PASS**; `make CC=clang clean all test`: **PASS**; `make CC=gcc CSTD=-std=c99 clean all test`: **PASS**; `make CC=gcc asan` (ASan/UBSan): **PASS**; `make CC=gcc tsan` (TSan): **PASS**.
  - **QEMU Cross-Arch / ISA Emulation (Docker `librbipc-qemu`, Ubuntu 24.04)**: `make qemu-x86-avx512`, `make qemu-arm64` (64 B), and `make qemu-arm64-128b` (128 B) — **all 3 targets 100% PASS**.
  - **SLURM Compute-Node Hardware Verification & Benchmarks (Intel Core i9-14900 24C/32T, Linux `6.1.184-1.el9.elrepo.x86_64`, `powersave` governor, `Cpus_allowed_list: 0,2,4,6,8,10,12,14` [8 non-SMT P-cores], GCC 11.5.0 `-O3 -march=native -mtune=alderlake -flto=auto`, real `WAITPKG` `waitpkg=1` + `PKU/OSPKE` + `CLWB`, 5,000,000 iters, `--pin`, 10k auto-warmup, 2048-slot ring, `RBIPC_WAIT_ADAPTIVE`, `bin/bench_librbipc_isolated`, RAM-staged in `/tmp`, `$HOME` quota `+0` blocks / `+0` files)**:
    - Full test suite: **100% PASS**.
    - Batch-32 `[TRUSTED][PACKED][SOA]` 2P-2C (64 B payload): **167.97 Mops/s** (**5.95 ns/op**)
    - Batch-32 `[TRUSTED][PACKED][SOA]` 4P-4C (64 B payload): **162.84 Mops/s** (**6.14 ns/op**, vs. Phase 11 `9.49` / Phase 12 `10.52 Mops/s`, **+78% over AoS `91.30 Mops/s`**)
    - Batch-32 `[TRUSTED][SOA]` 4P-4C (64 B payload): **134.14 Mops/s**
    - Batch-32 `[TRUSTED][SOA]` 1P-1C (64 B payload): **160.21 Mops/s**
    - Batch-32 `[TRUSTED][PACKED][SOA]` 1P-1C (64 B payload): **160.04 Mops/s**
    - Batch-32 `[TRUSTED][PACKED]` (AoS) 1P-1C (64 B payload): **136.51 Mops/s**
    - Ptr-8B `[TRUSTED][PACKED]` 1P-1C (8 B payload): **15.25 Mops/s**
    - Ptr-8B `[TRUSTED][PACKED]` 4P-4C (8 B payload): **10.91 Mops/s**

---

### Phase 14 — Post-Phase-13 Parity, Probe Centralization & Documentation Sync

- [x] **14.1** `fix(batch): add WAIT_FREE cooperative helping and Tier 1 WAITPKG/WFET wait to FAA batch fast path` — Commit: `6674637`
- [x] **14.2** `refactor(core,platform,test): remove dead ring shadow fields, centralize WAITPKG/WFxT probe caches, and test TLS shadow cache` — Commit: `c7ffd8d`
- [x] **14.3** `docs: synchronize ARCHITECTURE, README, BENCHMARKS, PROFILING_ANALYSIS, TODO, CHANGELOG, and ROADMAP with Phases 12-14` — Commit: `3af452a`
  - **Local Verification Matrix (GCC 16.2.1 `-std=c2y` & `-std=c99`, Clang 23.1.5 `-std=c2y`)**:
    - `make format-check` (LLVM 23): **0 violations**; `make clang-tidy` (LLVM 23): **0 errors** across 22 TUs; `python3 scripts/inspect_codebase.py`: **99/99 symbols, 0 internal leaks**; `make docs` (Doxygen 1.18.0 + `postprocess_docs.py`): **0 warnings, 215 HTML pages verified, 0 broken links**.
    - `make CC=gcc test-abi-geometry` (64 B & 128 B): **PASS**; `make CC=clang clean all test`: **PASS**; `make CC=gcc CSTD=-std=c99 clean all test`: **PASS**; `make CC=gcc asan` (ASan/UBSan): **PASS**; `make CC=gcc tsan` (TSan): **PASS**.

---

### Phase 15 — Comprehensive Test Suite Overhaul (ThrowTheSwitch Unity v2.6.1 & Exhaustive Coverage)

- [x] **15.1** Baseline coverage audit (`74.04%`, 3,266/4,411 lines) & official ThrowTheSwitch Unity v2.6.1 dev-only vendoring (`tests/vendor/unity/`, archived into `build/vendor/libunity.a`, thin `rbipc_test.h` helper layer with `TEST_ASSERT_RC` / `rbipc_strerror()`) — Commits: `f01c42f`, `340533f`, `71994bd`
- [x] **15.2** Exhaustive Unity unit suite for Core, Lifecycle, Validation, Slot ABA, Wait-Free saturation/reclamation, and Telemetry (`tests/core/test_unit_core_exhaustive.c`) + direct fix for `rbipc_attach_ex()` `role_flags` validation — Commits: `16ec7c9`, `a966fcb`
- [x] **15.3** Exhaustive Unity unit suite for Single-Slot I/O, Batch, Abort, Packed 4096 guard, Reactor, DMA, and `io_uring` (`tests/io/test_unit_io_exhaustive.c`) — Commit: `a953d05`
- [x] **15.4** Exhaustive Unity unit suite for Stream, CXL, VMem, MPK, and forked `RBIPC_SIMULATE_*` hardware overrides (`tests/memory/test_unit_memory_exhaustive.c`) — Commit: `070e5ea`
- [x] **15.5** Exhaustive Unity unit suite for `rbipc_strerror()`, `SCM_RIGHTS` + peer auth, PubSub across all modes, and Audit/Leases (`tests/sync/test_unit_sync_ipc_audit_exhaustive.c`) + direct fix for `rbipc_ipc_recv_fds()` `max_count <= RBIPC_IPC_MAX_FDS` — Commits: `397e51b`, `a966fcb`
- [x] **15.6** Cross-subsystem Integration & E2E failure-path suite (`tests/integration/test_e2e_comprehensive_matrix.c`: `fork` + `SCM_RIGHTS` + `epoll` + Batch-16 + shutdown, multi-process crash recovery across AoS/Packed/SoA, 2P-2C MPMC across all modes & wait policies) + TSan release/acquire happens-before fix (`7d65d57`) + retroactive No-Workarounds rule in `AGENTS.md`/`SKILL.md` (`7112ec6`) + C99/128B/LTO fixes (`4f8f502`, `c8976a2`, `4ac56bd`) — Commit: `c6356ed`
  - **Verification Matrix**:
    - `make coverage` (multi-TU `gcov -b -l` merged): **74.04% → 80.07%** (`3,687/4,605` lines on single AVX2 host; `rbipc_reactor.h` 100%, `rbipc_io.h` 100%, `rbipc_error.c` 98.46%, `rbipc_reactor.c` 94.87%, `rbipc_audit.c` 90.85%, `rbipc_ring.c` 89.54%, `rbipc_io.c` 88.17%, `rbipc_uring.c` 87.88%, `rbipc_slot.c` 86.75%, `rbipc_batch.c` 83.93%, `rbipc_ipc.c` 82.01%, `rbipc_sync.c` 81.25%; residual hardware/OS ceiling documented in `ARCHITECTURE.md` §7.13).
    - `make format-check` (LLVM 23): **0 violations**; `make clang-tidy` (LLVM 23): **0 errors** across 22 TUs; `python3 scripts/inspect_codebase.py`: **99/99 symbols, 0 internal leaks**; `make docs`: **0 warnings, 215 HTML pages, 0 broken links**.
    - GCC 16 (`-std=c2y` & `-std=c99`), Clang 23 (`-std=c2y`), ASan/UBSan, TSan (0 data races): **44/44 test binaries PASS**.
    - QEMU Cross-Arch (`librbipc-qemu`): `make qemu-x86-avx512`, `make qemu-arm64` (64 B), `make qemu-arm64-128b` (128 B): **all 3 targets 100% PASS**.

---

### Phase 16 — MAJOR Release `v3.0.0` (SHM ABI v3, SCQ `Cache_Remap`, & Linux UINTR)

- [x] **16.1** `feat(abi): upgrade wire protocol to ABI v3 (12-line header with dedicated eventfd_signaled, active_help_requests, and UINTR fields)` — Commit: `48c4c92`
- [x] **16.2** `feat(core,io,batch,pubsub,audit): implement SCQ Cache_Remap index permutation (RBIPC_FLAG_CACHE_REMAP)` + bit-rotation fix (`fix(core): rotate ticket low bits into cache-line index for SCQ Cache_Remap`) — Commits: `1c8a369`, `9fa3036`
- [x] **16.3** `feat(sync,uintr): implement Linux UINTR syscall probing, sender/receiver lifecycle, and SHM waiter-mask coordination` — Commit: `ea09682`
- [x] **16.4** `test,tools,bench: add ABI v3 Unity test suite, rbipc_stat v3 mode output, and --remap benchmark flag` — Commit: `f08f53e`
- [x] **16.5** `chore(release): bump version to 3.0.0 (ABI v3 / SONAME librbipc.so.3) and synchronize documentation`
  - **Verification Matrix (`v3.0.0`, ABI v3, SONAME `librbipc.so.3`, `LIBRBIPC_3.0`)**:
    - `make version`: `3.0.0`; `make format-check` (LLVM 23): **0 violations**; `make clang-tidy` (LLVM 23): **0 errors** across 22 TUs; `python3 scripts/inspect_codebase.py`: **100/100 symbols exported, 0 internal leaks**; `make docs` (Doxygen 1.18.0 + `postprocess_docs.py`): **0 warnings**.
    - `make CC=gcc test-abi-geometry` (`64 B` & `128 B`): **PASS**; `make CC=gcc clean all test` (C2y), `make CC=clang clean all test` (C2y), `make CC=gcc CSTD=-std=c99 clean all test` (C99), `make CC=gcc asan` (ASan/UBSan), `make CC=gcc tsan` (TSan, 0 races): **45/45 test binaries PASS**.
    - `make CC=gcc coverage`: **79.77%** (`3,769/4,725` lines; `rbipc_abi_v3.h` 100%, `rbipc_io.h` 100%, `rbipc_reactor.h` 100%, `rbipc_slot.h` 100%, `rbipc_internal.h` 91.18%, `rbipc_audit.c` 90.74%, `rbipc_ring.c` 89.94%).
    - `make install` / `pkg-config --validate librbipc` (`3.0.0`, `librbipc.so -> librbipc.so.3 -> librbipc.so.3.0.0`) / `make uninstall` / `make dist`: **PASS**.
    - QEMU Cross-Arch (`librbipc-qemu`): `make qemu-x86-avx512`, `make qemu-arm64` (64 B), `make qemu-arm64-128b` (128 B): **all 3 targets 100% PASS**.
- [x] **16.6** Deep post-`v3.0.0` audit, security hardening & empirical `Cache_Remap` optimizations — Commits: `bf9c742`, `57f0134`, `85d4565`
  - **Bug & Security Fixes**: Fixed `rbipc_get_slot_stats()` on `TRUSTED | CACHE_REMAP` unpacked rings (`BUG-01`); validated `hdr->flags` & `PACKED` slot-size bounds in `rbipc_header_is_valid()` (`SEC-01`); guarded `rbipc_hdr_slot_idx()` against corrupted SHM `capacity == 0`/non-Po2 UB (`SEC-02`); fixed wait-free dead-peer `active_help_requests` leak/underflow & added CXL Line 11 flushes (`BUG-03`, `BUG-05`); allowed 0-based UINTR `uipi_index == 0`, added `stui`/`clui`/`testui`/`uintr_wait` wrappers, and made `uintr_peer_count` popcount-derived (`BUG-02`, `BUG-04`).
  - **Empirical `Cache_Remap` Optimizations (`85d4565`, Intel Core i5-6300U, GCC 16.2.1 `-O3 -march=native -flto=auto`, 2,048-slot ring, `--pin`, `RBIPC_WAIT_ADAPTIVE`)**: Precomputed `remap_line_mask`/`remap_shift_lo`, kept `data_map` linear for prefetch/TLB/`VMem` continuity, and added 4-slot-ahead prefetch in remapped batch scans — lifting `Ptr-8B` 1P-1C `SOA+REMAP` from `19.56 → 22.92 Mops/s` (**+51.9%** over `SOA` `15.09 Mops/s`), `Ptr-8B` 2P-2C from `8.84 → 9.73 Mops/s` (**+8.1%** over `SOA` `9.00 Mops/s`), `Batch-32` 1P-1C from `36.88 → 46.99 Mops/s` (**+27.4%**), and `Batch-32` 2P-2C from `30.19 → 44.89 Mops/s` (**+48.7%**).

---

### Phase 17 — Post-`v3.0.0` CI Recovery & Toolchain Portability

> Resumed with CI run `50029323908` (head `49feb34`) failing 8/13 jobs, all in the ISO C standards sweep legs. Post-`v3.0.0` maintenance commits landed between Phase 16 and this phase (recorded in `CHANGELOG.md` `[Unreleased]`): `cee99c4` (streak-gated empty-ring hysteresis + boundary ticket isolation), `a50d7ae` (ergonomic iovec/rovec batch commit/abort/release, `rbipc_get_capacity`, `rbipc_write_dma_nonblock`), `fb89873` (docs), and `49feb34` (parallelized pre-push hook, SSH idle SIGPIPE).

- [x] **17.1** `fix(tests,batch): use RBIPC_ATOMIC and rbipc_cstd.h atomics in test_io_batch for C99 portability` — Commit: `2e1d4e1`
  - **Root Cause**: `a50d7ae` added `tests/io/test_io_batch.c` code that included `<stdatomic.h>` *after* `src/platform/cstd/rbipc_cstd.h` and used the C11 `_Atomic` qualifier directly. Under `-std=c99` the `rbipc_cstd.h` polyfill layer already defines `memory_order` / `atomic_*`, so `<stdatomic.h>` redeclared them, the polyfill `atomic_thread_fence` macro expanded the `<stdatomic.h>` declaration into garbage (`rbipc_cstd.h:125`), and `-Wpedantic -Werror` rejected `_Atomic`. CI had never run on `a50d7ae`–`49feb34` (pushed together; run `50029323908` was their first CI exercise).
  - **Implementation**: Removed the `<stdatomic.h>` include and replaced all bare `_Atomic` usages with the layered `RBIPC_ATOMIC(T)` specifier (`RBIPC_ATOMIC(uint64_t)` / `RBIPC_ATOMIC(uint32_t)`), matching the rest of the code base.
  - **Verification**: GCC matrix (`c99`/`c11`/`c17`/`c23`/`c2y`) `make CC=gcc test-cstd-matrix`: **PASS**; `make format-check`: **0 violations**. The Clang `c99` sweep then surfaced a second, independent C99 portability gap (glibc 2.44 `_Generic` string macros) — fixed in 17.2.
- [x] **17.2** `fix(tests,benchmarks): replace glibc 2.44 _Generic strstr/strchr with portable C99 helpers` — Commit: `8aaaf53`
  - **Root Cause**: glibc >= 2.44 expands `strstr(3)` / `strchr(3)` / `memchr(3)` / `strrchr(3)` into C23 `_Generic` const-detection macros (`__glibc_const_generic`) whenever `_GNU_SOURCE` is defined — even under `-std=c99` (`_GNU_SOURCE` forces `__GLIBC_USE(ISOC23)`). Clang rejects the `_Generic` expansion at the user-code call site with `-Wc11-extensions` under `-Werror`; GCC tolerates the system-header expansion, masking the issue on GCC. CI's Ubuntu 24.04 (glibc 2.39) predates the macros, so only glibc >= 2.44 hosts (local CachyOS glibc 2.44, and future CI images) are affected.
  - **Implementation**: Added `rbipc_test_contains()` to `tests/framework/rbipc_test.h` and `bench_str_contains()` / `bench_str_find_char()` to `benchmarks/bench_common.h`; migrated all 12 `strstr` / `strchr` call sites (`tests/audit/test_unit_error.c`, `tests/memory/test_unit_shm.c`, `benchmarks/bench_common.h`, `benchmarks/architecture/arch_hugepages.c`) to the portable ISO C99 helpers. No workarounds (no `-Wno-*` suppression, no `#pragma`): the tests/benchmarks no longer depend on the platform's `strstr`/`strchr` macro implementation at all.
  - **Verification Matrix (CachyOS, glibc 2.44, GCC 16.2.1, Clang 23.1.5, 4-core i5-6300U)**:
    - `make CC=clang test-cstd-matrix` (`c99`/`c11`/`c17`/`c23`/`c2y`): **PASS** (46/46 test binaries per standard).
    - `make CC=gcc CSTD=-std=c99 clean all test`: **PASS**; `make CC=gcc asan` (ASan+LSan+UBSan exhaustive): **PASS** (46/46); `make CC=gcc tsan` (TSan+UBSan exhaustive): **PASS** (46/46, 0 TSan warnings).
    - `make format-check` (LLVM 23): **0 violations**; `python3 scripts/inspect_codebase.py`: **105/105 symbols, 0 internal leaks**. `clang-tidy`: N/A (no `src/` changes; matches the pre-push hook's changed-file policy).
    - Targeted reproduction: `clang -std=c99 -Wall -Wextra -Wpedantic -Werror -O3 -D_GNU_SOURCE` on a minimal `strstr` TU reproduces `-Wc11-extensions` (fails without the fix, compiles clean with it).

---

### Phase 18 — 2026-12-17 Deep Audit Remediation Queue (interruption-safe resume point)

> Resumed from a three-track audit (incomplete-features, docs-incongruence, security/concurrency) at tree `dfec3ef`, CI run `50062803847` 13/13 green, ABI parity 105/105 (0 leaks), GCC build+test and `format-check` PASS locally. **Run items strictly sequentially (shared working tree); each code item needs the full ladder (`make CC=gcc clean all test`, `make CC=clang clean all test`, `make asan`, `make tsan`, `make clang-tidy`, `make format-check`, `python3 scripts/inspect_codebase.py` 105/105) and ROADMAP/CHANGELOG parity in the same commit.**

- [x] **18.1** `fix(audit,core): index audit and stats paths with validated cached capacity (completes SEC-04)` — **HIGH security** (`289c06c`)
  - Gates (post-iteration, GCC/Clang `c2y`): `make CC=gcc clean all test` **PASS** (incl. new `test_abi_v3_sec04_forged_capacity_indexing` in `tests/core/test_unit_abi_v3.c`); `make CC=clang clean all test` **PASS**; `make asan` **PASS**; `make tsan` **PASS**; `make clang-tidy` **0 errors**; `make format-check` (LLVM 23) **0 violations**; `python3 scripts/inspect_codebase.py` **105/105 symbols, 0 internal leaks**; `make docs` (Doxygen 1.18.0) **0 warnings, 222 HTML pages, 0 broken links**. Heavy benchmarks not run (cold-path security fix; battery-mode laptop — cluster policy per AGENTS.md).
  - Root cause: post-attach re-read of live shared `hdr->capacity` indexes arrays sized by validated `cached_capacity`; Zero-Trust peer can inflate capacity (CRC-forged) → OOB read **and OOB write**.
  - Sites: `src/core/rbipc_ring.c:933,949-953` (`rbipc_get_slot_stats`), `src/audit/rbipc_audit.c:162-180` (`rbipc_audit_recover_range`, `rbipc_hdr_slot_idx` live-cap mask), `src/audit/rbipc_audit.c:315,318-341` (`rbipc_audit_revoke_expired_leases_ex`); reached from `src/io/rbipc_batch.c:711,839,901,1149,1210` and public `rbipc_revoke_expired_leases` (`rbipc_ring.c:1011`).
  - Fix: add capacity-parameterized `rbipc_hdr_slot_idx_cap(hdr, cap, ticket)` in `src/core/rbipc_internal.h` (keep `rbipc_hdr_slot_idx` delegating — create path `rbipc_ring.c:353,377` and `tests/core/test_unit_abi_v3.c:117,392-398` stay valid); thread `cap` through `rbipc_audit_recover_range` + both `_range_ex` (update `src/audit/rbipc_audit.h`) and `rbipc_audit_revoke_expired_leases_ex`; pass `ring->cached_capacity` at all call sites; `rbipc_get_slot_stats` uses `ring->cached_capacity` (also stops publishing attacker-controlled capacity).
  - Tests: forged-larger-capacity regression tests following `tests/core/test_unit_abi_v3.c:392` pattern (check `rbipc_header_is_valid` CRC to forge correctly).
- [x] **18.2** `fix(core): re-check SHM file size after mmap in rbipc_attach_fd_ex (completes SEC-03)` — **MEDIUM** (`c7c7d50`)
  - `src/core/rbipc_ring.c:565-570` fstats only *before* mapping; named POSIX shm cannot be sealed → peer `ftruncate` shrink race → SIGBUS DoS. Add post-map `fstat(fd)` re-check (size >= `layout.total_shm_size`) after the live-header re-validation at `rbipc_ring.c:608-620`; on shrink: unmap both regions, return `RBIPC_ERR_INVAL`. Best-effort narrowing (document residual race); no deterministic unit test required.
  - Implementation: added single-source-of-truth static helper `rbipc_ring_check_shm_size(fd, total_shm_size)` in `src/core/rbipc_ring.c` (pre-map check in `rbipc_ring_probe_and_validate_header()` now delegates to it); invoked post-map in `rbipc_attach_fd_ex()` after the live-header re-validation (unmap both regions + `RBIPC_ERR_INVAL` on shrink) and post-map in `rbipc_ring_init_and_format_fd()` (create path — the creator's own `ftruncate()` in `rbipc_shm_create_ex()` is raceable on unsealed named objects between creation and mapping; `rbipc_ring_abort_create()` cleanup). Residual race documented in-code: truncation after the re-check can still SIGBUS on later page touch; full closure requires sealable backing (`memfd_create` + `F_SEAL_SHRINK`), which named `shm_open` objects do not provide (OS-level limitation, no workaround). Error code `RBIPC_ERR_INVAL` for consistency with the pre-map check (no `RBIPC_ERR_IO` in the enum). Other paths: `rbipc_attach_ex()`/`rbipc_attach_fd()`/`rbipc_ipc.c` SCM_RIGHTS delegate to `rbipc_attach_fd_ex()` (covered); anonymous memfd rings are sealed `F_SEAL_SHRINK|F_SEAL_GROW` after creation (provably unaffected); CXL DAX devices are non-regular files (`S_ISREG` guard → check is a no-op).
  - Tests: deterministic `test_named_shm_shrink_rejection()` in `tests/core/test_unit_lifecycle.c` (shrink named ring to header size via second `shm_open` descriptor, assert attach → `RBIPC_ERR_INVAL`); a deterministic test of the post-map check itself is infeasible (both checks share the same threshold, so any pre-existing shrink is caught pre-map; racing `ftruncate` between probe `fstat` and `mmap` would be flaky).
  - Gates (post-iteration, GCC/Clang `c2y`): `make CC=gcc clean all test` **PASS**; `make CC=clang clean all test` **PASS**; `make asan` **PASS**; `make tsan` **PASS**; `make clang-tidy` **0 errors**; `make format-check` (LLVM 23) **0 violations**; `python3 scripts/inspect_codebase.py` **105/105 symbols, 0 internal leaks**. Heavy benchmarks not run (cold-path attach fix; battery-mode laptop — cluster policy per AGENTS.md).
- [x] **18.3** `fix(pubsub,uintr): restore MPK read window on all poll exits and make uintr_peer_count delta-atomic` — **LOW** (two atomic commits: `fix(pubsub)` + `fix(sync)`)
  - `src/ipc/rbipc_pubsub.c:498-505`: `rbipc_mpk_allow_read` issued when `count == 0`, but poisoned/overflow `break` with `count > 0` exits without `rbipc_mpk_deny_read` — audit ALL `allow_read` sites in the file for missing deny on exits.
  - `src/sync/rbipc_uintr.c:192-216`: popcount store of `next` is a torn non-atomic RMW of `uintr_peer_count` under concurrent set/clear; replace with delta-based `atomic_fetch_add/sub(±1)` keyed on the `(prev & bit)` transition (count stays consistent as all mask transitions go through these two functions).
  - DONE `fix(sync)` (`8246d69`): delta-atomic `uintr_peer_count` (fetch_add on every 0→1 mask transition, fetch_sub on every 1→0 transition; non-zero guard on the decrement preserves the documented SHM-corruption no-wrap immunity, unreachable under the invariant); invariant documented on the field in `include/rbipc.h`; regression test `test_uintr_waiter_count_concurrent_delta()` (8 threads × 20k overlapping set/clear ops, final count == popcount(mask)) in `tests/sync/test_unit_uintr.c`. Gates (post-iteration, GCC/Clang `c2y`): `make CC=gcc clean all test` **PASS**; `make CC=clang clean all test` **PASS**; `make asan` **PASS**; `make tsan` **PASS** (0 warnings); `make clang-tidy` **0 errors**; `make format-check` (LLVM 23) **0 violations**; `python3 scripts/inspect_codebase.py` **105/105 symbols, 0 internal leaks, 0 parity mismatches**; `make docs` **0 warnings**; `gitleaks protect --staged` **no leaks**. Heavy benchmarks not run (cold-path counter fix; battery-mode laptop — cluster policy per AGENTS.md).
  - CLOSED — `fix(pubsub)` NOT APPLIED (verified audit false positive, no code change): no `rbipc_mpk_deny_read` exists anywhere in the codebase; `rbipc_mpk_allow_read` (`src/memory/rbipc_mpk.c:201`) is a deliberate one-way latch that only clears the PKRU AD bit (WD stays set), per its own doc contract ("prevents spurious SEGV_PKUERR faults in pre-existing worker/consumer threads"). Every isolated read API is zero-copy — `rbipc_sub_poll_batch`, `rbipc_sub_peek`, `rbipc_io_finish_read`, and `rbipc_batch_populate_acquired` return pointers into the isolated data region that the caller dereferences **after** the call returns (e.g. `tests/ipc/test_unit_pubsub.c:181-187` reads `polled_bufs[i]` post-return) — so a `deny_read` on any post-allow exit, including the flagged `count > 0` poisoned/oversized `break`, would make the already-returned `out_bufs[0..count-1]` fault with `SEGV_PKUERR` (a new bug, not a fix); there is no post-allow exit where a deny is sound. Under the latch design the flagged exit leaves PKRU state identical to the normal success exit (AD cleared once at `count == 0`, WD still set), so the write-integrity isolation contract holds on every path. Residual follow-up (optional, fold into 18.4): document the read-latch contract in `ARCHITECTURE.md`.
- [x] **18.4** `docs: synchronize stale counts, ARCHITECTURE new-API sections, and ABI v3 labels` — Commit: `655635c`
  - Real state: **105/105 ABI symbols** (`inspect_codebase.py`), **46/46 test binaries** (`Makefile` `TEST_BINS` wildcard). Stale: `AGENTS.md:15` (100/100), `ROADMAP.md` historical entries (fine), `TODO.md:8`, `README.md:240` (39/39), `ARCHITECTURE.md:521-522` (38/38), `CHANGELOG.md:20` (45); `CHANGELOG.md:31` v3.0.0 header says 100/100 while `:10` Unreleased says 105/105 (5 symbols from `a50d7ae` joined the same `LIBRBIPC_3.0` node — annotate, don't rewrite history).
  - `ARCHITECTURE.md` missing the 5 APIs from `a50d7ae` (`rbipc_commit_write_iovecs`, `rbioc_abort_write_batch`→`rbipc_abort_write_batch`, `rbipc_read_release_rovecs`, `rbipc_get_capacity`, `rbipc_write_dma_nonblock`); stale "ABI v2" comment labels: `include/rbipc.h:906,2431`, `src/io/rbipc_simd.h:94`, `src/io/rbipc_simd.c:478`.
  - Implementation: counts corrected (`AGENTS.md`, `TODO.md`, `README.md`, `CHANGELOG.md` `[Unreleased]` 45→46 tests); `v3.0.0` release header annotated with the honest 100/100 → 105/105 expansion (no history rewrite); `ARCHITECTURE.md` ADR-1 38/38 rows annotated with the current 46/46 suite; the 5 `a50d7ae` APIs documented (§1 pillar 4, §5.2 batch bullets incl. `rbipc_get_capacity` introspection, new §5.7 Intel DSA DMA section); new §3.6 documents the MPK one-way read-latch contract (verified against `src/memory/rbipc_mpk.h:86-89` + `rbipc_mpk.c:201-212` + the 4 call sites `rbipc_pubsub.c:428,499`, `rbipc_batch.c:88`, `rbipc_io.c:70`); stale "ABI v2" labels fixed to ABI v3 (`include/rbipc.h:906` — verified via `offsetof` that the compacted lifecycle line is Line 9 of the 12-line/768 B header — and `include/rbipc.h:2448`, `src/io/rbipc_simd.h:94`, `src/io/rbipc_simd.c:478`); historical count records in ROADMAP phase entries left untouched (true when recorded); new 18.7 follow-up item added. 18.3's pubsub false-positive closure was already recorded in its entry — verified, not duplicated.
  - Gates (post-iteration): `make format-check` (LLVM 23) **0 violations**; `make CC=gcc clean all test` **PASS (46/46 test binaries)**; `python3 scripts/inspect_codebase.py` **105/105 symbols, 0 internal leaks**; `make docs` (Doxygen 1.18.0) **0 warnings, 222 HTML pages, 0 broken links**; `gitleaks protect --staged` **no leaks**. Explicitly skipped: `make CC=clang clean all test`, `make asan`/`make tsan`/`make sanitize-all`, `make clang-tidy` — the changeset is comment/doc-only (no semantic code change; sanitizer/static-analysis re-runs add no signal for `.md` edits + comment-only header/`.c` label changes), per the comment-only-docs policy; heavy benchmarks not run (battery-mode laptop — cluster policy per AGENTS.md).
- [x] **18.5** `chore(ci,repo): housekeeping` — Commit: `af0e892` (branch/tarball cleanups are working-tree actions, not commits)
  - Deleted fully-merged local branch `agents/model-inquiry` (proved merged: `git merge-base --is-ancestor agents/model-inquiry main` → merged, `git log --oneline main..agents/model-inquiry` empty → 0 unique commits; no remote counterpart `git ls-remote --heads origin | grep model-inquiry` → none). The branch was checked out in a linked OpenCode worktree (`/home/chrst/repos/librbipc.worktrees/model-inquiry`, clean `git status`), which blocked `-d`; removed the clean worktree first via `tools.opencode.worktree_remove` (no force), then `git branch -d` succeeded (deleted at `77599ba`). `exp/threads-c11` and `exp/threads-clone-futex` untouched (preserved per TODO.md §1).
  - Removed stray `librbipc-1.1.0.tar.gz` from the repo root: untracked (`git ls-files --error-unmatch` fails) and ignored (`.gitignore:32` `librbipc-*.tar.gz`); verified genuine v1.1.0 artifact (`tar -tzf` → `librbipc-1.1.0/` with 1.1.0-era Makefile/README/etc.). Root cause of its presence: the `Makefile` `dist` target builds `librbipc-$(VERSION).tar.gz` into the repo root by design and the wildcard ignore covers local `make dist` output — the file was a leftover from a `make dist` run when `VERSION` was 1.1.0. No other stray `*.tar.gz`/`*.tgz` in the root; dist tooling intentionally unchanged. `rm` applied (not a commit).
  - Bumped `actions/checkout` `@v4` → `@v7` (all 7 occurrences: `ci.yml` ×6, `release.yml` ×1) and `softprops/action-gh-release` `@v2` → `@v3` (only change: Node 20 → Node 24 runtime; inputs unchanged — v3.0.0 release notes verified), clearing the Node 20 deprecation annotations (CI run `50062803847`). Pinned style preserved (`@vN`, not SHA). No `pull_request_target`/`workflow_run` triggers in either workflow, so checkout v6+'s `allow-unsafe-pr-checkout` default change does not affect them; only `with:` input is `fetch-depth: 0` (still valid in v7). No other Node 20 actions found (no upload/download-artifact, no setup-*). YAML validated (`yaml.safe_load` over all `.github/workflows/*.yml`); `gitleaks protect --staged` no leaks.
  - CHANGELOG parity: `CI Action Runtime Refresh` bullet added to `CHANGELOG.md` `[Unreleased]`.
- [x] **18.6** `chore(scripts): SLURM job harness for exp/threads-* ADR-1 threading study` — Commit: `49ef52a` (**harness preparation only — EXECUTION PENDING**)
  - **Execution pending (off-hours-gated, requires the user)**: the cluster run itself has NOT been executed; the multi-core `exp/threads-c11` (`cfe412b`) vs `exp/threads-clone-futex` (`e197df1`) comparison data is still outstanding and must flow into `BENCHMARKS.md` / `ARCHITECTURE.md` ADR-1 with the full benchmark context per `AGENTS.md` (see `scripts/slurm/README.md` §9).
  - Delivered `scripts/slurm/` as one atomic commit: `README.md` (operational runbook: prerequisites, `LIBRBIPC_SLURM_HOST` env-var endpoint with the never-commit/`.gitignore`-cannot-protect check note, off-hours policy, quota protocol, staging/cleanup protocol, matrix mapping, expected outputs, results-flow requirements), `threads_adr1_job.sh` (compute-node side), and `threads_adr1_collect.sh` (frontend side), plus the `make slurm-adr1` target and `CHANGELOG.md` `[Unreleased]` bullet.
  - Job script (`threads_adr1_job.sh`): everything staged under `mktemp -d "${TMPDIR:-/tmp}/librbipc-adr1.XXXXXX"` (never `$HOME`; refuses a `LIBRBIPC_ADR1_RESULTS` under `$HOME`); source from `LIBRBIPC_SRC_BUNDLE` (git bundle) or `LIBRBIPC_SRC_DIR`; detached work trees pinned at `cfe412b` / `e197df1`; `make CC=gcc clean all` + explicit `bin/bench_librbipc_isolated` build (the `all` target does not cover bench binaries on any tree); full context capture (gcc version/target, `uname -a`, ldd/lscpu, `nproc`, page size, cpufreq governors, exact auto-probed `CSTD`/`MARCH`/flags per branch — deliberately NO hostname); matrix `bench_librbipc_isolated` Ptr-8B / Copy-64B / Batch-32 × 1P-1C/2P-2C/4P-4C/8P-8C with `--pin --adaptive` (topos/policies/iters/extra flags env-configurable; over-allocation skipped and logged; per-config JSON snapshots because each run overwrites `isolated_benchmark.json`); `quota -v` before/after; `EXIT/INT/TERM` trap always `rm -rf`s the staging dir + `/dev/shm/rbench_isolated` (logs `CLEANUP_OK`); single results tarball at `LIBRBIPC_ADR1_RESULTS` with `SHA256SUMS` manifest.
  - Collect wrapper (`threads_adr1_collect.sh`): aborts exit 2 when `LIBRBIPC_SLURM_HOST` is unset/empty (endpoint exclusively from that env var — every ssh/scp/srun/sbatch dereferences it; committing its value is forbidden); off-hours reminder (warns Mon–Fri 08:00–18:00); `--mode srun` (default, streaming) / `sbatch` (async, prints job id + follow-up fetch/verification commands) / `direct` (login-node smoke tests only); `--dry-run` prints the plan and executes nothing (no ssh/scp/srun/sbatch/git bundle); quota -v before/after via ssh; fetches the tarball to a frontend temp dir outside the repository; `rm -rf`s the login-node staging dir and verifies `0` leftover `librbipc-adr1*` entries in `${TMPDIR:-/tmp}` (ssh transport failure no longer conflated with a zero count).
  - Gates: `bash -n` both scripts **PASS**; `shellcheck` (0.11.x) **0 findings** (intentional client-side `%q`-quoted remote-command expansion annotated `SC2029`; single-quoted remote check command annotated `SC2016`); `make -n slurm-adr1` **PASS**; unset-guard `LIBRBIPC_SLURM_HOST= ... --dry-run` exits **2** with the guard message; `--dry-run` with a placeholder endpoint prints the full plan and executes **nothing** (exit 0); local end-to-end smoke test of the job script (`LIBRBIPC_SRC_DIR` clone, both branches built, 1P-1C × ptr/copy/batch @ 20k iters, tarball structure verified) **PASS** with `CLEANUP_OK` + `ALL_CONFIGS_OK` and 0 leftover staging entries; security review grep `slurm\.|@[a-z]+\.|ssh ...user@host` over `scripts/slurm/` + `Makefile` **0 matches**; `git grep 'LIBRBIPC_SLURM_HOST='` only matches env reads/guards/`<cluster-login-host>` placeholders; `gitleaks protect --staged` **no leaks**. Heavy benchmarks not run locally (battery-mode laptop — cluster policy per `AGENTS.md`); the real matrix runs on the cluster off-hours only.
- [x] **18.7** `refactor(audit,tests): migrate test-only non-_ex recovery wrappers to _ex and remove them` — Commit: `e130bde`
  - Implementation: deleted the internal-only non-`_ex` wrappers `rbipc_audit_recover_dead_producer()` / `rbipc_audit_recover_dead_consumer()` (definitions in `src/audit/rbipc_audit.c`, declarations + Doxygen in `src/audit/rbipc_audit.h`) — test-only convenience wrappers delegating to the `_ex` forms with a `nullptr` SoA pointer (0 production callers; consistent with the Phase 6.2 dead-code removal policy). Migrated all 6 test call sites (`tests/audit/test_unit_audit.c` × 4, `tests/core/test_unit_telemetry.c` × 2) to `rbipc_audit_recover_dead_producer_ex()` / `rbipc_audit_recover_dead_consumer_ex()` with `nullptr` for `soa_seq` — the tests build standalone `hdr`/`slot` fixtures with no SoA array and no ring handle, so `nullptr` matches the old wrapper semantics exactly. Verified by grep that no `src/`/`tests/`/`tools/`/`benchmarks/`/`scripts/` file references either symbol (only historical flamegraph SVG artifacts, which are datasets, not code).
  - Gates (post-iteration): `make CC=gcc clean all test` **PASS**; `make CC=clang clean all test` **PASS**; `make asan` **PASS**; `make tsan` **PASS**; `make clang-tidy` **0 errors**; `make format-check` (LLVM 23) **0 violations**; `python3 scripts/inspect_codebase.py` **105/105 symbols, 0 internal leaks** (both symbols were internal-only, absent from `scripts/librbipc.sym` — parity unchanged); `gitleaks protect --staged` **no leaks**. Heavy benchmarks not run (cold-path refactor; battery-mode laptop — cluster policy per AGENTS.md).

## Phase 19 — Deterministic, Controlled & Reproducible Benchmark Environment (2026-12-18)

> Trigger: user policy — "benchmarks must always be 100% deterministic, controlled
> and reproducible" and "the full verification ladder always runs on the SLURM
> cluster" (reliability WITH speed; laptop heavy gates only for
> laptop-hardware-specific checks). Implemented via an interface-first parallel
> wave (7 subagents, disjoint file sets) + serial integration barrier.

- [x] **19.1** `feat(benchmarks): warm all CPUs + embed environment fingerprint in every harness` — Commit: `12a4ea4`
  - `bench_prepare_environment()` in `benchmarks/bench_common.h` (Doxygen-complete, C99–C2y/musl-clean): one pinned burner pthread per allowed CPU for `RBIPC_BENCH_WARMUP_MS` (default 500 ms, `0` disables), CLOCK_MONOTONIC deadline, volatile sink; captures governor, freq min-before/max-after/max-limit (MHz), loadavg, battery; prints an aligned `Environment:` banner line. Called by all 7 benchmark `main()`s before any measurement; isolated harness embeds the fingerprint additively into its JSON metadata. Gates: clang-format dry-run 0 violations (all 8 files); `-fsyntax-only` c99/c11/c2x `-Werror` PASS (agents); gitleaks no leaks. Full ladder runs on the cluster per the new §2 policy (see 19.7).
- [x] **19.2** `feat(scripts): benchmark environment controller with strict compliance gates` — Commit: `e6c2bd5`
  - `scripts/bench_env.py` (stdlib-only): `check` (strict hard gates: governor `performance`, battery not discharging, loadavg1 ≤ 25% nproc; soft WARNs: turbo, ≥80% freq ramp; `--no-strict` downgrades), `prepare` (root governor fix-up + warmup + ramp re-verify), `fingerprint` (schema_version 1, importable `collect_fingerprint()`); exit 0/1/2. New `bench-env-check`/`bench-env-prepare` Makefile targets. Observed on the dev laptop (AC, `performance` governor, load 0.49): strict check PASS.
- [x] **19.3** `feat(scripts): repetition runner with median/CV reproducibility gate` — Commit: `eca67cd`
  - `scripts/bench_run.py` (stdlib-only): N repetitions (default 3) of a measured command, per-run metric extraction from the results JSON (dotted key, default `result.throughput_mops`), median/mean/stddev/min/max/CV, exit 1 when CV > `--max-cv` (default 5%) or any run fails, envelope JSON (samples + stats + gate + environment). Note for callers: the isolated harness writes to `benchmarks/results/<profile>/isolated_benchmark.json` — pass that path to `--results-json`.
- [x] **19.4** `chore(scripts): ADR-1 in-job CPU warmup + repetition median protocol` — Commit: `7a169e7`
  - `threads_adr1_job.sh`: in-job warmup (default 2000 ms, one `taskset`-pinned burner per allocated CPU) with `freq_warmup_before_mhz_min`/`freq_warmup_after_mhz_max` recorded into both branches' `build_context.txt`; `LIBRBIPC_ADR1_REPS` (default 3) repetitions per config with per-rep JSON/log capture and median/min/max in `results/<key>/SUMMARY.tsv` (no summary row when any rep fails). `scripts/slurm/README.md` §7.1 documents the determinism protocol + `--exclusive` recommendation. Gates: `bash -n` PASS, `shellcheck` 0 findings.
- [x] **19.5** `feat(scripts): SLURM full-verification-ladder harness (cluster-primary policy)` — Commit: `5abf7eb`
  - `verify_ladder_job.sh` + `verify_ladder_collect.sh` + `make slurm-ladder` + `AGENTS.md` §2 policy. Ladder = gcc/clang builds+tests, ASan, TSan, clang-tidy, format-check, ABI parity, docs — parallel streams on isolated detached work trees (`make -j` throughout; serial `make clean` before parallel goals — `make -j clean all` is a goal-ordering race), per-stream logs + SUMMARY.tsv + SHA256SUMS tarball, SKIPPED-with-reason for unavailable tools (never silently dropped), `sbcast` into node `/tmp` (never `$HOME`), base64-fenced tarball fetch outside the repo, mandatory cleanup with leftover verification on login AND compute nodes even after failures. Gates: `bash -n` + `shellcheck` 0 findings on both scripts; `make -n slurm-ladder` PASS; gitleaks no leaks.
- [x] **19.6** `docs(benchmarks): determinism & reproducibility protocol (§2.3) + dataset compliance` — Commit: `4dbf92f`
  - `BENCHMARKS.md` §2.3 (protocol + tooling + SLURM policy), `benchmarks/results/README.md` §4 dataset-compliance policy, `CHANGELOG.md` `[Unreleased]` bullets for the full change set.
- [x] **19.7** Cluster ladder validation run — Commit: `b846c71` + `d26e83e` + `8f2f12a` + `d2a73d8` (harness fixes surfaced by the runs themselves)
  - The first three runs exposed real defects and were red (correctly — after fixing the verdict bug); the fourth run on `d2a73d8` was **LADDER_PASSED**. Fixes, each atomic:
    - `b846c71`: verdict awk matched column 4 instead of 5 → run 1 printed `LADDER_PASSED` while gcc/asan/tsan had failed (worst failure mode for a gate); abi-parity ran from the staging root instead of the worktree; sanitizer link probe added.
    - `d26e83e`: run 1's silent `test_e2e_comprehensive_matrix` death reproduced **PASS standalone** — root cause: the test phase ran while two other `-j8` build streams hammered the same 8 CPUs. Restructured: builds parallel + niced (19), test phases serialized by `flock` and un-niced (phase 2 on a fully quiet machine); flock-less nodes degrade to sequential (logged).
    - `8f2f12a`: `inspect_codebase.py` `set[str]` return annotations evaluated at def time crashed on the cluster's Python 3.9.25 → `from __future__ import annotations`; tarball now fetched on failure too (diagnosability).
    - `d2a73d8`: analysis work tree never built `lib/librbipc.so` → nm failed on a missing artifact; build it (niced) before the parity sub-gate.
  - **Gate table, HEAD `d2a73d8`** — cluster portion (dijkstra04, SLURM allocation, 8 CPUs, `make -j8` builds, gcc 11.5.0 / glibc 2.34 / Python 3.9.25 / kernel 6.17.0-1032-oem; results tarball decoded and preserved under `/tmp/opencode/ladder4/`):
    | Gate | Result |
    |---|---|
    | gcc build (`clean` + `all`, parallel, niced) | **PASS** rc=0 |
    | gcc test (exclusive, un-niced, quiet machine) | **PASS** rc=0 |
    | abi-parity (`inspect_codebase.py`) | **PASS** — 105/105 symbols, 0 internal leaks |
    | clang build+test | SKIPPED — clang not installed on node |
    | asan / tsan | SKIPPED — sanitizer runtime not linkable on node (probe: `libasan.so.6.0.0`/`libtsan.so.0.0.0` absent) |
    | clang-tidy / format-check / docs | SKIPPED — tools not installed on node |
  - Laptop coverage of the cluster-skipped gates (none hardware-bound; laptop toolchain LLVM 23 / clang c2y, same HEAD `d2a73d8`): `make CC=clang clean all test` **PASS** (full suite incl. `test_e2e_comprehensive_matrix` 3/3); `make asan` **PASS**; `make tsan` **PASS** (0 races); `make clang-tidy` **0 errors**; `make format-check` **0 violations**; `make docs` **0 warnings** (222 HTML pages, 0 broken links).
  - Cleanup protocol verified on every run: `node_leftover_count=0`, `login_leftover_count=0`, quota unchanged (450,896 blocks / 5,417 inodes of 20 GB / 22,000).
  - Context note: the cluster node exposes 8 CPUs per allocation with an uncontrolled hybrid P+E-core slice and `powersave` governor — build/test gates are unaffected, but per §2.3 this is exactly why benchmarks (not tests) belong off this slice or on `--exclusive` with the 19.4 warmup protocol.
- [/] **19.8** ADR-1 re-collection under the protocol — **collection EXECUTED 2026-12-19** (protocol-compliant `--exclusive` run on `dijkstra01`: in-job warmup 2000 ms, 3 reps median/min/max, SHA256SUMS 114/114 verified, cleanup verified both nodes; dataset in the session record `/tmp/opencode/adr1/final/`). **Result recorded** in ARCHITECTURE.md §ADR-1 + BENCHMARKS.md §2.3: 1P-1C Batch-32 `threads-c11` 43.47 vs `clone-futex` 44.63 Mops/s (+2.7%, not a model-selection signal); **cluster constraint discovered** — every allocation is capped at 8 CPUs with fixed affinity `0,2,4,6,8,10,12,14` (8 P-cores; nodes misconfigured `Sockets=24`), so 8P-8C is impossible (4P-4C ceiling); the 2P-2C/4P-4C configurations collapsed to 2.9–4.7 Mops/s identically on both branches (allocation-slice/`--pin` artifact) and are **not published as multi-core data**. **Remaining**: a publishable multi-core ADR-1 table requires an allocation whose affinity set matches the `--pin` topology mapping (cluster-side reconfiguration or a pin-map fallback — decision required from the user). Supersedes the 18.6 "execution pending" note.
- [x] **19.9** Post-wave review triage — review subagent over `12a4ea4..67bf054` found **0 BLOCKERs, 5 MAJORs, 9 MINORs, 2 NITs**; all fixed atomically:
  - `be69677` — `bench_run.py`: default metric key was `throughput_mops` but the repo results JSON nests it under `result.` (MAJOR, contradicted both docs); clean `--reps abc` error; `<3` reps WARN; no stale-JSON attribution on failed runs; distinct cv-undefined message.
  - `afdb047` — `bench_common.h`: `freq_before` re-read failure no longer clobbers the valid earlier sample; `load=unknown` convention when `getloadavg` fails; isolated JSON embeds the full loadavg triple (MINORs/NITs #10/#11/#14/#16).
  - `27210ee` — `bench_env.py`: warmup burn was GIL-serialized (MAJOR — could not drive >1 core); one pinned **process** per allowed CPU now, plus per-CPU ramp-coverage reporting (`N/M CPU(s) ramped`) so the max-freq gate is not self-fulfilling. Verified live: 4/4 CPUs ramped on the workstation.
  - `8aa4242` — `threads_adr1_job.sh`: warmup burners were pinned to `0..CORES-1` and **silently no-op on slice allocations** (MAJOR — every `taskset -c` fails off-mask for a backgrounded burner); burners now pinned to the `/proc/self/status` `Cpus_allowed_list` with per-CPU pin verification and pinned/unpinned counts logged (matches README §7.1 "one burner per allocated CPU").
  - `e59fee8` — ladder scripts: `%q`-quote `LIBRBIPC_LADDER_REF` into the remote command; `/dev/shm/rbench_isolated` deleted only when this job created it (shared-node safety); empty `phase2` array guarded for bash < 4.4 under `set -u`.
  - `faa0454` — docs: fingerprint claim scoped honestly to the isolated harness (other five emitters route via the `bench_run.py` envelope); `scripts/slurm/README.md` §10 ladder runbook added (was referenced by AGENTS.md §2 / 19.5 but absent — MAJOR).
  - Review-verified CLEAN: C burner-thread race-freedom, musl 1.2.5 `pthread_setaffinity_np`/`CPU_SETSIZE` equivalence, all 7 bench mains wiring, ladder verdict/wait/summary logic, endpoint hygiene, gitleaks over the range.
- [x] **19.10** Follow-ups from the triage (fix landed 2026-12-20, commit `73e7df0` `feat(benchmarks)`): (a) the environment fingerprint is now embedded **natively in every harness JSON emitter** — architecture suite (`arch_json.c`), suite (`suite_json.c`), idle strategies (`idle_json.c`), deep-dive features (`deep_json.c`), competitors (`bench_competitors.c`), and CRC32C (`bench_crc32c.c`, sixth emitter beyond the five listed — §2.3 item 4 says *every* dataset) — via the new shared `bench_write_env_json()` helper in `benchmarks/bench_common.h` (top-level `"environment"` object with trailing comma; each exporter emits it where a following member keeps the JSON valid). Each harness main() captures the snapshot it already took for the warmup protocol (`bench_prepare_environment(&state)` instead of `nullptr`) and threads it through the exporter signature change; `bench_librbipc_isolated`'s inline metadata fields are unchanged (no published-dataset format break there). Exporter signatures are benchmark-internal (not public ABI). (b) Unit tests per invariant 5: `tests/framework/test_bench_env.c` (state-read sentinel contract -1/"unknown", JSON field presence + value round-trip, brace balance, `bench_prepare_environment` capture contract; built via the new `-I$(BENCHDIR)` on the Makefile test rule) and `scripts/test_bench_helpers.py` (22 unittest cases: `bench_env.py` `_read_str`/`_read_int` graceful degradation + `_cpu_freq_paths` numeric-vs-lexicographic CPU ordering, `bench_run.py` `parse_argv` defaults/separators/error paths, `extract_metric` dotted-path/bool/non-numeric rejection, `compute_stats` empty/single/multi/zero-mean, envelope JSON round trip) with the new `make test-python` target wired into the CI primary matrix. **End-to-end proof**: `bin/bench_crc32c` and `bin/bench_deep_dive` runs produce JSON that parses with `python3 -m json.tool` and expose the `environment` object (a real trailing-comma defect in the first crc32c placement was caught and fixed by this check); results files restored after the runs. **Post-gates (Home PC WSL2 host)**: gcc + clang `clean all test` PASS (incl. the new test), gcc + clang `sanitize-all` PASS, `make clang-tidy` 0 errors, `make format-check` 0 violations (LLVM 23.1.8), Doxygen 13 pre-existing markdown warnings (identical at HEAD), gitleaks clean, ABI parity 0 internal leaks.
- [x] **19.11** Remediation of the unused-symbol sweep + public diagnostics API promotion — Commits: `b61cf97` (revert) + `fa9eb52` (promotion).
  - The session's "unused-symbol minimization" (removals `6cb127d`, `ce11d14`, `de01bb4` + uncommitted `shm_calc_layout`/`slot_init_table` work) was **fully reverted** after root-cause rejudgment: "unused by internal call sites" was the wrong deletion criterion. Genuinely end-user-useful utilities must be promoted to documented public API, not deleted; internal helpers exercised by the unit suite are the library's testability surface. All symbols restored verbatim; all 14 affected files back to pre-sweep state.
  - `fa9eb52` promoted `rbipc_error_format()` and `rbipc_errno_to_status()` to **documented public API** (`include/rbipc.h` `RBIPC_API` with full Doxygen contracts — errno→status mapping table, thread-safety via `strerror_r`, truncation semantics; README §4 diagnostics row; CHANGELOG). `scripts/librbipc.sym` exports both: **ABI parity 107/107**, 0 internal leaks, 0 header gaps.
  - Gate evidence (full raw output in conversation): gcc `clean all test` PASS, clang `clean all test` PASS, asan PASS, tsan PASS (0 races), clang-tidy 0 errors, format-check 0 violations, docs 0 warnings (225 pages, 0 broken links), gitleaks staged+range clean; **cluster ladder run #5 on `fa9eb52`: LADDER_PASSED** (dijkstra01, `SUMMARY.tsv` + SHA256SUMS-verified tarball preserved at `/tmp/opencode/ladder6/`) — gcc-build PASS, gcc-test PASS, abi-parity PASS; clang/asan/tsan/clang-tidy/format-check/doxygen SKIPPED-with-reason (not installed / sanitizer runtime not linkable), all covered on the laptop same-HEAD; cleanup verified 0 leftovers, quota unchanged.
  - Two dormant-machinery leads discovered during the sweep (to be traced in the per-symbol execution-path analysis): (a) no production path ever *posts* a cooperative-help request — `active_help_requests` has zero production writers; the only poster is the test-exercised `rbipc_waitfree_post_and_wait()`, so the 11 production `rbipc_waitfree_cooperative_help()` call sites can never find work; (b) `RBIPC_SLOT_RESERVING` is never written by any production path (only read by stats/audit).

---

## Phase 20 — Per-Public-API-Symbol Execution-Path Analysis & Remediation (2026-12-19)

> Trigger: deep per-symbol execution-path analysis of all 107 public ABI symbols
> (5 read-only analysis reports, cross-verified before acting; triage ledger in
> the session record). Every fix: test → root-cause fix → full gate ladder →
> isolated stress → cluster ladder → docs → atomic commit.

- [x] **20.1** `fix(core,io,audit): MPMC flaky-corruption root-cause pair — producer-side CAS ownership arbitration + healer unclaimed-only poison` (BUG-1 + BUG-1b) — commit `983bc91`; definitive isolated stress 2×10,000 iterations, 0 failures (LOOP_A_DONE failures=0 / LOOP_B_DONE failures=0, gcc O3 -g, `/tmp/opencode/flaky/wt2`) vs pre-fix 5/10000 SIGSEGV + ~2–8 rc=124 strandings per 4,600 iterations
  - **BUG-1**: in untrusted (Tier 1) mode the ticket-hole healer poisoned slots whose producer had FAA-claimed the turn but not yet marked/committed it; consumers observed `seq = ticket + 1, state = POISONED` and returned `rovecs[i].buf == NULL` inside a claimed batch (SIGSEGV / UBSan null-load; laptop O3 5/10000, cluster 1/500, ASan 1/2000), and late commits stored backward sequences into recycled slots. Fix: producer-side CAS ownership protocol — `rbipc_slot_mark_reserved` CASes `EMPTY -> RESERVED`, `rbipc_slot_commit` performs the two-half ownership proof (state CAS to `COMMITTED` accepting `EMPTY` for the wait-free help path, then sequence CAS `ticket -> ticket + 1` detecting poison/skip/release/recycle in flight), `rbipc_slot_commit_packed` CASes the packed word `pack(ticket,0,EMPTY) -> pack(ticket+1,len,COMMITTED)`; single-write claim sites retry `RBIPC_ERR_BUSY` on a fresh ticket, batch reservations compact around stolen slots, blocking waits classify descriptor-word-ahead turns as **stolen** (`rbipc_slot_turn_stolen`, wrapped 48-bit-aware) and re-claim instead of livelocking (`rbipc_slot_turn_writable` re-verifies each batch mark). Pubsub exempt by design (seqlock word is the arbiter; blind `rbipc_slot_mark_reserving` kept).
  - **BUG-1b**: the healer's `state == EMPTY` snapshot and its poison were not atomic and the poison primitives were owner-agnostic, so a producer marking inside the snapshot→poison window had its RESERVED turn stolen — commit failed closed with `RBIPC_ERR_BUSY`, callers that treat commit errors as fatal exited and stranded consumers (instrumented evidence: `COMMITFAIL ticket=1011 word=1012 st=POISONED` poison-in-place fingerprint; a stolen turn enabling consumer skip-release across a full ring generation, `ticket=1003 word=1067`). Fix: `rbipc_slot_poison_ex` / `rbipc_slot_poison_packed_ex` `unclaimed_only` mode arbitrates the claim in the mark's own CAS domain (healer passes `true`; dead-producer recovery and owner aborts keep orphaned-RESERVED semantics).
  - Gates: gcc+clang `clean all test`, gcc/clang `sanitize-all`, clang `tsan` (0 races), `clang-tidy` 0 errors, `format-check` 0 violations, Doxygen 0 warnings, ABI parity 107/107, gitleaks clean; definitive isolated stress **2×10,000 O3 runs of `test_e2e_comprehensive_matrix`: 0 failures** (pre-fix 5/10000 SIGSEGV per instance + ~2–8 rc=124 strandings per 4,600). Regression tests: `test_slot_mark_commit_cas_protocol()`, `test_slot_turn_stolen_predicates()`, `test_slot_poison_unclaimed_only()`.
- [x] **20.2** Release-side ownership validation (BUG-6): every untrusted release path (`rbipc_slot_release_ex`, `rbipc_slot_release_packed`, both untrusted branches of `rbipc_batch_release_slots_impl`) now verifies the word still carries the committed turn (`ticket + 1`) and publishes vacancy with a CAS `ticket + 1 -> ticket + capacity` (packed: verify turn field, CAS loaded word to `pack(ticket + capacity, 0, EMPTY)`); `RBIPC_ERR_TIMEOUT` on failure, slot untouched — consumer releases and the audit engine's CAS-based revocation/recovery arbitrate on the same word instead of a blind store rewinding a recycled turn. Trusted paths keep blind stores (no audit engine). Commit-half of BUG-6 (commit CAS) landed with 20.1. Gates: gcc+clang `clean all test`, gcc/clang `sanitize-all`, clang `tsan` (0 races), `clang-tidy` 0 errors, `format-check` 0 violations, Doxygen 0 warnings, ABI parity 107/107, gitleaks clean; regression test `test_slot_release_cas_ownership()`; the BUG-5 hygiene test updated to the realistic mark→commit→release flow; public contracts for `rbipc_read_release` / `rbipc_read_release_batch` / `rbipc_read_release_rovecs` document the new fail-closed outcome. Commit `d2eac2d`.
- [x] **20.3** Pubsub remediation queue (BUG-7 crash recovery, BUG-8 stale commit/abort after overtaking, BUG-9 non-packed sub tearing + zero-copy validity-window docs). All three arbitrate on the pubsub seqlock sequence word: BUG-8 — `rbipc_pubsub_publish_slot` CASes the in-progress word (`pack(ticket,0,RESERVED)` / `ticket`) to the committed/poisoned turn, overtaken stale commit/abort fails closed `RBIPC_ERR_BUSY` (per-turn loss in `rbipc_publish_batch`), never regressing the word; BUG-7 — subscriber slow path (`rbipc_sub_poll` / `rbipc_sub_poll_batch`) heals the two publisher death windows (pidfd-audited dead-producer in-progress mark via `rbipc_audit_recover_dead_producer_ex`, no grace; stale FAA-without-mark hole poisoned after `RBIPC_TICKET_HOLE_GRACE_NS` with a seqlock-word CAS), reported as `RBIPC_ERR_POISONED`; BUG-9 — non-packed state/len re-validated against an unchanged sequence word before return (packed derives state/len from the word, cannot tear). Zero-copy validity window documented on `rbipc_sub_poll` / `rbipc_sub_poll_batch` / `rbipc_sub_read`. Gates: gcc+clang `clean all test`, gcc/clang `sanitize-all`, clang `tsan` (0 races), `clang-tidy` 0 errors, `format-check` 0 violations, Doxygen 0 warnings, ABI parity 107/107, gitleaks clean; regression tests `test_pubsub_overtaken_commit_and_abort()`, `test_pubsub_dead_publisher_recovery()`, `test_pubsub_stale_hole_grace_heal()` in `tests/ipc/test_unit_pubsub.c`.
- [x] **20.4** IPC/eventfd remediation queue. BUG-10 (commit `1fa1af8`): kernel eventfd type validation (`rbipc_fd_is_eventfd`, readlink `anon_inode:[eventfd]`) enforced at both bind boundaries — `rbipc_reactor_set_fd` behind `rbipc_set_eventfd` (RBIPC_ERR_INVAL for non-eventfd) and the `rbipc_recv_fd_ex` auto-bind path (single shared helper); regression test binds a memfd and asserts rejection. BUG-11 (docs commit): reactor topology contract documented (single shared eventfd object across participating handles, single designated drainer; signal writes to the committing handle's fd and the shared NAPI latch coalesces) in `include/rbipc.h` + ARCHITECTURE §5.4. BUG-12 (commit `cbf1e53`): `rbipc_write_dma_timeout` deadline now bounds the device-completion poll; heap completion record + orphan list reclamation eliminates the abandoned stack-record hazard; DMA submission moved to MOVDIR64B (dedicated WQs only) fixing BUG-2's PASID-0 `#GP` in the same commit. Gates: gcc+clang `clean all test`, gcc/clang `sanitize-all`, clang `tsan` (0 races), `clang-tidy` 0 errors, `format-check` 0 violations, Doxygen 0 warnings, ABI parity 107/107, gitleaks clean.
- [x] **20.5b** DOC-ONLY bundle (commit: docs(api)): A-F4 (strict shm-name contract), A-F10 (create_ex pow2 rounding), A-F11 (default mode 0660), A-F12 (posix_memalign), A-F13 (destroy INVAL + create_cxl any-file), B-F9 (ERR_SYS on blocking single-slot paths, len==0 valid, zero-spin qualifier), C-F-04 (batch count clamp), C-F-06 (DMA len>=1 vs copy len==0), D-F7 (streaming threshold 3/4 L3 floor 256 KB), D-I2..I5/M-k (pubsub head/tail cursor semantics, torn-read irrecoverable loss), E-F6/E-F9 (recv/attach NOMEM/FULL retvals, recv_fds -1 prefill), E-F7 (verify_peer per-socket identity + INVAL conflation), E-F10 (typo), M-b (post-claim abandonment documented CONFIRMED-BENIGN), M-l (eventfd write() result semantics), M-r (attach RBIPC_ERR_FULL, 64 wait-free peers), A-F17 (io_uring probe side effect), A-F18 (one-shot hardware profile init). Docs only; zero behavior changes.
- [x] **20.5c** Code minors commit (fix(core,io,sync)): A-F15 (uintr probe seccomp EPERM false positive), A-F16 (shutdown CXL flush covers bumped futex words), B-F10e (dead ternary in rbipc_read_release), E-F8 (_GNU_SOURCE guard). Gates: gcc+clang clean all test, gcc/clang sanitize-all, tsan 0 races, clang-tidy 0 errors, format-check 0, Doxygen 0 warnings, parity, gitleaks clean.
- [x] **20.5d** Minors bundle commit `dc25694` (fix(core,io,memory,ipc)): M-e (get_stats reports cached capacity/slot_size, immune to live-header tampering), M-f (wait_policy atomic field + release store; waiters read via `rbipc_ring_wait_policy()`), M-g (enable_eventfd CAS install on atomic `event_fd`; concurrent enabler closes its own fd instead of leaking), M-h (publish_commit restores MPK deny on post-reserve INVAL), M-i (publish_batch rejects count > capacity with INVAL), M-j (pubsub CXL flush persists len for every ring variant + Tier-1 state on commit/abort/batch), M-m (mark_acquired stamps timestamp before pid with release; auditors load pid with acquire — closes stale-timestamp revocation TOCTOU), M-d (trusted-unpacked abort neutralizes pending/claimed WRITE help requests via new `rbipc_waitfree_cancel_write_help` before the sentinel-len store; BUSY if a helper is still in flight), M-o (attach re-verifies shm size on the mapped state before the first header dereference), M-q (ISOLATED fails closed with RBIPC_ERR_NOTSUP when PKU/pkey unavailable — flag doc updated, test_unit_mpk_mseal verifies fail-closed on non-PKU hosts), M-c/M-n (20 ms futex quantum documented as bounded lost-wakeup recovery bound, no code change). M-p verified NON-ISSUE (HugeTLB fallback clears RBIPC_FLAG_HUGETLB before instance creation; header always reflects real backing). Audit-note: the previously suspected dead branch `is_soa && is_trusted` in `rbipc_abort_write` is LIVE — it serves trusted+packed+SoA rings (branch 1 requires `!is_packed`); empirically verified the flag combination is constructible and abort succeeds through that branch; hygiene removal retracted. Gates: gcc+clang clean all test, gcc/clang sanitize-all, tsan 0 races, clang-tidy 0 errors, format-check 0, Doxygen 0 warnings, parity, gitleaks clean.
- [x] **20.5e** BUG-4 resolved as doc-only (commit `6f9e9c9`): the audit's "RESERVING never written in production" claim was factually outdated — the PubSub publisher path writes it on every publish (blind in-progress mark, seqlock word is the arbiter; introduced with the BUG-1 pubsub exemption). Enum doc + ARCHITECTURE Tier-1 paragraph corrected; no wiring, no deletion.
- [x] **20.5f** Cluster validation of the remediation arc (2026-12-19 evening): per-commit SLURM ladders for `983bc91`, `d2eac2d`, `d4d066b`, `cbf1e53`, `1fa1af8`, `13443e5`, `092917a`, `dc25694`, `553f8e8` and the docs-parity cross-audit fix `5c1d6c7` — all **LADDER_PASSED** (gcc build + unit/E2E tests + abi-parity PASS; clang/asan/tsan/clang-tidy/format-check/docs SKIPPED with recorded reasons: toolchain absent on cluster nodes, laptop-covered — same SKIPPED profile as the recorded ladder #5 baseline). 4 × `--exclusive` nodes (dijkstra01–03 RHEL 9 kernel 6.1.195, dijkstra04 heterogeneous Ubuntu OEM kernel 6.17.0) ran 4 × 20,000 iterations of `test_e2e_comprehensive_matrix` at `5c1d6c7` — **80,000/80,000 PASS, 0 failures** (`LOOP_DONE failures=0` on every node, `dir_ok=yes` at every 1,000-iteration checkpoint; the two earlier revoked attempts also contributed 2 × 2,000 clean iterations before their 90-s `MM:SS` time-limit revocation). Mandatory cleanup verified: 0 `lb*`/`lbs*`/`librbipc-ladder*` leftovers on all 4 compute nodes and the login node. Operational correction: the first stress attempt ran non-exclusive sallocs; under node co-tenancy the stress stage dirs vanished mid-run (open-FD survival masked it behind a BUILD_OK) — all cluster jobs now run `--exclusive` per the §19.4/BENCHMARKS §2.3 protocol and the stress job self-diagnoses (diag log outside the stage dir, per-iteration dir check, dmesg capture on vanishing). Docs-parity cross-audit of `dc25694`/`a6e141d` found 9 residual public-contract gaps (enable_eventfd SYS retval + concurrent-enable semantics, abort_write BUSY, publish_batch count>capacity INVAL, NOTSUP on all 7 create/attach retvals, get_stats cached geometry, 2 CHANGELOG omissions, clamp parenthetical) + a duplicated `owns_eventfd` assignment from `dc25694` — all closed in `5c1d6c7`.
- [x] **20.5g** DECIDED (user, 2026-12-19): BUG-3 dormant wCQ help engine → **Option C — document as dormant-but-contracted infrastructure, wire-up scheduled for v3.1**. ARCHITECTURE §3.5 rewritten as an explicit dormancy contract (machinery implemented + unit-tested; help side armed at all 11 io/batch slow-path sites; post side has zero production callers so `active_help_requests` is never incremented in production and the O(P) bounded-progress guarantee is NOT delivered; help_slots + counter are committed ABI v3 geometry that the v3.1 wire-up needs no ABI change to use; wCQ applicability boundary — helping assists mid-operation stalls, not FULL-ring waits — and the helper must follow the BUG-1 ownership-CAS protocol recorded for the v3.1 implementer). `RBIPC_FLAG_WAIT_FREE` flag doc, README tree comment, and the §3 mode table corrected. See **20.6** for the v3.1 wire-up item.
- [x] **20.6** (v3.1.0, 2026-12-20, commit `cb5739a`) — wCQ post side wired into production; **design decision recorded**: the 20.6 sketch proposed a post trigger "after bounded failed CAS attempts", but a poster preempted *between its reservation and its commit* never reaches any failure-triggered post — peers could never complete its turn. The shipped design therefore follows the wCQ announcement model: announce-first on every payload-carrying operation (`rbipc_write_timeout` → `rbipc_waitfree_write_commit_help()`: stage payload into slot buffer → announce in the help table → self-commit → retire; `rbipc_read_timeout` → `rbipc_waitfree_read_release_help()` with the new `RBIPC_HELP_OP_READ_RELEASE` op posted after the payload copy), with the steady-state cost bounded by the scan's `active_help_requests == 0` fast-path skip on the peer side and one help-slot claim/retire pair per operation on the poster side; the announcement overhead is quantified by the v3.1.0 benchmark old/new analysis (see `BENCHMARKS.md`). Arbitration follows the BUG-1 ownership-CAS protocol (slot state/sequence CAS decides poster-vs-helper-vs-poisoner; helper-won commit = success to the poster, poisoner-won = `RBIPC_ERR_BUSY` → re-reserve, matching the non-helped path); CXL flush parity for the counter maintained (`rbipc_clwb` + fence on post); MPK write scoping used for all payload staging (`RBIPC_MPK_WRITE_SCOPE`); timeout semantics: production posts never block (self-resolution + bounded retire; reservation timeouts unchanged); shutdown interaction unchanged (scan sites already shutdown-checked); abort-vs-helper via the existing M-d `rbipc_waitfree_cancel_write_help`, now neutralizing real production posts. Fail-open boundaries: saturated 64-entry help table → plain commit/release (correct, non-helped); stale COMPLETED/resolved-IN_PROGRESS announcement slots reclaimed by the claim-time normalization; cross-process READ-release help not renderable on leased rings (documented in the flag contract). Tests: 4 new unit tests (production path + helper-completes-stalled-WRITE + helper-completes-stalled-READ_RELEASE + post/retire counter accounting); the 4P/2C concurrent stress now exercises the full wire-up. **Verification stress additionally surfaced and fixed three lifecycle races (root-caused, see CHANGELOG 3.1.0)**: the release vacate-claim CAS is turn-agnostic and could be won by a preempted releaser against a recycled turn's COMMITTED (fixed: post-claim sequence re-verification + `rbipc_slot_release_claim_undo` + acquisition-side `rbipc_slot_heal_committed_state`); `rbipc_slot_mark_reserved` and the hole healer now accept a stale COMMITTED at a verified-vacant sequence so the undo edge is benign. Stress: 700 post-fix 4P/2C × 5000 stress iterations across the fix builds, 0 failures (100 on the final committed build; pre-fix: 4–6/200 spurious `RBIPC_ERR_POISONED`), full laptop ladder green on the final build (gcc+clang `clean all test`, `sanitize-all` both compilers incl. TSan, `clang-tidy`, `format-check`, `docs` 0 warnings, ABI 107/107, gitleaks clean). **Pre/post-iteration record**: pre-change baseline at `4b60193` — laptop full ladder green, cluster ladder green (gcc), stress 110,000 iterations 0 failures; post-change at `cb5739a` — laptop full ladder green (incl. TSan both compilers), cluster ladder green (`LADDER_PASSED`, 14/14 SHA256SUMS), stress 700 iterations 0 failures, cluster benchmark matrix + interleaved WF-overhead run recorded in `BENCHMARKS.md` §11 (`docs(bench)` commit follows the feature commit). Version 3.0.0 → 3.1.0 (ABI v3 wire format unchanged). **Also discovered during the pre-change baseline collection (new finding, 20.7)**: see the ledger — the default (untrusted) ring mode hangs at sustained 8P/8C on the cluster (200k iterations OK, 1M timeout; trusted modes pass identically loaded).
- [x] **20.7** (fix landed 2026-12-20, commit `7e94f27` `fix(io)`: acquire-side poison self-release) — **default (untrusted) ring mode hung at sustained 8P/8C** on the SLURM cluster (dijkstra-class node, 8-CPU allocation slice): `--mpmc 8 8` completed 200k iterations in <1 s but timed out at 1M iterations (`timeout 90`/120 s kill, rc=124) in `base` (default) and `--packed` modes, while `--trusted` and `--trusted --packed --soa` completed the identical 1M-iteration load (rc=0) — so the hang correlated with the untrusted slot-ownership path, not thread count or allocation size. Diagnosed at baseline `4b60193` (pre-wire-up), so it was NOT introduced by 20.6. 6P/6C, 8P/4C, 4P/8C all passed at 200k. **Harness gap fixed in the same changeset**: `bench_librbipc_isolated` silently ignored unknown CLI flags (which produced invalid `--waitfree` baseline runs — the flag did not exist pre-3.1.0 and the runs silently measured the non-WF path); the parser now rejects unknown/incomplete options with a usage error.
  - **Root cause (fully proven, no lost-wakeup involved)**: `rbipc_read_acquire_timeout` returned `RBIPC_ERR_POISONED` with a **claimed** read ticket and required the caller to release it (`rbipc_io.c` comment: "fail visible ... so the caller releases it instead of leaking the claimed read_ticket"); `rbipc_read_timeout` self-released internally, but the raw acquire API surfaced the obligation. The isolated bench's single-slot consumer loop (`bench_librbipc_isolated.c:149`) retried without releasing, while its batch loop released every claimed ticket — exactly matching the observed split (batch passed, single wedged). A missed release left the slot `POISONED` (sequence frozen at `ticket + 1`) forever: every producer crossing that slot on a later capacity wrap failed `rbipc_slot_mark_reserved` (POISONED fails closed), abandoned its turn via a fresh ticket, and the consumer holding the slot's next turn then waited for a sequence that could never advance — stranding one consumer per wrap until the ring filled and every producer slept on the full-ring futex (all 16 threads in `futex_waitv`, observed via `/proc/<pid>/task/*/wchan` sampling). Trigger chain: 16 threads oversubscribed on the CPU slice → a producer preempted > `RBIPC_TICKET_HOLE_GRACE_NS` (50 ms) between the write-ticket FAA and the mark leaves a vacant-EMPTY hole → a waiting consumer's hole healer poisons it after the grace (the poisoner's `wake_all` verified present — no lost wakeup) → the woken consumer's harness retried without releasing → the cascade. **Local reproduction on the Home PC WSL2 host** (10 vCPUs = 2× oversubscription emulating the cluster slice): pre-fix rc=124 at 1M *and* 300k iterations, hanging identically under `--zero-spin`, `--hw-monitor`, and `--pin` (policy-independent ⇒ not a futex issue); `--batch`, 4P/4C, 8P/4C, 4P/8C all passed.
  - **Fix (commit `7e94f27`, library-level — mirrors the self-release `rbipc_read_timeout` has always performed)**: `rbipc_read_acquire_timeout` (and therefore `rbipc_read_acquire` / `rbipc_read_acquire_nonblock`) releases the claimed ticket internally on every POISONED exit; a caller release after it fails closed with `RBIPC_ERR_TIMEOUT`. Header contracts, `ARCHITECTURE.md` §6, `CHANGELOG.md` (Unreleased) updated; regression test `tests/io/test_io_abort.c` §6 (raw acquire POISONED → **no caller release** → full capacity wrap recycles the slot); release-after-POISONED call sites updated to the new contract in `test_e2e_crash.c` (×2), `test_unit_telemetry.c`, `test_io_batch.c` (all modes), `test_harness.c`, `tools/rbipc_telemetry_stress.c`; bench acquire ticket out-params zero-initialized (GCC LTO `maybe-uninitialized` hardening).
  - **Post-gates (Home PC WSL2 host)**: the previously-always-hanging configuration (untrusted 8P/8C, 1M iterations) completed **5/5 runs in 0.88–1.58 s** post-fix (vs rc=124 pre-fix; governor `unknown`, load 0.27 — context per the benchmark-policy rules, not comparable to cluster baselines); gcc + clang `clean all test` all pass; gcc + clang `sanitize-all` (incl. TSan) all pass; `make clang-tidy` 0 errors; `make format-check` 0 violations (LLVM 23.1.8); Doxygen exit 0 (13 pre-existing `*.md` markdown-nesting warnings, byte-identical at HEAD — the 20.8 entry's "docs 0 warnings" claim corrected there); gitleaks clean; ABI parity 0 internal leaks. **Cluster confirmation (2026-12-20, dijkstra01, `salloc -c8` — the original 8-CPU allocation slice, 16 threads oversubscribed, off-hours Sunday window)**: at the fixed HEAD `39196e6`, the original hang configuration (untrusted 8P/8C, 1M iterations, `bin/bench_librbipc_isolated`) completed **3/3 runs** in 1.74–2.42 s (0.41–0.57 Mops/s, median 0.45) vs pre-fix rc=124; 300k 2/2 PASS (0.38–0.70 s); `--trusted --packed --soa` control 1/1 PASS (2.30 s, 0.43 Mops/s — same ballpark as untrusted post-fix, consistent with the fix removing the wedge rather than shifting cost). Job context: Linux 6.1.195-1.el9.elrepo x86_64, gcc, 2000 ms per-core CPU warmup (4 taskset affinity failures recorded — burners ran unpinned on those CPUs, benign); quota delta 0 blocks, cleanup verified 0 login/compute-node leftovers. Cluster ladder at the same HEAD: `LADDER_PASSED` (gcc build + full test suite PASS, analysis PASS incl. ABI parity; clang/ASan/TSan/clang-tidy/format-check/Doxygen SKIPPED with recorded reasons — tools absent on the node; results-tarball fetch returned empty due to node-local `/tmp`, the streamed gate table is the authoritative record).
- [x] **20.5a** M-a lease no-op on trusted rings + trusted-SoA revoke word authority: trusted acquire paths (single `rbipc_io_complete_read_acquisition` + all four `rbipc_batch_populate_acquired` branches) now stamp consumer lease bookkeeping when `lease_timeout_ns > 0` (zero cost when disabled); trusted release paths (`rbipc_read_release` trusted branch, both trusted batch branches) clear the bookkeeping; `rbipc_audit_revoke_expired_leases_ex` takes `trusted_soa` and arbitrates `rbipc_slot_recover_expired_lease_ex` / `rbipc_slot_reset_to_vacant_cas` (refactored to take the authoritative `seq_ptr`) on `soa_seqs[i]` for trusted-SoA rings, flushing on CXL instead of mirroring `slot->sequence` back over the authoritative word. Regression test section 5b in `tests/core/test_unit_deep_paths.c`.
- [x] **20.8** `fix(tooling,io,benchmarks,tests): repair clangd compile-database drift and clear all clang-tidy findings` — Commits: `c5310d1` (style: `rbipc_error.c` include hoist), `d5f8810` (`.clangd` de-drift), `412ec4b` (CDB test/unity entries), `f0f84ce` (fix(io)), `bd21dda` (fix(benchmarks)), `e1a09a0` (fix(tests)), + this docs commit
  - **Trigger**: VSCode clangd reported `'rbipc_attr.h' file not found`-class errors across the repository. Root causes: (a) stale `compile_commands.json` (missing `-Isrc/abi` and `-Isrc/platform/{cstd,arch,hw}`), (b) `.clangd` hardcoded a 9-path `-I` Add list drifted from `Makefile INCLUDE_FLAGS` and appended `-std=c23` after the database flags, (c) `scripts/gen_compile_commands.py` test entries omitted `-Itests/framework` / `-Itests/vendor/unity` / `-DUNITY_SUPPORT_64` (cascading `'rbipc_test.h' file not found` across all ten Unity-based test files) and never emitted `tests/vendor/unity/unity.c` (one-level glob). A 158-file `clangd --check` sweep (logs `/tmp/opencode/clangd_sweep/`) found 10 cascade files, the missing-unity anomaly, and 22 clang-tidy findings — 3 more (`performance-no-int-to-ptr`, `bugprone-misplaced-widening-cast`, `bugprone-implicit-widening-of-multiplication-result`) were unmasked only after headers resolved, because clangd skips tidy analysis on broken preambles.
  - **Implementation**: `.clangd` include paths de-duplicated — CDB + `compile_flags.txt` fallback are the single source of truth mirroring `Makefile INCLUDE_FLAGS`; language scoping (`-xc`/`-xc-header`) kept, header fallback pinned to `-std=c23` (portable GCC/Clang baseline, NOT the Makefile's per-compiler probe); vendored Unity excluded from clangd clang-tidy (matches the `$(CLANG_TIDY_SRCS) = $(SRCS)` gate scope); generator emits test/unity commands mirroring the Makefile link rule + explicit `unity.c` entry (`compile_commands.json` target now tracks `$(UNITY_DIR)/*.c`); `compile_flags.txt` gains the two test include paths. README gained an "Editor Tooling (clangd)" section documenting the regeneration workflow.
  - **Code hygiene**: `src/io/rbipc_simd.c` AVX2 sequence load cast directly through `void const*` to the intrinsic (`bugprone-casting-through-void`) — this was a **live `make clang-tidy` gate failure** at HEAD; `arch_latency.c` explicit `(double)` widening ×6; `bench_librbipc_isolated.c` explicit multilevel pointer casts ×4; `comp_mpmc.c` documented `NOLINTNEXTLINE(performance-no-int-to-ptr)` for the deliberate DPDK-fidelity `uintptr_t` ring-element round-trip (switching elements to `void*` would move the finding to `comp_latency.c`'s integer sentinels); `test_unit_abi_v3.c` thread-failure signaling via a `failed` context flag asserted after `pthread_join` (replaces the `(void *)(uintptr_t)1U` sentinel); `test_e2e_comprehensive_matrix.c` misplaced widening cast fixed at the root (`(uint64_t)sent + i` — the old form multiplied in `uint32_t` before widening); `(off_t)`/`ULL` multiplications in `test_unit_memory_exhaustive.c` / `test_unit_shm.c`.
  - **Post-gates (Home PC WSL2 host, LLVM 23.1.8 toolchain installed from apt.llvm.org during this iteration)**: gcc `clean all test` PASS, clang `clean all test` PASS, gcc `all bench` PASS, `make clang-tidy` 0 user-code errors, `make format-check` 0 violations, gitleaks clean, full 158-file `clangd --check` re-sweep 0 real diagnostics (`/tmp/opencode/clangd_resweep/`). Known clangd 19.1.7 log noise (non-diagnostic): `Failed to resolve URI` include-cleaner lines on standalone header checks. **Host toolchain correction recorded**: `clang-format`/`clang-tidy` were 19.1.7 (Debian 13) — LLVM-23-formatted files violate under 19 even at HEAD, so `make format-check` was environment-limited until 23.1.8 was installed; the pre-commit hook had blocked the `fix(io)` commit for this reason. Sanitizers/TSan not re-run (no semantic changes; covered by the 20.6 gate record; the changed `rbipc_simd.c` line is the AVX2 path, exercised natively by the unit suite on this host). **Correction (recorded during 20.7)**: the earlier "`make docs` 0 warnings" claim was inaccurate for this host — Doxygen 1.9.8 exits 0 but emits 13 pre-existing markdown-nesting warnings in `ARCHITECTURE.md` / `BENCHMARKS.md` / `PROFILING_ANALYSIS.md` / `benchmarks/results/README.md`, verified byte-identical at HEAD (the historical 0-warning record was Doxygen 1.18.0 on the CachyOS laptop).

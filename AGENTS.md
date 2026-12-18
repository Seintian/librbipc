# `librbipc` Workspace Agent Rules

These rules apply automatically to all agent sessions in `/home/chrst/repos/librbipc`.

## 1. Resumable Roadmap & Atomic Commit Discipline
- **Single Source of Truth**: Always read `ROADMAP.md` and run `git status -s && git log --oneline -n 5` before making edits.
- **Resumable State**: Mark the active iteration `[/]` while in progress and `[x]` with its commit SHA once verified. Record pre- and post-iteration test & benchmark summaries.
- **Atomic Conventional Commits**: Every logical fix, feature, refactor, or optimization MUST be its own atomic conventional commit (`fix(scope): ...`, `perf(scope): ...`, `refactor(scope): ...`, `build(scope): ...`, `docs(scope): ...`, `chore(scope): ...`).

## 2. Pre- & Post-Iteration Verification Gates
- **Cluster-primary ladder policy (reliability WITH speed)**: the full verification
  ladder below runs on the **SLURM cluster for every code iteration** via
  `make slurm-ladder` (endpoint exclusively via `LIBRBIPC_SLURM_HOST`; parallel
  gate streams on isolated work trees, `make -j` throughout, no gate ever
  silently skipped — unavailable tools are recorded as `SKIPPED` with their
  reason). The laptop runs heavy ladder gates **only when a laptop-hardware-
  specific check is needed** (battery/powersave governor paths, 2C/4T topology,
  laptop-only toolchain behavior); non-hardware-bound static gates (bash -n,
  shellcheck, py_compile, gitleaks, clang-format dry-run) run anywhere at any
  time. See `scripts/slurm/README.md` for the runbook.
- Every code iteration MUST be tested and validated **before and after** changes:
  - Build & unit/E2E tests: `make CC=gcc clean all test` and `make CC=clang clean all test`
  - Sanitizers (Exhaustive Development Policy): `make CC=gcc sanitize-all` and `make CC=clang sanitize-all` (`make asan` + `make tsan` compiling ALL modules, `.a`/`.so`, tools, benchmarks, Unity, and all tests with `-fno-sanitize-recover=all`, `undefined,bounds,float-divide-by-zero,float-cast-overflow`, `bounds-strict`/`pointer-compare` on GCC, `implicit-conversion,nullability,local-bounds` on Clang, and zero global `-Wno-error=tsan`). Production builds (`make all`) enable auto-probed hardening (`-fstack-protector-strong`, `-fstack-clash-protection`, `-fcf-protection=full`, `_FORTIFY_SOURCE=3`, Full RELRO `-Wl,-z,relro,-z,now`, NX stack `-Wl,-z,noexecstack`).
  - Static analysis & formatting: `make clang-tidy` and `make format-check` (LLVM 23 `clang-format --dry-run --Werror`, matching CI `code-quality`)
  - Public ABI parity: `python3 scripts/inspect_codebase.py` (105/105 symbols, 0 internal leaks)
  - Documentation: `make docs` / Doxygen (0 warnings)
  - Heavy benchmarks & QEMU emulation: **DO NOT run on low-core laptops**; run multi-core `bin/bench_librbipc_isolated` and QEMU matrices on the SLURM cluster (restoring `benchmarks/results/home_pc/isolated_benchmark.json` unless intentionally updating published baselines).
  - Missing local packages: if a required tool/package is absent locally, **stop and ask the user to install it** rather than silently skipping a verification gate.

## 3. Core Engineering & Hardware Portability Invariants
- **ABI v3 Geometry**: `rbipc_shm_header_t` is 12 cache lines (`12 * RBIPC_CACHE_LINE`, 768 B on 64 B hosts, 1,536 B on 128 B hosts) with 2x-cache-line separation for hot `write_ticket` / `read_ticket` and dedicated Line 11 (`eventfd_signaled`, `active_help_requests`, `uintr_waiter_mask`, `uintr_peer_count`). Control region layout order is `header -> slots -> [help_slots] -> [soa_seqs -> soa_lens] -> data_map`.
- **SoA Parity**: Any mutation to `slot->sequence` (including audit/crash recovery, lease revocation, poison, abort, PubSub) MUST keep `ring->soa_seqs[idx]` synchronized (and flush via `rbipc_clwb` + `rbipc_clwb_fence` when `ring->is_cxl`).
- **Hardware Adaptability**: Never hardcode host-specific geometry (cache line size, page size, huge page size, TSC GHz, PAUSE cycles, ISA extensions). Respect `RBIPC_CACHE_LINE` (64 B and 128 B), endianness (`le32toh`/`le64toh`), musl/glibc portability, and ARM64/RISC-V weak memory ordering.
- **Public ABI Parity**: Every `RBIPC_API` function in `include/*.h` MUST match `scripts/librbipc.sym` 1-to-1.
- **No Workarounds — Only Real, Direct Solutions (Retroactive & Forward)**: Never introduce, accept, or preserve workarounds (such as weakening tests to match broken behavior, papering over API contract gaps, or silencing diagnostics without fixing the root cause). Retroactively audit old, current, and future code to strip out workarounds and implement the complete, direct, root-cause fix.
- **Documentation Parity & Benchmark Context**: Keep `ARCHITECTURE.md`, `README.md`, `BENCHMARKS.md`, `PROFILING_ANALYSIS.md`, `CHANGELOG.md`, and Doxygen comments 100% factually synchronized with source code and datasets (zero estimated/fabricated metrics). Whenever recording benchmark results, ALWAYS include the complete benchmark context: enabled `librbipc` flags/features, payload size, ring capacity, wait policy, host CPU/cores/kernel/power mode, compiler and optimization flags, exact competitor implementation/features if compared, and backing dataset path.

---
name: librbipc-dev
description: >-
  Use this skill for librbipc development, pre/post-iteration testing and benchmarking,
  QEMU cross-architecture emulation, and remote SLURM cluster benchmarking.
---

# `librbipc` Development, Verification & Benchmarking Skill

## 1. Resume & Atomic Commit Discipline
- Always read `ROADMAP.md` first and check `git status -s && git log --oneline -n 5`.
- Every logical fix/feature/optimization MUST be a single atomic conventional commit (`fix(scope): ...`, `perf(scope): ...`, `refactor(scope): ...`, `build(scope): ...`, `docs(scope): ...`).
- Update `ROADMAP.md` checkboxes (`[/]` -> `[x]`), pre-/post-iteration benchmark deltas, and commit SHAs after each landed iteration.
- **No Workarounds — Only Real, Direct Solutions**: Never introduce or preserve workarounds (e.g., weakening tests to match buggy behavior or papering over contract violations). Always fix root causes directly and retroactively strip out any workaround discovered in old or current code.
- Update `ARCHITECTURE.md`, `README.md`, `CHANGELOG.md`, and Doxygen comments whenever layout, concurrency invariants, APIs, or hardware assumptions change.

## 2. Token-Efficient Verification Commands
Strip verbose build/test logs to final summary lines:
- Host GCC + tests: `make CC=gcc clean all test | tail -n 25`
- Host Clang + tests: `make CC=clang clean all test | tail -n 25`
- Sanitizers: `make asan | tail -n 25` and `make tsan | tail -n 25`
- Static analysis: `make clang-tidy | tail -n 20`
- Formatting: `clang-format --dry-run --Werror <files>`
- Symbol parity: `python3 scripts/inspect_codebase.py`

## 3. Pre-/Post-Iteration Benchmark Protocol
Before and after each code iteration, capture consistent metrics with `bin/bench_librbipc_isolated`:
```bash
make bin/bench_librbipc_isolated
./bin/bench_librbipc_isolated --iters 500000 --batch --trusted --packed
./bin/bench_librbipc_isolated --iters 500000 --ptr --trusted --packed
./bin/bench_librbipc_isolated --iters 500000 --ptr --trusted --packed --mpmc 2 2
./bin/bench_librbipc_isolated --iters 500000 --batch --trusted --packed --mpmc 2 2
```
Restore `benchmarks/results/home_pc/isolated_benchmark.json` after ad-hoc runs unless intentionally updating published baselines.

## 4. Hardware-Specific QEMU Verification (Docker)
Use `Dockerfile.qemu` (`librbipc-qemu` image) to test ISA/arch paths unavailable on the host PC:
- `make qemu-x86-avx512` — `qemu-x86_64 -cpu max` (CLWB, WAITPKG, PKU, AVX-512, AVX2, SSE4.2)
- `make qemu-arm64` — `aarch64-linux-gnu-gcc` + `qemu-aarch64` (ARM64 NEON, weak memory ordering)
- `make qemu-arm64-128b` — ARM64 with `-DRBIPC_CACHE_LINE=128U` (Apple/ThunderX cache-line geometry)

## 5. Remote SLURM Cluster Protocol (Compute Nodes)
- Access: `ssh <user>@<slurm-host>` (off-hours only, never during daytime lessons).
- **STRICT QUOTA RULE**: `$HOME` has strict GB and inode limits. Stage builds/benchmarks ONLY in node-local `/tmp` or `$TMPDIR`.
- Check `quota -v` before and after every session.
- **MANDATORY CLEANUP**: `rm -rf` all temporary build/benchmark directories on both frontend and compute nodes before disconnecting.

## 6. Git Hooks
Enable repository hooks locally:
```bash
git config core.hooksPath .githooks
```

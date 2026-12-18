# `librbipc` — Upcoming Engineering TODOs

> **Context for Future Sessions**: Before starting any item below, read
> [`AGENTS.md`](AGENTS.md) and [`ROADMAP.md`](ROADMAP.md), and run
> `git status -s && git log --oneline -n 5`. Every change MUST land in atomic
> conventional commits gated by the full pre-/post-iteration verification suite
> (GCC/Clang, C99–C2y, exhaustive ASan/LSan/UBSan/TSan via `make sanitize-all`,
> `clang-tidy`, LLVM 23 `clang-format`, `scripts/inspect_codebase.py` 105/105
> ABI parity, Docker/musl/Fedora matrices, and `bin/bench_librbipc_isolated`).

---

## Status Summary (Phase 11 Completed)

- [x] **§1 Threading & Concurrency Comparative Evaluation** — Completed across `main`, `exp/threads-c11` (`cfe412b`), and `exp/threads-clone-futex` (`e197df1`); ADR-1 documented in `ARCHITECTURE.md` §7.12. Multi-core empirical throughput/latency numbers can be collected on the SLURM cluster using those preserved branches.
- [x] **§2A Scoped RAII-Style Macros & Preprocessor Hygiene** — Completed (`b711672`): `src/platform/cstd/rbipc_scope.h`, `RBIPC_MPK_WRITE_SCOPE`, `RBIPC_ERRNO_SCOPE`, `RBIPC_FD_GUARD`, `tests/platform/test_unit_scope.c`.
- [x] **§2B Formatting, Vertical Rhythm & Layered Directory Structure** — Completed (`66bdb05`, `b5b3a86`): layered `src/platform/{cstd,arch,hw}` + `src/abi/`, LLVM 23 `.clang-format` (`ForEachMacros`, `MaxEmptyLinesToKeep: 1`), `make format-check` 0 violations.
- [x] **§2C Academic Documentation & Doxygen 0-Warning Parity** — Completed (`d03a64b`): 0 Doxygen 1.18 warnings and synchronized `ARCHITECTURE.md`, `AGENTS.md`, `ROADMAP.md`, and `CHANGELOG.md`.

---

## 1. Comparative Evaluation of Threading & Concurrency Implementations

### Objective
Conduct a rigorous, empirical comparison of threading models and synchronization
runtimes for `librbipc` (library internals, test harnesses, tools, and
benchmark workers), evaluating POSIX `pthread` against modern standard,
kernel-native, and user-space alternatives.

### Scope & Candidates to Evaluate
1. **POSIX Threads (`<pthread.h>`) — Current Baseline**
   - Audit every current use of `pthread_*` across `src/`, `tests/`, `tools/`,
     and `benchmarks/` (`pthread_once`, `pthread_mutex`, `pthread_create`,
     `pthread_setaffinity_np`, `-pthread` linker requirements).
   - Assess whether any internal one-time initialization or locking in `src/`
     can be replaced cleanly with lock-free atomic state machines
     (`0 = uninit, 1 = init, 2 = ready`) to minimize runtime coupling.
2. **ISO C11 / C23 `<threads.h>` (`thrd_create`, `call_once`, `tss_t`, `mtx_t`)**
   - Evaluate portability across our supported matrix: C99–C2y, glibc (≥ 2.28),
     and musl libc (Alpine).
   - Document concrete gaps vs. POSIX (e.g., lack of native CPU affinity /
     thread-naming APIs, `thrd_t` ↔ `pthread_t` interoperability, and whether a
     layered wrapper adds value or unnecessary indirection).
3. **Direct Linux Kernel Threading (`clone(2)` / `clone3(2)` + `futex(2)`)**
   - Analyze thread-creation latency, custom stack/guard-page placement,
     NUMA/cgroup affinity, and direct `SYS_futex` / `futex_waitv` integration.
   - Explicitly document libc/TLS/TSan/`errno` safety constraints so we never
     introduce unsound shortcuts over `glibc`/`musl` thread descriptors.
4. **User-Space Cooperative / M:N Concurrency (Fibers, Event Loops, `io_uring`)**
   - Evaluate how `librbipc`'s non-blocking APIs, `RBIPC_WAIT_ZERO_SPIN`,
     `eventfd` reactor, and `io_uring` zero-copy integration interact with M:N
     user-space schedulers (e.g., stackful coroutines / epoll-driven reactors)
     where blocking OS syscalls (`futex`) on a worker thread would stall peer
     fibers.

### Deliverables
- **Empirical Benchmark & Trade-Off Matrix**: Compare thread startup cost,
  wakeup latency (p50 / p99 / p99.9 / max), MPMC throughput under contention,
  CPU affinity control, memory footprint, C99–C2y & glibc/musl portability, and
  TSan compatibility.
- **Architectural Decision Record (ADR)** in `ARCHITECTURE.md` summarizing the
  empirical findings and rationale for the chosen model(s).
- **Atomic Implementation Commits** for any changes that demonstrably improve
  portability, reliability, or performance without regressions.

---

## 2. Repository-Wide Structural, Macro-Scoping, Formatting & Documentation Refactor

### Objective
Perform a systematic, file-by-file refactoring pass across the entire
repository (`include/`, `src/`, `tests/`, `tools/`, `benchmarks/`, and Markdown
documentation) to achieve exemplary C systems-engineering craft: tight macro
hygiene, intentional visual rhythm, and concise academic documentation with
zero noise.

### 2A. Scoped RAII-Style Macros & Preprocessor Hygiene
- **Introduce RAII-style scoped block macros** for paired acquire/release,
  enter/exit, and resource-guard patterns so every critical section or
  paired resource transition is structurally bound to a C lexical block:
  ```c
  RBIPC_MPK_WRITE_SCOPE(ring) {
      /* rbipc_mpk_allow_write(ring) executed on entry;
       * rbipc_mpk_deny_write(ring) guaranteed on exit. */
      memcpy(dst, src, len);
  }
  ```
  - **Candidate sites across `librbipc`**:
    - Intel MPK write-window brackets (`rbipc_mpk_allow_write` /
      `rbipc_mpk_deny_write` in `src/io/`, `src/ipc/rbipc_pubsub.c`,
      `src/core/rbipc_waitfree.c`).
    - Mutex / lock acquire–release scopes (e.g., `pthread_mutex_lock` /
      `unlock` or any replacement lock primitive from §1).
    - `errno` save/restore scopes (e.g., `rbipc_huge_page_size()`,
      `rbipc_ipc.c` error paths).
    - Temporary resource/mapping/FD guards in `src/memory/` and `src/ipc/`
      where applicable.
  - **Early-exit safety (`return` / `break` / `goto`)**:
    - Evaluate pure ISO C99 `for`-loop scoped macros (`for (int _once = (enter(), 1); _once; _once = (exit(), 0))`) **vs.** GCC/Clang `__attribute__((cleanup(...)))` scoped guards (or a hybrid `for`-loop header declaring a `__attribute__((cleanup(...)))` guard variable inside the `for`-init clause!).
    - **Prefer the `for`-init + `__attribute__((cleanup(...)))` hybrid** where supported (GCC/Clang, our entire supported compiler matrix): it provides the clean `MACRO(arg) { ... }` block syntax **and** guarantees the release/cleanup runs even on early `return`, `break`, or `goto` out of the block — eliminating leaked locks or dangling MPK write-enable windows.
    - Keep `clang-format` awareness in mind (`ForEachMacros` in `.clang-format`) so scoped macros format identically to native control statements (`RBIPC_MPK_WRITE_SCOPE(ring) {`).
- **General preprocessor hygiene**:
  - Replace non-scoped function-like macros with `RBIPC_INLINE` functions
    wherever type safety and C99–C2y semantics allow.
  - Keep `include/*.h` strictly `RBIPC_*`-prefixed and namespace-clean; keep
    internal scoped macros in `src/*/*.h` so they never leak into the public
    ABI unless intentionally designed as public API.
  - Ensure all macro parameters are properly parenthesized and avoid
    unintended multiple evaluation of arguments.

### 2B. Semantically Meaningful Formatting & Vertical Rhythm
- **Consistent vertical hierarchy across every source and header file**:
  - Establish and enforce a clear, uniform blank-line convention separating
    logical sections:
    1. File Doxygen header
    2. Header include guards & grouped `#include` blocks (module's own header →
       internal `rbipc_*.h` headers → POSIX/Linux `<sys/*>`/`<linux/*>` headers
       → ISO C standard headers)
    3. Section banners & compile-time constants / scoped macros
    4. Internal types & `static_assert` invariants
    5. `static` helper functions
    6. Public / module-exported definitions
  - Eliminate inconsistent ad-hoc spacing (random 0-, 2-, or 3-line gaps) so
    the visual structure of every file immediately communicates its logical
    boundaries.
- **Improved inline formatting**:
  - Clean up awkward line wraps, dense multi-condition `if` predicates,
    misaligned struct fields/bitmasks, inline assembly blocks, and macro
    continuation backslashes (`\`).
  - Revisit `.clang-format` settings deliberately (e.g., `MaxEmptyLinesToKeep`,
    `AlignTrailingComments`, `BinPackParameters`, `ColumnLimit` interactions)
    and verify 0 violations under LLVM 23 `clang-format --dry-run --Werror` (matching
    CI `code-quality`).

### 2C. Academic Documentation & Comment Signal-to-Noise Refactor
- **Eliminate useless / distracting comments**:
  - Remove every trivial "echo" comment that merely restates the next line of C
    (e.g., `/* Increment counter */`, `/* Return error */`, `/* Unlock */`) as
    well as sprawling inline monologues that break the reader's flow when
    following an algorithm or state machine.
  - Remove any stale historical narration referencing past refactors, fixed
    bugs, or superseded designs.
- **Elevate remaining comments to rigorous academic/systems-engineering quality**:
  - Retain and sharpen **high-signal "why" comments**: memory-ordering proofs
    (happens-before chains, Dekker/acquire-release pairings, ABA prevention),
    hardware/microarchitectural constraints (L2 spatial prefetchers, `CLWB`
    fencing, `WRPKRU` clobbers, ARM64/RISC-V weak ordering), and kernel ABI
    invariants.
  - Ensure all Doxygen comments (`@brief`, `@details`, `@param`, `@return`,
    `@retval`) across `include/` and `src/` use consistent, concise, formal
    technical prose, and verify `make docs` builds with **0 Doxygen warnings**.
- **Synchronize Markdown documentation** (`README.md`, `ARCHITECTURE.md`,
  `BENCHMARKS.md`, `PROFILING_ANALYSIS.md`, `CHANGELOG.md`) to maintain the
  same professional, academic tone and 100% parity with the refactored code.

### Suggested Execution Order for the Refactor
1. Audit & document conventions (macro scoping rules, vertical-spacing style,
   comment guidelines) and tune `.clang-format` if needed.
2. Refactor `include/*.h` first (public ABI surface & Doxygen).
3. Refactor `src/` subsystem-by-subsystem in atomic commits:
   `platform/` → `memory/` → `sync/` → `core/` → `io/` → `ipc/` → `audit/`.
4. Refactor `tests/`, `tools/`, and `benchmarks/`.
5. Run the full verification gate (GCC/Clang, C99–C2y, ASan/UBSan, TSan,
   `clang-tidy`, LLVM 23 `clang-format`, `inspect_codebase.py`, Docker matrices,
   Doxygen 0 warnings, and `bench_librbipc_isolated`) and synchronize docs.

# `librbipc` — Upcoming Engineering TODOs

> **Context for Future Sessions**: Before starting any item below, read
> [`AGENTS.md`](AGENTS.md) and [`ROADMAP.md`](ROADMAP.md), and run
> `git status -s && git log --oneline -n 5`. Every change MUST land in atomic
> conventional commits gated by the full pre-/post-iteration verification suite
> (GCC/Clang, C99–C2y, ASan/UBSan, TSan, `clang-tidy`, `clang-format-19`,
> `scripts/inspect_codebase.py` 99/99 ABI parity, Docker/musl/Fedora matrices,
> and `bin/bench_librbipc_isolated`).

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

### 2A. Scoped Macros & Preprocessor Hygiene
- **Audit every `#define`** in every `.h` and `.c` file:
  - **File-local helper macros (`.c` files)**: Define immediately before the
    block/function that uses them and `#undef` immediately afterward so helper
    macros never pollute the remainder of the translation unit.
  - **Replace function-like macros with `RBIPC_INLINE` functions** wherever
    type safety and C99–C2y semantics allow (retaining macros only for
    compile-time constant expressions, type-generic constructs, or token
    pasting/attributes).
  - **Header macro encapsulation**: Keep `include/*.h` strictly
    `RBIPC_*`-prefixed and namespace-clean; ensure internal macros in
    `src/*/*.h` are never exposed publicly and have no dead or redundant
    aliases.
  - **Macro safety**: Verify all macro parameters are properly parenthesized,
    multi-statement macros use `do { ... } while (0)`, and no macro silently
    double-evaluates side-effecting arguments unless explicitly documented.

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
    and verify 0 violations under `clang-format-19 --dry-run --Werror` (matching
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
   `clang-tidy`, `clang-format-19`, `inspect_codebase.py`, Docker matrices,
   Doxygen 0 warnings, and `bench_librbipc_isolated`) and synchronize docs.

# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

- **IPC Eventfd Type Validation at the Receive Boundary (`fix(ipc)`)**: `rbipc_recv_fd_ex()` bound `fd[1]` from an SCM_RIGHTS message as the peer's eventfd **with no type check** — a malicious or buggy sender could pass an arbitrary descriptor (regular file, socket, memfd), after which eventfd syscalls (`read`/`write`/`EFD_` ioctls, epoll registration) would fail with `EINVAL`/`ENOTTY` or operate on the wrong object, and the invalid fd leaked into the session. Added a static `rbipc_ipc_fd_is_eventfd()` helper that readlinks `/proc/self/fd/N` and requires the `anon_inode:[eventfd]` signature — `fstat` cannot discriminate (an eventfd anon_inode reports `mode 0600`, `S_IFMT=0`, `dev 0:0`, empirically verified on both the laptop and the cluster) — and validate **before** attaching: on mismatch both received fds are closed and `RBIPC_ERR_INVAL` is returned, fail-closed. The `rbipc_recv_fd` contract in `include/rbipc_ipc.h` now documents the eventfd requirement. Regression test `test_ipc_eventfd_type_validation` covers accept (real eventfd), reject (memfd), reject (socket in the eventfd slot), and the no-fd-leak invariant via `count_open_fds`. Gates: gcc+clang `clean all test`, gcc/clang `sanitize-all`, clang `tsan`, `clang-tidy`, `format-check`, Doxygen 0 warnings, ABI parity 107/107, `gitleaks` clean.
- **SLURM ADR-1 Frontend Node-Local `/tmp` Fix (`fix(scripts)`)**: `scripts/slurm/threads_adr1_collect.sh` `--mode srun` previously staged the source bundle in the login node's `${TMPDIR:-/tmp}` and pointed the job at that path — but compute-node `/tmp` is **node-local** on the target cluster, so the job aborted with `LIBRBIPC_SRC_BUNDLE not readable` (and the results tarball would have been equally unreachable for the scp-based fetch). srun mode now mirrors the proven `verify_ladder_collect.sh` flow: bundle + job script are staged on the login node, broadcast into the allocated node's `/tmp` with `sbcast`, results are written to a node-local `/tmp/librbipc-adr1-results-<stamp>.tar.gz` and fetched back binary-safe via `salloc -c1 srun cat` (stderr carries only salloc/srun progress), with an optional `LIBRBIPC_ADR1_LOCAL_KEEP_DIR` durable copy outside the frontend's ephemeral staging dir, and the mandatory cleanup protocol now verifies `0` leftover `librbipc-adr1*` entries on **both** the compute node and the login node — with the login-node leftover check now running **after** the staging-dir removal (the staging dir itself matches the `librbipc-adr1*` pattern and was previously always counted as a leftover, failing the verification spuriously). `scripts/slurm/threads_adr1_job.sh` header documentation updated to match the two fetch protocols (srun = `srun cat`, sbatch = shared storage). Gates: `bash -n` PASS, `shellcheck` clean (0 warnings), `--dry-run` plan verified end-to-end, `gitleaks protect --staged` no leaks, and two successful real `--mode srun --exclusive` ADR-1 collections with `CLEANUP_VERIFIED` on both nodes.
- **SLURM ADR-1 Manifest Self-Hash Exclusion (`fix(scripts)`)**: `scripts/slurm/threads_adr1_job.sh` built `results/SHA256SUMS` by hashing every file under `results/` **including the manifest itself** (the redirect target of the same command, still empty/partial at `find` time) — embedding a self-referential checksum that could never verify and made every `sha256sum -c` report exactly one mismatch. The `find` now excludes `results/SHA256SUMS`; the collected dataset verifies 114/114 files.

- **Public Diagnostics API Promotion (`feat(api)`)**: Promoted `rbipc_error_format()` and `rbipc_errno_to_status()` from internal helpers to **documented public API** (`include/rbipc.h`, `RBIPC_API`, exported in `scripts/librbipc.sym` — ABI parity now **107/107** symbols). `rbipc_errno_to_status()` normalizes a system errno into the librbipc status domain (0→`RBIPC_OK`, `EINVAL`→`RBIPC_ERR_INVAL`, `ENOMEM`→`RBIPC_ERR_NOMEM`, `EEXIST`→`RBIPC_ERR_EXISTS`, `ETIMEDOUT`→`RBIPC_ERR_TIMEOUT`, `EBUSY`/`EAGAIN`→`RBIPC_ERR_BUSY`, `EOPNOTSUPP`/`ENOSYS`→`RBIPC_ERR_NOTSUP`, else `RBIPC_ERR_SYS`) for integrators implementing custom wait/I/O loops; `rbipc_error_format()` composes the thread-safe one-line diagnostic `"<status> (system errno N: <errno description>)"` via `strerror_r()` for application logging. Both are documented in the README Public API Quick Reference (§4) with full Doxygen contracts, and covered by `tests/audit/test_unit_error.c`.
- **Restoration of Symbols Removed by the Unused-Symbol Sweep (`revert(sync,audit)`)**: Reverted the session's unused-symbol removal commits (`de01bb4`, `ce11d14`, `6cb127d` + the uncommitted `rbipc_shm_calc_layout` / `rbipc_slot_init_table` removal work). Root-cause rejudgment: "unused by internal call sites" was the wrong deletion criterion — genuinely user-useful utilities are now promoted instead (see the diagnostics entry above), and internal helpers exercised by the unit suite are the library's testability surface. All symbols restored verbatim; future minimization decisions go through a stricter per-symbol analysis with explicit restoration-or-promotion disposition.
- **Benchmark CPU Warmup & Environment Fingerprint in All Harnesses (`feat(benchmarks)`)**: Added `bench_prepare_environment()` in `benchmarks/bench_common.h`, called by **all seven benchmark binaries before any measurement**: it warms every allowed CPU with a pure compute burn (default **500 ms**, configurable via the `RBIPC_BENCH_WARMUP_MS` environment variable, `0` disables) to eliminate frequency-ramp and cold-cache depression of the first samples, then prints an `Environment: governor=... freq=...->.../... MHz load=... warmup=...ms battery=...` line. The environment fingerprint (governor, pre/post/max frequencies, loadavg, battery state, effective warmup duration) is embedded **additively** into the JSON metadata of the isolated harness dataset so every published number traces to a verifiable execution environment (`BENCHMARKS.md` §2.3; the other harness emitters satisfy the fingerprint requirement via the `scripts/bench_run.py` envelope until the fingerprint is embedded there too — roadmap follow-up).
- **`scripts/bench_env.py` Environment Controller & Makefile Targets (`feat(scripts)`)**: Added the benchmark environment controller with `check` (`--no-strict` downgrades strict gates to warnings), `prepare`, and `fingerprint` subcommands. Strict gates (hard failure): governor must be `performance`, battery must not be discharging, 1-min loadavg $\le 25\%$ of `nproc`; soft WARNs: turbo state and post-warmup frequency ramp $\ge 80\%$ of maximum. Exit status `0`/`1`/`2` (compliant / strict-gate failure / environment not verifiable). New `make bench-env-check` and `make bench-env-prepare` targets gate and prepare the environment before benchmarking.
- **`scripts/bench_run.py` Repetition Runner with CV Gate (`feat(scripts)`)**: Added the repetition runner: executes a command $N$ times (default **3**), extracts a metric from each per-run results JSON (default `result.throughput_mops`), computes median/mean/stddev/CV, and **fails (exit 1) when CV exceeds `max-cv` (default 5%)**. It writes an envelope JSON containing the per-run samples, the statistics, and the full environment fingerprint, making the $\ge 3$-repetition / CV $\le 5\%$ reproducibility gate of `BENCHMARKS.md` §2.3 directly enforceable.
- **SLURM ADR-1 In-Job Warmup & Repetition Protocol (`chore(scripts)`)**: `scripts/slurm/threads_adr1_job.sh` gained an in-job CPU warmup phase (`LIBRBIPC_ADR1_WARMUP_MS`, default **2000 ms**) executed on the allocated cores before the first configuration, and $\ge 3$ repetitions per configuration (`LIBRBIPC_ADR1_REPS`, default **3**) with median/min/max reported per configuration, plus a `--exclusive` allocation recommendation — aligning the ADR-1 threading-study collection with the determinism protocol of `BENCHMARKS.md` §2.3.
- **Benchmark Determinism & Reproducibility Protocol Documentation (`docs(benchmarks)`)**: Added `BENCHMARKS.md` §2.3 ("Benchmark Environment, Determinism & Reproducibility Protocol") codifying the deterministic / controlled / reproducible requirements: mandatory all-CPU warmup before measurement, controlled conditions (`performance` governor, AC power, loadavg1 $\le 25\%$ of `nproc`, pinned threads, `--exclusive` on the cluster), $\ge 3$ repetitions with median reporting and the CV $\le 5\%$ gate, full environment fingerprints in every dataset, the `bench_env.py` / `bench_run.py` tooling and `bench-env-check` / `bench-env-prepare` Makefile targets, the SLURM in-job warmup/repetition policy, and the dataset compliance policy (only protocol-compliant datasets may back published tables). It also states honestly that the 2026-12-18 SLURM ADR-1 threading-study collection (`exp/threads-c11` vs `exp/threads-clone-futex`) was executed **before** the protocol existed (powersave governor, single-shot runs, no CPU warmup, uncontrolled 8-CPU allocation slice on a hybrid P+E-core i9-14900) and is therefore **not published**; it will be re-collected under the protocol before any ADR-1 multi-core table is recorded. `benchmarks/results/README.md` gains the mirroring dataset compliance policy.
- **SLURM Full-Verification-Ladder Harness & Cluster-Primary Gate Policy (`feat(scripts)`)**: Added `scripts/slurm/verify_ladder_job.sh` (compute-node side) and `scripts/slurm/verify_ladder_collect.sh` (frontend side) plus the `make slurm-ladder` target: the complete verification ladder (gcc and clang builds+tests, ASan, TSan, clang-tidy, format-check, ABI parity via `scripts/inspect_codebase.py`, Doxygen docs) runs as **parallel gate streams on isolated detached work trees** within one SLURM allocation (`make -j` throughout, serial `make clean` before parallel goals to avoid the `make -j clean all` race; unavailable tools are recorded as `SKIPPED` with their reason, never silently dropped). The frontend wrapper stages a git bundle, broadcasts it into the allocated node's `/tmp` via `sbcast` (never `$HOME`), fetches the results tarball outside the repository, and enforces the mandatory-cleanup protocol with leftover verification on both login and compute nodes even after failures. Per the new `AGENTS.md` §2 policy the full ladder runs on the cluster for every code iteration; the laptop runs heavy ladder gates **only** when a laptop-hardware-specific check is required (battery/powersave governor paths, 2C/4T topology, laptop-only toolchain), while non-hardware-bound static gates (bash -n, shellcheck, py_compile, gitleaks, clang-format dry-run) run anywhere.
- **Removal of Test-Only Non-`_ex` Audit Recovery Wrappers (`refactor(audit,tests)`)**: Deleted the internal-only thin wrappers `rbipc_audit_recover_dead_producer()` / `rbipc_audit_recover_dead_consumer()` (definitions in `src/audit/rbipc_audit.c`, declarations + Doxygen in `src/audit/rbipc_audit.h`), which delegated to the `_ex` forms with a `nullptr` SoA pointer and had zero production callers — they survived the Phase 6.2 dead-code cleanup only because tests still called them. All 6 test call sites (`tests/audit/test_unit_audit.c` × 4, `tests/core/test_unit_telemetry.c` × 2) now call `rbipc_audit_recover_dead_producer_ex()` / `rbipc_audit_recover_dead_consumer_ex()` with `nullptr` for `soa_seq` (the tests build standalone `hdr`/`slot` fixtures with no SoA array and no ring handle, so `nullptr` matches the old wrapper semantics exactly). Internal-only symbols (absent from `scripts/librbipc.sym`), so `inspect_codebase.py` parity is unchanged (105/105 symbols, 0 internal leaks). No behavior change; gates: `make CC=gcc clean all test` PASS, `make CC=clang clean all test` PASS, `make asan` PASS, `make tsan` PASS, `make clang-tidy` 0 errors, `make format-check` 0 violations.
- **SLURM ADR-1 Threading-Study Job Harness (`chore(scripts)`)**: Added the preparation-only SLURM harness for the ADR-1 multi-core comparison of `exp/threads-c11` (`cfe412b`) vs `exp/threads-clone-futex` (`e197df1`) (ROADMAP 18.6; execution is off-hours-gated and remains pending). `scripts/slurm/threads_adr1_job.sh` (compute-node side) stages everything under `mktemp -d "${TMPDIR:-/tmp}/librbipc-adr1.XXXXXX"` (never `$HOME`), checks out both experimental branches into detached work trees at the pinned SHAs, builds each with `make CC=gcc` while recording the full benchmark context (gcc version/target, `uname -a`, `lscpu`, cpufreq governor, page size, core count, and the exact auto-probed `CSTD`/`MARCH`/flags — deliberately no hostname), runs the `bench_librbipc_isolated` matrix (Ptr-8B / Copy-64B / Batch-32 × 1P-1C/2P-2C/4P-4C/8P-8C with `--pin --adaptive`, per-config JSON snapshots), captures `quota -v` before/after, and always `rm -rf`s the staging dir via an `EXIT/INT/TERM` trap (plus `/dev/shm/rbench_isolated`) before emitting a single results tarball. `scripts/slurm/threads_adr1_collect.sh` (frontend side) aborts when `LIBRBIPC_SLURM_HOST` is unset (the cluster endpoint comes exclusively from that environment variable — committing it anywhere is forbidden), reminds about the off-hours policy, supports `--mode srun|sbatch|direct` and a `--dry-run` plan-only mode, captures quota before/after, fetches the tarball outside the repository working tree, removes the login-node staging dir, and verifies `0` leftover `librbipc-adr1*` entries. `scripts/slurm/README.md` documents the full runbook (prerequisites, endpoint/.gitignore security check, quota + cleanup protocols, matrix-to-TODO-§1 mapping, expected outputs, and the BENCHMARKS.md/ADR-1 context requirements). New `make slurm-adr1` target execs the wrapper.
- **CI Action Runtime Refresh (`chore(ci)`)**: Bumped `actions/checkout` from `@v4` to `@v7` across all 7 checkout steps in `.github/workflows/ci.yml` (6) and `.github/workflows/release.yml` (1), and `softprops/action-gh-release` from `@v2` to `@v3` (its only change is the Node 20 → Node 24 runtime move; inputs unchanged), clearing the Node 20 deprecation annotations on the GitHub-hosted runners. Workflows use no `pull_request_target` / `workflow_run` triggers, so the checkout v6+ `allow-unsafe-pr-checkout` default change does not affect them.
- **Ergonomic Batch, Getter & DMA Non-Blocking APIs (`LIBRBIPC_3.0`, 105/105 exported symbols)**:
  - Added `rbipc_commit_write_iovecs()`, `rbipc_abort_write_batch()`, and `rbipc_read_release_rovecs()` in `include/rbipc.h` / `src/io/rbipc_batch.c`, enabling direct `rbipc_iovec_t` / `rbipc_rovec_t` batch commit, partial-batch abort (with coalesced CXL fence, MPK deny, futex wake, and reactor signal), and release without auxiliary `tickets[]` / `lens[]` arrays or extraction loops.
  - Added `rbipc_get_capacity()` in `src/core/rbipc_ring.c` (matching `rbipc_get_slot_size()`) and `rbipc_write_dma_nonblock()` in `src/io/rbipc_dma.c` (completing the DMA blocking/non-blocking/timeout triplet).
  - Verified on `Intel Core i9-14900` (8 P-cores, GCC 11.5.0 `-O3 -march=native -flto=auto`, 2,048-slot ring, `RBIPC_WAIT_ADAPTIVE`, Batch-32, 8M msgs × 3 trials): `rbipc_commit_write_iovecs` + `rbipc_read_release_rovecs` achieves **+3.70%** (`140.09` vs `135.09 Mops/s`) on 1P-1C `SOA_Trusted_Packed`, **+1.69%** (`153.02` vs `150.48 Mops/s`) on 1P-1C `AoS_Trusted_Packed`, and parity across 2P-2C / 4P-4C (`207.87–213.42 Mops/s`).
  - Added exhaustive unit tests across all 9 layout/tier flag combinations and a formal 2P-2C MPMC conservation test (with injected partial-batch aborts) in `tests/io/test_io_batch.c` and `tests/io/test_unit_dma.c`.
- **Single-Slot Boundary Ticket Isolation & Hysteresis (`5115769`, `cee99c4`)**:
  - Eliminated Tier 2 (`RBIPC_FLAG_TRUSTED`) and Combined (`TRUSTED | PACKED`) saturation regressions by isolating `hdr->read_ticket` / `hdr->write_ticket` cache lines at ring boundaries and adding bounded full-ring + streak-gated empty-ring hysteresis (`Copy-64B` 1P-1C `[TRUSTED][PACKED]` on `i9-14900`: `13.08` → **70.31–72.09 Mops/s**, **5.5×**; `2P-2C`: `13.54` → **69.68–70.23 Mops/s**, **5.2×**; `0 ns` ping-pong latency overhead).
- **Exhaustive Dev Sanitizers & Production Hardening (`6430972`, `05a0021`, `256a8ec`, `337ccf7`)**:
  - Centralized `RBIPC_TSAN_ENABLED` and `rbipc_thread_fence()` in `src/platform/cstd/rbipc_cstd.h` (eliminating global `-Wno-error=tsan` from `Makefile`) and fixed `RBIPC_BATCH_SEQ_STORE_ORDER` in `rbipc_batch_release_slots()`.
  - Fixed signed-to-unsigned implicit conversion in `rbipc_ring_register_roles()` / `rbipc_ring_deregister_roles()` caught by Clang `-fsanitize=implicit-conversion`.
  - Upgraded `make asan`, `make tsan`, and `make sanitize-all` to instrument all modules, `.a`/`.so`, tools, benchmarks, Unity, and all 46 tests with `-fno-sanitize-recover=all` + compiler-probed extras; enabled auto-probed production hardening (`-fstack-protector-strong`, `-fstack-clash-protection`, `-fcf-protection=full`, `_FORTIFY_SOURCE=3`, Full RELRO `-Wl,-z,relro,-z,now`, NX stack) on `make all`.
  - Refreshed `v3.0.0` empirical benchmark datasets & documentation across both the 2-core Skylake laptop (`benchmarks/results/laptop/v3_matrix.json`, up to **74.07 Mops/s** Batch-32 SOA) and 24-core Raptor Lake `i9-14900` (`benchmarks/results/slurm_i9_14900/v3_matrix.json`, up to **214.64 Mops/s** 2P-2C / **201.15 Mops/s** 4P-4C Batch-32 SOA and **+15.6%–23.9%** MPMC `Cache_Remap` speedup).

### [Unreleased] - Fixed

- **DSA Submission Without a PASID (#GP on ENQCMD) + Unbounded Device-Completion Poll (`fix(io)`, BUG-2 + BUG-12)**: two root-cause fixes in the Intel DSA offload path. **BUG-2**: `rbipc_dma_dispatch` built the 64-byte descriptor with `pasid_flags` memset to 0 and submitted it with the **ENQCMD** instruction — ENQCMD auto-fills the PASID from `MSR_IA32_PASID`, which the kernel sets only for SVA-bound processes, so any normal process raised `#GP` (SIGSEGV) at submission; there was no PASID allocation anywhere in the codebase. Fix: submission now uses **MOVDIR64B** exclusively (kernel-compatible raw encoding with memory constraints) — the only user-space submission instruction that works without a PASID — and the work-queue initializer opens only **dedicated** work queues (sysfs `mode == dedicated`), skipping shared queues honestly (they require ENQCMD + an SVA PASID the library cannot obtain); a host with only shared queues falls back to the streaming pipeline. The capability gate now requires the MOVDIR64B CPUID bit only. **BUG-12**: the completion poll spun forever — `rbipc_write_dma_timeout` could hang on a stalled/faulted device with the caller's deadline already expired. Fix: the deadline now bounds both the ring-reservation wait and the completion poll; on timeout the heap-allocated completion record is parked on an internal orphan list (freed by a later dispatch once hardware writes its status — never freed while hardware may still hold its address, eliminating the abandoned stack-record hazard) and the call returns `RBIPC_ERR_TIMEOUT` **without publishing**: the turn is left reserved because the in-flight transfer may still be writing the slot buffer (neither a CPU fallback copy nor a commit would be safe); the blocked turn is recovered by the audit engine when the process exits. `rbipc_write_dma` (blocking) and the reserve phase of `rbipc_write_dma_nonblock` keep their documented semantics (the non-blocking flag bounds ring-space acquisition, not the device wait). Public contracts updated in `include/rbipc.h` (`RBIPC_ERR_TIMEOUT` device-phase outcome documented). Regression test: `test_dma_timeout_fallback()` in `tests/io/test_unit_dma.c` (deadline-bounded full-ring write returns `RBIPC_ERR_TIMEOUT` instead of hanging; fallback writes publish readable data). Hardware-path note: DSA hardware is absent on the development host — the MOVDIR64B submission, dedicated-WQ selection and orphan-reclamation logic are code-read-verified against the Intel DSA specification and the Linux kernel `movdir64b()` helper, and marked UNCERTAIN for real-device behavior; all exercised paths (probe, fallback, validation, timeout contract) are test-verified.
- **PubSub Publisher Race Windows on the Seqlock Word + Subscriber Freeze on Dead Publishers (`fix(ipc)`, BUG-7/BUG-8/BUG-9)**: three related root-cause fixes in `src/ipc/rbipc_pubsub.c`, all arbitrating on the pubsub seqlock sequence word (the designated pubsub arbiter). **BUG-8 (blind publish regression)**: `rbipc_pubsub_publish_slot` stored `ticket + 1` into the sequence word blindly; a publisher stalled longer than the ring capacity is overtaken by later publishers that overwrite-wrap its slot, and the stale commit/abort would **regress the seqlock word to a stale turn** — breaking every subscriber's `rbipc_sub_validate` and delivering a mixed-generation record. Fix: publish is now validated with a CAS from the reservation's in-progress word (`pack(ticket, 0, RESERVED)` / `ticket`) to the committed/poisoned turn; failure returns `RBIPC_ERR_BUSY` (`rbipc_publish_commit` / `rbipc_publish_abort`; per-turn loss in `rbipc_publish_batch` reports `RBIPC_ERR_BUSY` after publishing the remaining turns) and leaves the newer turn untouched. **BUG-7 (dead publisher freezes subscribers)**: PubSub publishers never run the audit engine, so a publisher dying between the write-ticket FAA and the commit froze subscribers at `RBIPC_ERR_EMPTY` forever. Fix: the subscriber slow path (`rbipc_sub_poll` / `rbipc_sub_poll_batch`) now heals the two death windows — an in-progress mark owned by a provably dead publisher is poisoned via the pidfd-audited `rbipc_audit_recover_dead_producer_ex` (no grace period; a live slow publisher is never disturbed), and a stale hole (death between the FAA and the mark, word still carrying a previous generation) is poisoned after `RBIPC_TICKET_HOLE_GRACE_NS` with a CAS on the seqlock word itself, then reported as `RBIPC_ERR_POISONED` (heal counters `poisoned_slots_count` / `ticket_holes_healed` updated; waiters woken). **BUG-9 (non-packed tear)**: on non-packed rings `state`/`len` live in separate words from the sequence, and the ready path read them without re-validating the sequence — an overwrite-wrap racing between the loads delivered a mixed-generation record. Fix: state/len are now re-validated against an unchanged sequence word before the record is returned (packed rings derive state/len from the sequence word itself and cannot tear). Public contracts updated: `rbipc_publish_commit` / `rbipc_publish_abort` / `rbipc_publish_batch` document `RBIPC_ERR_BUSY` (overtaken stall), `rbipc_sub_poll` / `rbipc_sub_poll_batch` / `rbipc_sub_read` document the zero-copy validity window, the tear re-validation, and the dead-publisher crash recovery. Regression tests in `tests/ipc/test_unit_pubsub.c`: `test_pubsub_overtaken_commit_and_abort()` (stale commit and abort both `RBIPC_ERR_BUSY` after a 5-publisher wrap, packed + non-packed, subscriber history intact), `test_pubsub_dead_publisher_recovery()` (dead-pid in-progress mark healed to `RBIPC_ERR_POISONED`), `test_pubsub_stale_hole_grace_heal()` (FAA-without-mark hole poisoned after the grace, `RBIPC_ERR_POISONED`).
- **Untrusted Release Paths Blindly Rewinding Recycled Turns (`fix(core,io)`, BUG-6)**: every untrusted release path (`rbipc_slot_release_ex` via `rbipc_read_release`, `rbipc_slot_release_packed`, and both untrusted branches of `rbipc_batch_release_slots_impl` behind `rbipc_read_release_batch` / `rbipc_read_release_rovecs`) stored `ticket + capacity` into the sequence word **blindly**. A double release (caller bug), a release racing the audit engine's lease revocation / dead-consumer recovery CAS, or a release of an already-skipped turn would publish a **backward sequence into a recycled turn** — the same corruption class as the BUG-1 commit side, on the consumer half. Fix: release-side ownership proof — every untrusted release now verifies the word still carries the committed turn (`ticket + 1`, any state: a poisoned-in-place turn is released by the consumer skip path exactly like a committed one) and publishes vacancy with a **CAS** `ticket + 1 -> ticket + capacity` (packed: verify `unpack_seq(word) == (ticket + 1) & turn-mask`, then CAS the loaded word to `pack(ticket + capacity, 0, EMPTY)`); failure returns `RBIPC_ERR_TIMEOUT` and leaves the slot untouched, so the audit engine's own CAS-based releases (`rbipc_slot_recover_expired_lease_ex` / `rbipc_slot_recover_dead_consumer_ex` via `rbipc_slot_reset_to_vacant_cas`) and consumer releases now arbitrate on the same word instead of the last writer winning. Trusted paths keep the blind stores (no audit engine to arbitrate against — zero added cost on the trusted hot path). Public contracts updated: `rbipc_read_release` / `rbipc_read_release_batch` / `rbipc_read_release_rovecs` document the new `RBIPC_ERR_TIMEOUT` "already released / revoked" outcome. Regression test: `test_slot_release_cas_ownership()` in `tests/core/test_unit_slot.c` (double release fails closed with the recycled word untouched, uncommitted-turn release fails, poisoned-in-place release succeeds, lease-mode non-owning `expected_pid` fails while keeping the claim, packed variants, NULL contracts); the BUG-5 hygiene test now exercises the realistic mark→commit→release flow.
- **Consumer Ticket-Hole Healer Poisoning Live Producer Reservations (`fix(core,io)`, BUG-1 — MPMC SIGSEGV root cause)**: In untrusted (Tier 1) mode, `rbipc_audit_check_and_heal_ticket_hole_ex` poisoned slots whose producer had claimed the turn via the `hdr->write_ticket` fetch-and-add but had not yet marked/committed the slot — which happens whenever a producer is preempted longer than `RBIPC_TICKET_HOLE_GRACE_NS` (50 ms) under load, or immediately when `active_producers == 0`. The consumer then re-scanned, saw the poisoned slot carrying `seq = ticket + 1` with `state = POISONED`, and returned `rovecs[i].buf == NULL` inside a claimed batch; the MPMC e2e consumer `memcpy`ed from that NULL (`test_e2e_comprehensive_matrix.c:312` UBSan null-load / SIGSEGV, laptop O3 rate 5/10000, cluster 1/500, ASan 1/2000). A producer committing after the consumer skipped the turn would additionally have stored a **backward sequence** into a recycled slot, corrupting the ring. Root-cause fix: producer-side CAS ownership arbitration — `rbipc_slot_mark_reserved` now CASes `EMPTY -> RESERVED` (returns `bool`; a healer steal fails the mark because the healer's poison CAS owns the state field), `rbipc_slot_commit` performs the two-half ownership proof — the state CAS to `COMMITTED` (accepting `EMPTY` for the cooperative wait-free help path, which commits FAA-claimed unmarked slots; any other state, including a poison, fails closed instead of spinning) followed by a `sequence` CAS `ticket -> ticket + 1` that also detects a turn poisoned, skipped, released, and recycled while the commit was in flight (rolling the state back; a blind store here would publish a backward sequence into the recycled turn) — and `rbipc_slot_commit_packed` CASes the packed sequence word `pack(ticket,0,EMPTY) -> pack(ticket+1,len,COMMITTED)` against the packed poisoner. `rbipc_io_complete_write_reservation` propagates mark failure as `RBIPC_ERR_BUSY` and all four single-write claim sites retry with a fresh ticket, batch reservations compact around CAS-failed slots (`out_reserved` shrinks) and the blocking batch path re-claims fresh tickets internally when every claimed turn was stolen (callers treat reserve errors as fatal — a returned error would drop messages and strand consumers waiting for turns that are never committed; the non-blocking/finite-timeout paths report `RBIPC_ERR_FULL`/`RBIPC_ERR_TIMEOUT` on expiry instead), the untrusted non-packed commit paths (single + batch) propagate commit failure and abort the uncommitted batch tail instead of storing blindly, and `rbipc_write_timeout` re-delivers the message on a fresh reservation when either the reservation or the commit reports `RBIPC_ERR_BUSY` (each retry re-honors `timeout_ns`). The blocking reservation paths additionally detect **stolen turns** instead of waiting forever: a claimed turn whose descriptor word has already moved *ahead* of the ticket (healer poison + consumer skip-release, or a wait-free helper's empty commit) can never become vacant again — the batch blocking wait loop (`rbipc_reserve_write_batch_timeout`) excludes such turns from the reservation (`lost` counter; `rbipc_batch_populate_reserved` independently re-verifies writability through the new `rbipc_slot_turn_writable` word check before each mark), and the single-write blocking wait (`rbipc_reserve_write_timeout`) abandons the stolen ticket and re-claims a fresh one — while a word still *behind* the ticket (previous generation held: the normal ring-full wait) keeps waiting (`rbipc_slot_turn_stolen`, wrapped 48-bit-aware comparison for packed rings). Conflating the two had deadlocked producers under preemption (caught by the stress loop as a full-ring futex livelock with `write_ticket == read_ticket`, `poisoned_slots_count ==` the stolen batch size, and every slot vacant for future turns). `rbipc_publish`/pubsub deliberately keep the blind mark (`rbipc_slot_mark_reserving`) because pubsub's per-slot seqlock sequence word is its arbiter and subscribers overwrite-wrap slots whose Tier-1 state is `COMMITTED` from the previous turn. **Healer-side unclaimed-only poison arbitration** (stress-loop-confirmed second root cause of the same flakiness family): the healer's `state == EMPTY` snapshot and its poison are not atomic, and the poison primitives were owner-agnostic (`rbipc_slot_poison` accepted RESERVED/RESERVING; `rbipc_slot_poison_packed` CASes any word with `seq == ticket`, and a marked-but-uncommitted packed turn still reads `pack(ticket,0,EMPTY)`), so a producer marking inside the snapshot→poison window had its RESERVED turn stolen — `rbipc_slot_commit` then failed closed with `RBIPC_ERR_BUSY`, the e2e producer treated the commit error as fatal and exited, and consumers stranded waiting for turns that are never committed (instrumented stress evidence: `COMMITFAIL ticket=1011 word=1012 st=POISONED` = the poison-in-place fingerprint; a second capture showed the stolen turn enabling consumer skip-release across a full ring generation, `ticket=1003 word=1067`). Fix: `rbipc_slot_poison_ex` / `rbipc_slot_poison_packed_ex` with an `unclaimed_only` mode — the poison arbitrates the claim in the mark's own CAS domain (single `EMPTY -> POISONED` state CAS non-packed; state CAS then packed word CAS, restoring the state field when a packed commit wins the word concurrently), so a producer that marks inside the healer's window keeps ownership and the hole self-heals. The healer passes `unclaimed_only=true`; dead-producer recovery and owner aborts keep the orphaned-RESERVED semantics (`unclaimed_only=false`). Regression test: `test_slot_poison_unclaimed_only()` (marked/RESERVING turns survive a heal poison and still commit, EMPTY holes poison with sequence advance, recycled vacant turns fail closed without state corruption, packed variants including commit-after-failed-poison). Consumers keep the documented `rovecs[i].buf == NULL` / `RBIPC_ERR_POISONED` skip contract (`test_e2e_comprehensive_matrix.c` consumers now skip NULL batch entries — releasing the ticket — and retry `RBIPC_ERR_POISONED` single reads). Regression tests: `test_slot_mark_commit_cas_protocol()` and `test_slot_turn_stolen_predicates()` in `tests/core/test_unit_slot.c` (mark-once semantics, commit-from-RESERVED/EMPTY, double-commit and poison fail-closed with sequence untouched, NULL contracts; stolen-vs-behind descriptor-word semantics incl. packed 48-bit wrap). Docs: `include/rbipc.h` contracts for `rbipc_commit_write` / `rbipc_commit_write_batch` / `rbipc_commit_write_iovecs` / `rbipc_reserve_write_batch*` (`RBIPC_ERR_BUSY` semantics), `ARCHITECTURE.md` §6 (Fault Tolerance & Deterministic Crash Recovery) producer-side ownership arbitration. Gates: gcc+clang `clean all test`, gcc/clang `sanitize-all`, clang `tsan`, `clang-tidy`, `format-check`, Doxygen 0 warnings, ABI parity 107/107, `gitleaks` clean, plus a definitive isolated 2×10,000-iteration O3 MPMC stress loop (2 instances × 10,000 runs of `test_e2e_comprehensive_matrix`: **0 failures**, `LOOP_A_DONE failures=0` / `LOOP_B_DONE failures=0`, vs pre-fix 5/10000 SIGSEGV per instance and ~2–8 rc=124 strandings per 4,600 iterations; the rc=124 class was root-caused to the healer poison TOCTOU below and eliminated) and the cluster ladder.
- **Stale Tier-1 Ownership Fields on Packed Release Paths (`fix(core)`, BUG-5)**: `rbipc_slot_release_packed()` skipped clearing `slot->state`, `slot->producer_pid`, `slot->consumer_pid`, and `slot->acquire_timestamp_ns` under a false "packed mode encodes state in the sequence word / omit redundant stores to unused Tier-1 fields" rationale — but the audit engine reads the Tier-1 fields regardless of descriptor format (`rbipc_audit_check_and_heal_ticket_hole_ex` re-reads `state`/`producer_pid` in its heal fallback, `rbipc_audit_recover_dead_producer_ex` keys on a dead `producer_pid` with **no grace period**, and lease revocation keys on `consumer_pid`/`acquire_timestamp_ns`). A packed-mode release therefore left `state=RESERVED` plus a stale (potentially later-dead) `producer_pid` visible to the next turn of the same slot: if that producer exited before the next producer marked the slot, `rbipc_audit_recover_dead_producer_ex` falsely poisoned a **valid future turn**, dropping a live message; stale consumer fields exposed recycled mid-write slots to `rbipc_audit_revoke_expired_leases`. Root-cause fix: every release path (`rbipc_slot_release_packed`, `rbipc_slot_release_ex`) and the packed batch-release loop in `rbipc_batch_release_slots_impl` now clear all Tier-1 ownership fields before the release-store on `sequence` publishes vacancy (ordering the clears before any observer can see the recycled turn), and `rbipc_pubsub_publish_slot` stores `slot->state` in packed mode too (a stale RESERVED from the publisher mark would otherwise persist across turns in packed rings). Regression test `test_slot_release_ownership_hygiene()` in `tests/core/test_unit_slot.c` asserts all four fields are cleared by both release paths. Gates: gcc+clang `clean all test`, gcc/clang `sanitize-all`, clang `tsan`, `clang-tidy`, `format-check`, Doxygen 0 warnings, ABI parity 107/107, `gitleaks` clean.
- **Torn Non-Atomic `uintr_peer_count` Updates Under Concurrent Set/Clear (LOW)**: `rbipc_uintr_set_waiter_bit()` / `rbipc_uintr_clear_waiter_bit()` (`src/sync/rbipc_uintr.c`) updated `hdr->uintr_peer_count` with a plain `atomic_store` of `rbipc_popcount_64(next)` computed from the thread-local `fetch_or` / `fetch_and` result — a torn non-atomic read-modify-write in which two concurrent peers could each publish a stale popcount derived from a lost mask update, leaving the count permanently inconsistent with `popcount(uintr_waiter_mask)`. Root-cause fix: delta-based atomic updates keyed on the observed bit transition — `atomic_fetch_add(…, 1, relaxed)` only when the arming thread's `fetch_or` transitioned the bit 0→1, and `atomic_fetch_sub(…, 1, relaxed)` only when the clearing thread's `fetch_and` transitioned it 1→0 — so exactly one counter delta is applied per mask transition and the invariant `uintr_peer_count == popcount(uintr_waiter_mask)` holds for any interleaving (both fields are zero-initialized together at ring creation in `rbipc_ring_init_header_defaults()`, and these two functions are the only mutators of the mask). The clear path keeps a non-zero guard before the decrement so the documented SHM-corruption immunity is preserved (a set bit with an already-zero count must not wrap the counter to `UINT32_MAX`; under the invariant the guard is unreachable because the count is ≥ 1 whenever a bit is armed). `uintr_peer_count` Doxygen in `include/rbipc.h` now documents the invariant. Regression test `test_uintr_waiter_count_concurrent_delta()` in `tests/sync/test_unit_uintr.c` runs 8 threads × 20,000 idempotent set/clear operations over all 64 overlapping peer bits with per-thread deterministic xorshift PRNGs and asserts the final count equals the popcount of the final mask (pure SHM atomic coordination, runs unconditionally on every host — no UINTR hardware gate).
- **Residual Shrink-TOCTOU on Attach → SIGBUS Local DoS (SEC-03, MEDIUM)**: `rbipc_attach_fd_ex()` fstat'ed the shared-memory fd only *before* mapping (`rbipc_ring_probe_and_validate_header()`), then mapped the control and data regions. Named POSIX shm objects cannot be file-sealed (`fcntl(2)` `F_ADD_SEALS` fails outside memfd backing), so a peer with write access to the object could `ftruncate(2)` it down between the pre-map size check and the `mmap(2)`; any later touch of the truncated tail pages raises SIGBUS and crashes the attaching process (local DoS; no memory unsafety). Root-cause fix: re-verify the size on the mapped state — added `rbipc_ring_check_shm_size(fd, total_shm_size)` in `src/core/rbipc_ring.c` and invoked it (a) post-map in `rbipc_attach_fd_ex()` after the live-header re-validation, unmap-both-regions + `RBIPC_ERR_INVAL` on shrink, and (b) post-map in `rbipc_ring_init_and_format_fd()` (create path), where the creator's own `ftruncate()` can be raced on unsealed named objects between `rbipc_shm_create_ex()` and the mapping. The check deliberately narrows but does not eliminate the race (a truncation after the re-check can still SIGBUS on a later page touch); fully closing it would require sealable backing (`memfd_create` + `F_SEAL_SHRINK`), which named `shm_open` objects do not provide — documented as an OS-level limitation rather than papered over. Anonymous memfd rings are unaffected after creation (`F_SEAL_SHRINK | F_SEAL_GROW` seals succeed) and CXL DAX devices are non-regular files (`S_ISREG` guard skips the check). Error code kept as `RBIPC_ERR_INVAL`, consistent with the pre-map size check and the rest of the attach error paths (no `RBIPC_ERR_IO` exists in the enum). Regression test `test_named_shm_shrink_rejection()` in `tests/core/test_unit_lifecycle.c` deterministically shrinks a named ring to the header size via a second `shm_open` descriptor and asserts attach returns `RBIPC_ERR_INVAL`; a deterministic unit test of the *post-map* check itself is not feasible (it requires racing `ftruncate` between the probe's `fstat` and the `mmap`, and both checks share the same threshold, so any pre-existing shrink is caught by the pre-map check first).
- **Post-Attach Re-Read of Live `hdr->capacity` Driving OOB Indexing (SEC-04, HIGH)**: In the Zero-Trust threat model an attached peer can rewrite any shared-memory byte including the control header (recomputing the CRC32C so the forgery passes `rbipc_header_is_valid()`). Three post-attach paths re-read the live `hdr->capacity` and used it to index arrays sized by the attach-time validated `ring->cached_capacity`, so a capacity inflated from e.g. 32 to 256 drove out-of-bounds reads — and out-of-bounds **writes** — past `slots[]` / `soa_seqs[]`: `rbipc_get_slot_stats()` (also published the attacker-controlled capacity in `out_slot_stats->capacity`), `rbipc_audit_revoke_expired_leases_ex()` (CAS on `slot->sequence` + field stamps past the array), and `rbipc_audit_recover_range()` via `rbipc_hdr_slot_idx()` masking with the live capacity (reached from the normal untrusted batch slow paths in `src/io/rbipc_batch.c`). Root-cause fix: added the capacity-parameterized `rbipc_hdr_slot_idx_cap(hdr, cap, ticket)` in `src/core/rbipc_internal.h` (existing `rbipc_hdr_slot_idx()` now delegates, keeping the freshly-initialized create path unchanged) and threaded the validated `ring->cached_capacity` through `rbipc_audit_recover_dead_producer_range_ex()` / `rbipc_audit_recover_dead_consumer_range_ex()` / `rbipc_audit_revoke_expired_leases_ex()` and all call sites, so array indexing never re-reads the live header field. Regression tests in `tests/core/test_unit_abi_v3.c` forge the live header to capacity 256 (consistent mask + recomputed CRC, accepted by `rbipc_header_is_valid()`) across plain / PACKED / SOA / TRUSTED|SOA|CACHE_REMAP modes and prove `rbipc_get_slot_stats()` reports the cached capacity, `rbipc_revoke_expired_leases()` still revokes the expired lease (1, late release → `RBIPC_ERR_TIMEOUT`), and both `*_range_ex` recovery helpers stay within `cached_capacity`.
- **C99 Portability of the Batch Test Suite (`2e1d4e1`)**: `tests/io/test_io_batch.c` included `<stdatomic.h>` directly and used the C11 `_Atomic` qualifier, breaking the C99 leg of every ISO C standards sweep in CI (GitHub Actions run `50029323908`, head `49feb34`: 8/13 jobs failed — GCC 12/13/14, Clang 17/18/19, Fedora GCC & Clang, Alpine/musl; `code-quality`, both C++ interop jobs, and both sanitizer jobs passed). Under `-std=c99` the `src/platform/cstd/rbipc_cstd.h` polyfill layer already defines `memory_order` / `atomic_*`, so the subsequent `<stdatomic.h>` include redeclared them (`redeclaration of enumerator 'memory_order_relaxed'`, `conflicting type qualifiers for 'atomic_bool'`, and macro-expansion errors at `rbipc_cstd.h:125`), while `-Wpedantic -Werror` rejected `_Atomic` (`ISO C99 does not support the '_Atomic' qualifier`). Removed the direct include and replaced all bare `_Atomic` usages with the layered `RBIPC_ATOMIC(T)` specifier, matching the rest of the code base; the C99 polyfill layer (`rbipc_cstd.h`) deliberately never includes `<stdatomic.h>`, so TUs must not include it either.
- **glibc 2.44 `_Generic` String-Macro Portability (`8aaaf53`)**: glibc >= 2.44 expands `strstr(3)` / `strchr(3)` / `memchr(3)` / `strrchr(3)` into C23 `_Generic` const-detection macros (`__glibc_const_generic`) whenever `_GNU_SOURCE` is defined — even under `-std=c99`, because `_GNU_SOURCE` forces `__GLIBC_USE(ISOC23)` — and Clang rejects the `_Generic` expansion at the user-code call site with `-Wc11-extensions` under `-Werror` (GCC tolerates the system-header expansion, masking the issue). Replaced all 12 `strstr` / `strchr` call sites across `tests/` and `benchmarks/` with portable ISO C99 helpers: `rbipc_test_contains()` in `tests/framework/rbipc_test.h` and `bench_str_contains()` / `bench_str_find_char()` in `benchmarks/bench_common.h` (`tests/audit/test_unit_error.c`, `tests/memory/test_unit_shm.c`, `benchmarks/bench_common.h`, `benchmarks/architecture/arch_hugepages.c`).
- **Pre-Push Hook Parallelization & SSH Idle SIGPIPE (`49feb34`)**: Parallelized `.githooks/pre-push` verification stages and prevented SSH idle `SIGPIPE` aborts during long-running remote verification, with a `Makefile` helper for hook-driven C-standard sweeps.
- **Stale Documentation Counts & Missing API Sections (Phase 18.4 docs synchronization)**: Corrected stale verification counts across `AGENTS.md` and `TODO.md` (`inspect_codebase.py` parity: 105/105 symbols, measured), `README.md` (test suite: 46/46 binaries, matching the `Makefile` `TEST_BINS` wildcard over `tests/*/*.c` excluding `tests/vendor/`), `ARCHITECTURE.md` ADR-1 (annotated 38/38-at-evaluation-time rows with the current 46/46 suite), and the `CHANGELOG.md` `[Unreleased]` sanitizer entry (46 tests). Annotated the `v3.0.0` release header (`100/100` exported symbols at release) with the honest expansion to `105/105` via the `[Unreleased]` additions to the same `LIBRBIPC_3.0` version node, without rewriting release history. Documented the five ergonomic batch/getter/DMA APIs from `a50d7ae` (`rbipc_commit_write_iovecs`, `rbipc_abort_write_batch`, `rbipc_read_release_rovecs`, `rbipc_get_capacity`, `rbipc_write_dma_nonblock`) in `ARCHITECTURE.md` §1/§5.2/§5.7, added §3.6 documenting the deliberate one-way MPK read latch (`rbipc_mpk_allow_read` clears only the PKRU AD bit, WD stays set; no `deny_read` by design; zero-copy isolated reads require the window to outlive the call), added §5.7 for the Intel DSA DMA offload family, and relabeled stale "ABI v2" comments describing ABI v3 behavior (`include/rbipc.h` Line 9 lifecycle comment and `rbipc_ring_is_soa` brief; `src/io/rbipc_simd.h`/`rbipc_simd.c` SoA scanner banners). Historical count records in `ROADMAP.md` phase entries were left untouched (they were true when recorded).

## [3.0.0] - 2026-12-15

> **Breaking ABI / Wire-Protocol Release**: `v3.0.0` upgrades the shared-memory wire protocol from ABI v2 to **ABI v3** (`RBIPC_VERSION = 3`, 12-cache-line control header `12 * RBIPC_CACHE_LINE` = 768 B on 64 B hosts / 1,536 B on 128 B hosts) and bumps the shared library SONAME to **`librbipc.so.3`** (`LIBRBIPC_3.0`, **100/100** exported symbols at release; expanded to **105/105** by the `[Unreleased]` ergonomic batch/getter/DMA additions to the same `LIBRBIPC_3.0` version node). Processes attaching to the same live shared-memory ring must all use `librbipc >= 3.0.0`.

### [3.0.0] - Breaking Changes

- **SHM Wire Protocol ABI v3 (`48c4c92`)**:
  - Upgraded `RBIPC_VERSION` from `2` to `3` and replaced `src/abi/rbipc_abi_v2.h` with `src/abi/rbipc_abi_v3.h`.
  - Expanded `rbipc_shm_header_t` from 11 to **12 cache lines** (`12 * RBIPC_CACHE_LINE`), adding dedicated Cache Line 11 fields: `eventfd_signaled`, `active_help_requests`, `uintr_waiter_mask`, and `uintr_peer_count`.
  - Removed legacy bit-30 overloading (`RBIPC_EVENTFD_SIGNALED_BIT` / `RBIPC_EVENTFD_COUNT_MASK`) from `hdr->eventfd_waiters` and removed legacy `help_slots[0].reserved0` overloading from `src/core/rbipc_waitfree.c`.
  - Bumped library SONAME from `librbipc.so.2` to `librbipc.so.3` and version script node from `LIBRBIPC_2.0` to `LIBRBIPC_3.0`.

### [3.0.0] - Added

- **SCQ `Cache_Remap` Index Permutation (`1c8a369`, `9fa3036`)**:
  - Added `RBIPC_FLAG_CACHE_REMAP` (`0x2000U`, alias `RBIPC_MODE_CACHE_REMAP`) and public API `rbipc_ring_is_cache_remapped()` (100th exported symbol in `LIBRBIPC_3.0`).
  - Implemented bijective bit-rotation slot remapping (`rbipc_ring_slot_idx` / `rbipc_hdr_slot_idx`) across single-slot I/O, batch I/O, PubSub, wait-free helping, and crash/lease auditing so consecutive tickets map to disjoint cache lines in `soa_seqs` for all power-of-two capacities `>= 2 * (RBIPC_CACHE_LINE / 8)`.
- **Linux Intel UINTR (`SENDUIPI` / `UITT`) Syscalls & Waiter-Mask Coordination (`ea09682`)**:
  - Implemented live CPUID Leaf 7 EDX[5] + kernel syscall (`__NR_uintr_register_handler` .. `__NR_uintr_wait`) probing with cached process-wide state in `src/sync/rbipc_uintr.c`.
  - Added UITT sender/receiver lifecycle wrappers (`rbipc_uintr_register_receiver`, `rbipc_uintr_unregister_receiver`, `rbipc_uintr_register_sender`, `rbipc_uintr_unregister_sender`), ABI v3 SHM waiter-mask coordination (`rbipc_uintr_set_waiter_bit`, `rbipc_uintr_clear_waiter_bit`, `rbipc_uintr_get_waiter_mask`), and verified-only Ring 3 `SENDUIPI` delivery.
- **Tests, Tools & Benchmarks (`f08f53e`)**:
  - Added ThrowTheSwitch Unity test suite `tests/core/test_unit_abi_v3.c` covering Line 11 isolation, `Cache_Remap` bijectivity & disjoint cache-line proof, single-slot/batch/PubSub/wait-free/lease-revocation, and 2P-2C MPMC stress.
  - Added `is_cache_remapped` reporting to `tools/rbipc_stat` (JSON, Prometheus, human output) and `--remap` flag to `benchmarks/bench_librbipc_isolated`.

## [2.1.0] - 2026-12-15

> **Compatibility Note**: Public C ABI (`LIBRBIPC_2.0`, SONAME `librbipc.so.2`, 99/99 exported symbols, `RBIPC_VERSION = 2`) is 100% source- and binary-compatible with `v2.0.0`. Because `header_crc` now folds compile-time `RBIPC_CACHE_LINE` (rejecting mismatched-geometry peers) and `RBIPC_FLAG_SOA` appends `soa_lens`, all processes attaching to the same live shared-memory ring should run `librbipc >= 2.1.0`.

### [2.1.0] - Added

- **Multi-TU Coverage Aggregation & >80% Native Coverage (`ce02d0c`, `63eb7a1`, `6c0a00a`, `5b23ab7`)**: Fixed `Makefile` (`gcov -b -l`) and `scripts/coverage_summary.py` to merge inline header coverage across all translation units without overwriting, added `tests/core/test_unit_deep_paths.c` (lifting native x86-64 AVX2 coverage from **74.04% → 80.07%**), and documented the residual hardware/OS coverage ceiling in `ARCHITECTURE.md` §7.13.

- **Phase 15 Comprehensive Test Suite Overhaul & ThrowTheSwitch Unity v2.6.1 (`f01c42f`..`4ac56bd`)**:
  - **Official ThrowTheSwitch Unity v2.6.1 (Dev-Only Vendored Dependency)**: Vendored MIT-licensed Unity v2.6.1 into `tests/vendor/unity/` (archived into `build/vendor/libunity.a` for selective test linking, keeping `librbipc.so`/`librbipc.a` 100% zero-dependency) with `tests/framework/rbipc_test.h` providing `TEST_ASSERT_RC` (`rbipc_strerror()` diagnostics) and SHM/timing helpers.
  - **5 Exhaustive Unit, Integration & E2E Suites**: Added `test_unit_core_exhaustive.c`, `test_unit_io_exhaustive.c`, `test_unit_memory_exhaustive.c`, `test_unit_sync_ipc_audit_exhaustive.c`, and `test_e2e_comprehensive_matrix.c` (lifting total `gcov` line coverage from **74.04% → 78.55%**, with `rbipc_batch.c` +14.7%, `rbipc_hardware.c` +19.5%, and `rbipc_uring.c` +21.2%).
  - **Direct Root-Cause Fixes Uncovered by Exhaustive Testing**: Validated `role_flags` before `shm_open()` in `rbipc_attach_ex()` (`src/core/rbipc_ring.c`), enforced `max_count <= RBIPC_IPC_MAX_FDS` in `rbipc_ipc_recv_fds()` (`src/ipc/rbipc_ipc.c`), and added TSan-tracked release/acquire atomics in `src/io/rbipc_batch.c` & `src/io/rbipc_simd.c` (`7d65d57`, 0 TSan races across 44/44 binaries).
  - **Agent Governance**: Added the mandatory retroactive & forward **No Workarounds — Only Real, Direct Solutions** rule to `AGENTS.md` and `.agents/skills/librbipc-dev/SKILL.md` (`7112ec6`).
- **Phase 14 Post-Audit Parity, Probe Centralization & Docs Sync (`6674637`, `c7ffd8d`, `3af452a`)**:
  - **FAA Batch Wait-Path Parity (`6674637`)**: Added `RBIPC_FLAG_WAIT_FREE` cooperative helping and Tier 1 hardware monitor-wait (`WAITPKG`/`WFET`, respecting `RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS` / `RBIPC_HW_WAIT_TIMEOUT_NS`) to the unbounded FAA write-batch fast path in `src/io/rbipc_batch.c`, and re-anchored `wait_t` after partial spin progress.
  - **Dead Handle Shadow Cleanup, Probe Centralization & TLS Shadow Tests (`c7ffd8d`)**: Removed the unused cache-line-aligned `cached_read_ticket`/`cached_write_ticket` fields from `struct rbipc_ring` (saving 128 B / 256 B per handle), centralized `rbipc_cpu_has_waitpkg()` / `rbipc_cpu_has_wfxt()` onto process-wide `RBIPC_INTERNAL` atomic caches in `src/platform/hw/rbipc_hardware.c` (closing `INC-08`), and added monotonic `handle_id` + 4-slot ABA-free TLS shadow eviction coverage in `tests/core/test_unit_abi_geometry.c`.
- **Phase 13 SLURM Hardware & Benchmark Harness Remediation (`46463ca`, `fee1e86`, `1492e9c`, `834c184`, `35d14c2`)**:
  - **Thread-Local FastForward Shadow Bounds (`fee1e86`)**: Added a process-unique monotonic `handle_id` in `struct rbipc_ring` and a 4-slot ABA-free `RBIPC_THREAD_LOCAL` shadow cache (`rbipc_io_tls_shadow()`), eliminating false sharing on `cached_read_ticket`/`cached_write_ticket` when multiple threads share one ring handle.
  - **Warmed-Up Spin Calibration & Tuned `ADAPTIVE` `UMWAIT` Window (`1492e9c`)**: Warmed up `rbipc_detect_spin_count()` (64 `PAUSE`s prior to 256-iter probe, `1,000 ns` target, `[32, 256]` clamp) so `powersave`-governor CPUs no longer under-calibrate to 16; shortened `RBIPC_WAIT_ADAPTIVE` `UMWAIT` (`C0.1`) timeout to `2 us` (`RBIPC_HW_WAIT_ADAPTIVE_TIMEOUT_NS`) while keeping `5 us` for `RBIPC_WAIT_HW_MONITOR` (`C0.2`).
  - **Isolated Benchmark Harness Fixes (`834c184`)**: Unified `benchmarks/bench_librbipc_isolated.c` MPMC workers to execute true Batch-32 (`rbipc_reserve_write_batch` / `rbipc_read_acquire_batch`) under `--batch --mpmc`, added per-thread attached handles (`rbipc_attach_ex`), `--pin` 1-to-1 affinity onto `sched_getaffinity` CPUs, `--hw-monitor`, and automatic 10k-op warmup for `iters >= 100k` (lifting 2P-2C Batch-32 `[TRUSTED][PACKED][SOA]` to **167.97 Mops/s** and 4P-4C to **162.84 Mops/s** on 8 pinned P-cores of an Intel Core i9-14900).
- **Phase 12 Deep Audit Remediation (`4f39500`, `7bbed6e`, `583559b`, `a4d8a87`, `163d130`, `81a74ee`)**:
  - **Security Hardening**: Bounds-checked SHM payload lengths against `cached_slot_size` across single-slot, batch, PubSub, and wait-free helper paths; closed `rbipc_attach_fd_ex()` probe-to-map TOCTOU with `capacity_mask == capacity - 1` and `fstat` size validation; replaced hot-path SHM `hdr->slot_size`/`hdr->capacity` reads with cached locals; added `rbipc_mpk_allow_read()` for pre-existing sibling threads on isolated rings; rejected `"/."` and `"/.."` POSIX SHM names.
  - **Concurrency & Correctness**: Eliminated wait-free mutual recursion & MPK depth corruption via `rbipc_commit_write_nohelp()` + thread-local reentrancy guard; added `seq_cst` Store-Load fence in `rbipc_reactor_signal()`; hardened `rbipc_slot_poison()` and dead-consumer/lease recovery against two-word ABA clobbers; added ARM64 seqlock store-store and Tier 1 packed+SoA release barriers; clamped packed `iovecs[i].max_len` to `RBIPC_PACKED_MAX_LEN`; wired untrusted packed batch PID/lease tracking and trusted unpacked `UINT32_MAX` abort poison sentinel; fixed Doxygen 1.18 `qindex` links in `scripts/postprocess_docs.py` and added `test-abi-geometry` to CI.
  - **Empirically Justified Optimizations**: Replaced 10-instruction scalar loads in `rbipc_simd_scan_soa_avx2`/`avx512` with single `_mm256_loadu_si256`/`_mm512_loadu_si512` (TSan-guarded); gated ARM64 `dmb ish` acquire fence on `avail > 0`; added bounded FAA fast path for unbounded `rbipc_reserve_write_batch_timeout()` (+10.9% on 4P-4C Batch-32 `[TRUSTED][PACKED][SOA]` on 24-core i9-14900); added 1-load wCQ fast-path skip via `help_slots[0].reserved0`; upgraded WAITPKG TSC deadline to kHz precision (`rbipc_tsc_freq_khz()`).
- **NAPI-style edge-coalesced `eventfd` reactor signaling** (`08376d9`): bit 30
  of `hdr->eventfd_waiters` (`RBIPC_EVENTFD_SIGNALED_BIT = 1U << 30U`, zero ABI v2 geometry
  change) coalesces burst commits/releases to a single `write(eventfd)` syscall
  until `rbipc_eventfd_drain()` re-arms the latch with `memory_order_seq_cst`;
  direct inline spin-wait loops in `src/io/rbipc_io.c` eliminate indirect
  predicate calls per `PAUSE`.
- **Layered abstraction directory hierarchy** (`66bdb05`): organized `src/` into
  `src/platform/cstd/`, `src/platform/arch/` (`x86`, `arm64`, `generic`),
  `src/platform/hw/`, and `src/abi/` (`rbipc_abi.h`, `rbipc_abi_v2.h`), with
  unified `INCLUDE_FLAGS` and `make format-check` in `Makefile`.
- **Early-exit-safe RAII lexical scope guards** (`b711672`): added
  `src/platform/cstd/rbipc_scope.h` (`RBIPC_SCOPE_GUARD`, `RBIPC_ERRNO_SCOPE`,
  `RBIPC_FD_GUARD`), `RBIPC_MPK_WRITE_SCOPE(ring)` in `src/memory/rbipc_mpk.h`,
  unit test `tests/platform/test_unit_scope.c`, and LLVM 23 `.clang-format`
  (`ForEachMacros`, `MaxEmptyLinesToKeep: 1`) + Fedora LLVM 23 CI `code-quality`.
- **Threading & Concurrency ADR** (`ARCHITECTURE.md` §7.12): empirically
  evaluated POSIX `<pthread.h>`, ISO C11/C23 `<threads.h>` (`exp/threads-c11`,
  documenting GCC 16 & Clang 23 TSan SEGV exit 66 on glibc `thrd_create`), and
  direct `clone(2)+futex(2)` (`exp/threads-clone-futex`).
- **Doxygen 1.18 zero-warning parity** (`d03a64b`): resolved all 19 Doxygen
  warnings across headers and internal modules.
- Contiguous cache-line-aligned `_Atomic uint32_t soa_lens[capacity]` array
  immediately following `soa_seqs[capacity]` for zero-slot-touch unpacked SoA
  (`RBIPC_FLAG_SOA | RBIPC_FLAG_TRUSTED`).
- ABI v2 SoA reporting (`is_soa`) in `tools/rbipc_stat` (JSON, Prometheus, and
  human output) and `--soa` mode in `benchmarks/bench_librbipc_isolated`.
- Workspace Antigravity customizations (`AGENTS.md`,
  `.agents/skills/librbipc-dev/SKILL.md`, `.agents/hooks.json`) and hardened
  `.githooks/pre-commit` and `.githooks/pre-push`.
- Layered ISO C standard compatibility (`C2y/C26 → C23 → C11/C17 → C99`):
  - `Makefile` automatically selects the latest standard supported by `$(CC)`
    (`-std=c2y → -std=c23 → -std=c2x → -std=c17 → -std=c11 → -std=c99`) and adds
    `make test-cstd-matrix` (plus CI C99/C11 verification).
  - Full ISO C23/C2y adoption: `nullptr` (1,001 tokens), `[[nodiscard]]` /
    `[[maybe_unused]]` / `[[noreturn]]`, `thread_local`, `alignas`/`alignof`,
    `{}` zero-initializers, unnamed parameters (N2510), fixed-underlying-type
    `enum : uint32_t` (N3029), `<stdbit.h>`, and `<stdckdint.h>`.
  - Full ISO C99 & C11/C17 layering (`RBIPC_ATOMIC(T)` + C99 `__atomic_*`
    `<stdatomic.h>` parity, `RBIPC_ZERO_INIT`, `RBIPC_THREAD_LOCAL`,
    `RBIPC_ENUM_TYPE(T)`, `RBIPC_UNUSED_PARAM(T, name)`), verified 37/37 across
    GCC (`c99`/`c11`/`c17`/`c23`) and Clang (`c99`/`c11`/`c23`/`c2y`) with
    `-Wall -Wextra -Wpedantic -Werror`.
- Multi-compiler & multi-libc CI/Docker verification matrix:
  - GitHub Actions (`.github/workflows/ci.yml`): pinned to `ubuntu-24.04` (with
    `clang-format-19`/`clang-tidy-19`), `compiler-cstd-matrix` across GCC
    12/13/14 and Clang 17/18/19 (sweeping C99/C11/C17/C23/C2y + ABI parity +
    install/pkg-config), `musl-alpine` (Alpine Linux musl libc × GCC C99–C2y &
    Clang C99–C23), `fedora-c2y` (Fedora bleeding-edge GCC 16 C99–C2y & Clang 23
    C11–C2y exercising `<stdcountof.h>` and N3353), `cpp-header-compat`
    (`-std=gnu99` namespace cleanliness + `g++`/`clang++` C++11–C++23),
    `sanitizers` (ASan/UBSan + TSan on both GCC and Clang), and `code-quality`.
  - Docker environments: multi-compiler `Dockerfile` (`make docker-matrix`),
    `Dockerfile.musl` (`make docker-musl`), `Dockerfile.fedora`
    (`make docker-fedora`), compiler-probed `LTO_FLAGS`, and version-matched
    `gcc-ar-<ver>` / `llvm-ar-<ver>` LTO archive resolution in `Makefile`.
- Namespace-clean public header (`include/rbipc.h`), feature-based C23 core
  detection (fixing provisional `-std=c2x` on GCC 12 and Clang 17), internal
  `src/platform/rbipc_cstd.h` polyfill layer, C2y `<stdcountof.h>`
  (`RBIPC_COUNTOF`), C23 `unreachable()` (`RBIPC_UNREACHABLE`), POSIX symbolic
  mode constants (C2y N3353), deterministic ABI-stable `RBIPC_CACHE_LINE`
  (removing unstable `__GCC_DESTRUCTIVE_SIZE` and folding `RBIPC_CACHE_LINE`
  into `header_crc` so `rbipc_attach()` rejects mismatched-geometry peers even
  on single-page rings), and bounds-checked `rbipc_cmsg_nxthdr()` for
  musl/Clang `-Wsign-compare`.
- Opt-in Docker target `make docker-cpp-compat` for `extern "C"` C++20 header
  verification, keeping the repository and default `make test` strictly C-only.
- 1-to-1 `scripts/librbipc.sym` version-script parity check in
  `scripts/inspect_codebase.py`.

### [2.1.0] - Fixed

- **Core, I/O & Audit**: Synchronized `soa_seqs[idx]` across all Zero-Trust
  audit/crash-recovery/lease-revocation paths; fixed `rbipc_read_acquire_batch_timeout`
  SoA scanner mismatch; guarded `rbipc_read_release` SoA/CXL/wake on successful
  lease release; reloaded stale tickets on `avail == 0` in batch write/read
  loops; wrapped `WAIT_FREE | ISOLATED` payload copies in MPK allow/deny;
  fixed `rbipc_get_slot_stats()` for `TRUSTED | SOA` rings and
  `rbipc_audit_check_and_heal_ticket_hole()` for live packed producers;
  fixed `rbipc_io_pred_slot_ready()` shutdown spin livelock by checking
  `rbipc_ring_is_drained_on_shutdown()`;
  unified `rbipc_ring_alloc_handle()` error propagation, HugeTLB fallback,
  and DSA `/dev/dsa/wq*` enumeration.
- **Sync & Futex**: Added missing Dekker `rbipc_sync_fast_wake_fence()` in
  `rbipc_sync_dispatch_wake()`; closed pre-scan `futex_seq` TOCTOU window via
  `rbipc_sync_wait_registered_val_or_shutdown()`; mapped `-EINTR` to `RBIPC_OK`
  and raw errnos to `RBIPC_ERR_SYS` (eliminating `-EINTR == RBIPC_ERR_FULL`
  collision); fixed ARM64 32-bit `LDAXR` alignment + `sevl; wfe`; fixed
  `rbipc_futex_has_waitv()` seccomp `EPERM` handling and saturating deadline
  arithmetic.
- **Platform & Memory**: Added `"memory"` clobber to `rdpkru`/`wrpkru`;
  fixed MPK `mseal` pkey aliasing, multi-threaded `AD` bit clearing, and musl
  portability; eliminated strict-aliasing UB and big-endian corruption in
  CRC32C; fixed HugeTLB double-mapping alignment in `rbipc_vmem_map_double()`.
- **IPC & PubSub**: Fixed wrap-around `rbipc_publish_abort()` deadlock,
  seqlock pre-write invalidation for `rbipc_sub_validate()`/`rbipc_sub_read_copy()`,
  NULL-argument hang in `rbipc_sub_read()`, SoA/CXL PubSub support, and
  `SCM_RIGHTS` `MSG_CTRUNC` FD leak.
- **Build, CI, Tools & Docs**: Switched GCC LTO to `-flto=auto`; kept the
  repository strictly C-only (moved `extern "C"` C++ header verification to
  `make docker-cpp-compat`); removed dead functions/macros/scripts (413 lines
  in `src/`, `FUTEX_WAKE_OP`, legacy hardware/audit/slot wrappers, unused
  benchmark scripts); replaced deprecated `usleep()`/`strcpy()`/`rand()` in
  tests and `bc` in `Makefile`; fixed `rbipc_telemetry_stress` error-path leaks
  and `PRIu64` formatting; added `benchmarks/` to CI `clang-format` gate;
  fixed `valgrind`/`docs`/`format` exit-code masking and non-destructive
  `make changelog`; fixed `arch_hugepages` `madvise` corruption and MPMC
  benchmark `lcm` deadlocks; reconciled `README.md`, `ARCHITECTURE.md`,
  `BENCHMARKS.md`, and `PROFILING_ANALYSIS.md`.

## [2.0.0] - 2026-12-12

### [2.0.0] - Breaking Changes (ABI v2 / SONAME `librbipc.so.2`)

- Bumped shared-memory protocol version `RBIPC_VERSION` from `1` to `2` and
  ELF symbol version from `LIBRBIPC_1.0` to `LIBRBIPC_2.0` (`SONAME`
  `librbipc.so.2`).
- Reorganized `rbipc_shm_header_t`: separated hot `write_ticket` and
  `read_ticket` by `2 * RBIPC_CACHE_LINE` (128 B on x86-64/ARM64) to prevent
  L2 spatial-prefetcher false sharing, and compacted the 5 cold/read-mostly
  lifecycle fields (`shutdown_flag`, `active_producers`, `active_consumers`,
  `eventfd_waiters`, `lease_timeout_ns`) onto a single cache line (improving
  B-Queue batch-32 throughput to 89.59 Mops/s / 11.16 ns/op).

### [2.0.0] - Added

- Opt-in Data-Oriented Structure-of-Arrays mode (`RBIPC_FLAG_SOA` /
  `RBIPC_MODE_SOA`, `rbipc_ring_is_soa()`): allocates a contiguous 8-byte
  `_Atomic uint64_t` sequence array (8 sequences per 64 B cache line) for
  single-instruction AVX2 (`_mm256_loadu_si256`), AVX-512
  (`_mm512_loadu_si512`), and ARM64 NEON (`vld1q_u64`) batch scanning.
- `rbipc_uring_create_ex()` and `rbipc_uring_ring_info_t` exposing kernel
  SQ/CQ mmap offsets for real `io_uring` submission/completion ring mapping.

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

[Unreleased]: https://github.com/Seintian/librbipc/compare/v3.0.0...HEAD
[3.0.0]: https://github.com/Seintian/librbipc/compare/v2.0.0...v3.0.0
[2.1.0]: https://github.com/Seintian/librbipc/compare/v2.0.0...v2.1.0
[2.0.0]: https://github.com/Seintian/librbipc/releases/tag/v2.0.0
[1.2.0]: https://github.com/Seintian/librbipc/releases/tag/v1.2.0
[1.1.0]: https://github.com/Seintian/librbipc/releases/tag/v1.1.0
[1.0.0]: https://github.com/Seintian/librbipc/releases/tag/v1.0.0

# SLURM ADR-1 Threading-Study Harness (Phase 18.6)

Operational runbook for the **preparation-only** cluster harness that collects
the missing multi-core empirical throughput/latency evidence for
`ARCHITECTURE.md` §7.12 **ADR-1** (threading & concurrency runtime evaluation),
comparing the two preserved experimental branches:

| Branch | Pinned commit | Threading model |
| :--- | :--- | :--- |
| `exp/threads-c11` | `cfe412b` | ISO C11 `<threads.h>` (`thrd_create`) |
| `exp/threads-clone-futex` | `e197df1` | Direct `clone(2)` + `futex(2)` |

`main` deliberately contains **0 `pthread_*` calls in `src/`** (ADR-1 verdict);
the harnesses/tools/benchmarks keep POSIX threads, so the benchmark binary
itself is identical on all three trees and only the library threading runtime
differs between the two branches.

> **STATUS: harness delivered — EXECUTION PENDING.** The cluster run itself is
> **off-hours-gated and requires the user**; nothing in this directory executes
> anything against the cluster by itself. See "Off-hours policy" below.

---

## 1. Prerequisites

On the frontend (operator machine / login node):

- SSH key access to the cluster login node.
- `git`, `ssh`, `scp`, `tar`, and (for quota capture) `quota` in `PATH`.
- A checkout of this repository containing both `exp/threads-*` branches
  (the wrapper verifies the pinned SHAs `cfe412b` / `e197df1` before bundling).

On the compute nodes (checked by the job script and reported in the logs):

- `git`, `gcc`, `make`, `nproc`, and ideally `lscpu` + `quota`.
- `taskset` (optional) — the in-job CPU warmup pins one burner per allocated
  CPU when it is present, and runs unpinned burners otherwise.
- Write access to `${TMPDIR:-/tmp}` (node-local or shared scratch) and to
  `/dev/shm` (the isolated harness creates the `/rbench_isolated` named ring).
- **No GPUs required** for this study.

## 2. Cluster endpoint — ENVIRONMENT VARIABLE ONLY (SECURITY)

The endpoint is supplied **exclusively** through the environment variable:

```sh
export LIBRBIPC_SLURM_HOST="<cluster-login-host>"   # value NEVER committed
```

- Every `ssh` / `scp` / `srun` / `sbatch` invocation in
  `threads_adr1_collect.sh` dereferences `"$LIBRBIPC_SLURM_HOST"` — there is no
  literal hostname, username, IP, or credential anywhere in this directory.
- `threads_adr1_collect.sh` aborts (exit 2) if the variable is unset/empty.
- **Never commit the value.** `.gitignore` cannot protect an environment value
  — the only defense is that it never appears in any tracked file. Before every
  commit verify:

  ```sh
  git grep -n 'LIBRBIPC_SLURM_HOST='   # must only match env reads/guards
  gitleaks protect --staged            # (run by the standard audit gate)
  grep -rniE 'slurm\.|@[a-z]+\.|ssh [^$"]*[a-z0-9]+@[a-z0-9]' scripts/slurm/ Makefile
  ```

  The last grep must only match `user@host`-shaped patterns that reference the
  environment variable, never a literal endpoint.

## 3. Off-hours policy

Cluster execution (builds + benchmark matrix on compute nodes) is permitted
**off hours only** (per `AGENTS.md` and ROADMAP item 18.6). The wrapper prints
a warning when invoked Mon–Fri 08:00–18:00 local time; it reminds but does not
enforce — **the operator is responsible for scheduling**. GPUs are not needed;
a plain CPU allocation covering the largest requested topology (8P-8C → 16
cores, `LIBRBIPC_ADR1_CPUS=16` by default) is sufficient.

## 4. Quota protocol (strict GB/inode `$HOME` quota)

`$HOME` on the cluster is strictly quotaed — **nothing is ever built, staged,
or written there** by this harness:

1. The wrapper captures `quota -v` on the login node **before** the session
   (`quota_before.txt`).
2. The job captures `quota -v` on the compute node before and after the run
   (`quota_before.txt` / `quota_after.txt` inside the tarball).
3. The wrapper captures `quota -v` **after** the session
   (`quota_after.txt`) and prints the delta reminder: the cluster-account
   delta must be ~0 B / 0 inodes.
4. If `quota(1)` is unavailable on a node, a marker line is recorded instead of
   silently skipping the gate.

## 5. Staging & cleanup protocol

| Location | Path | Lifetime |
| :--- | :--- | :--- |
| Frontend local temp | `${TMPDIR:-/tmp}/librbipc-adr1-collect.XXXXXX` (bundle, fetched tarball) | removed by wrapper `EXIT/INT/TERM` trap |
| Login node | `${LIBRBIPC_ADR1_REMOTE_STAGE:-${TMPDIR:-/tmp}/librbipc-adr1-stage}` (bundle, job script, tarball) | removed by the wrapper after the results are fetched (`rm -rf`, verified: `ls -A "${TMPDIR:-/tmp}" | grep -c librbipc-adr1` must print `0`) |
| Compute node | `${TMPDIR:-/tmp}/librbipc-adr1.XXXXXX` (`mktemp -d`: repo clone, both work trees, builds, results) | removed by the job's `EXIT/INT/TERM` trap **even on failure**; the streamed log must contain `CLEANUP_OK` |
| Compute node `/dev/shm` | `/rbench_isolated` | `rm -f` in the job's cleanup trap |

If `${TMPDIR:-/tmp}` is **node-local** on your cluster, set
`LIBRBIPC_ADR1_REMOTE_STAGE` (and, if needed, `LIBRBIPC_ADR1_RESULTS`) to a
path on the **shared scratch filesystem** so compute nodes can read the bundle
and write the tarball. The job script refuses a `LIBRBIPC_ADR1_RESULTS` under
`$HOME` and never writes into a repository working tree.

## 6. Usage

```sh
# Dry run (no ssh/scp/srun/sbatch/bundle; prints planned commands):
LIBRBIPC_SLURM_HOST= bash scripts/slurm/threads_adr1_collect.sh --dry-run   # exits 2: unset-guard
export LIBRBIPC_SLURM_HOST="<cluster-login-host>"
bash scripts/slurm/threads_adr1_collect.sh --dry-run                       # prints the plan

# Streaming submission (default): srun on a compute node, live logs,
# quota-after + cleanup verification immediately afterwards:
make slurm-adr1

# Asynchronous submission: sbatch; prints the job id and follow-up commands:
bash scripts/slurm/threads_adr1_collect.sh --mode sbatch

# Login-node smoke test (tiny matrix only — NEVER the real run):
LIBRBIPC_ADR1_ITERS=100000 LIBRBIPC_ADR1_TOPOS="1x1" \
  bash scripts/slurm/threads_adr1_collect.sh --mode direct
```

Useful environment knobs (all optional, forwarded to the job):

| Variable | Default | Meaning |
| :--- | :--- | :--- |
| `LIBRBIPC_SLURM_HOST` | — (required) | Cluster login endpoint. **Never commit.** |
| `LIBRBIPC_ADR1_ITERS` | `1000000` | Iterations per config (conservative default ≈ 5 ms/config at published throughputs; raise for production datasets). |
| `LIBRBIPC_ADR1_CC` | `gcc` | Compiler (`make CC=...`). |
| `LIBRBIPC_ADR1_POLICIES` | `adaptive` | Wait-policy sweep: space-separated `adaptive zero-spin hw-monitor`. |
| `LIBRBIPC_ADR1_TOPOS` | `1x1 2x2 4x4 8x8` | MPMC topologies; configs exceeding the allocated core count are skipped and logged. |
| `LIBRBIPC_ADR1_EXTRA_FLAGS` | — | Extra flags per run, e.g. `"--trusted --packed --soa"` for tier sweeps, `--remap` for `Cache_Remap`. |
| `LIBRBIPC_ADR1_WARMUP_MS` | `2000` | In-job CPU warmup duration in milliseconds before the matrix (minimum clamps to `100`). See §7.1. |
| `LIBRBIPC_ADR1_REPS` | `3` | Repetitions per (branch, mode, policy, topo) config; median/min/max throughput reported per config (minimum clamps to `1`). See §7.1. |
| `LIBRBIPC_ADR1_CPUS` | `16` | `srun`/`sbatch` `-c` value (covers 8P-8C). |
| `LIBRBIPC_ADR1_TIMELIMIT` | `01:00:00` | `-t` value. |
| `LIBRBIPC_ADR1_PARTITION` | — | `-p` value. |
| `LIBRBIPC_ADR1_SRUN_ARGS` | — | Extra whitespace-separated `srun`/`sbatch` arguments. |
| `LIBRBIPC_ADR1_REMOTE_STAGE` | `${TMPDIR:-/tmp}/librbipc-adr1-stage` | Login-node staging dir (shared scratch if `/tmp` is node-local). |
| `LIBRBIPC_ADR1_RESULTS` | `<remote-stage>/librbipc-adr1-results-<ts>.tar.gz` | Results tarball path (shared storage, **never `$HOME`**, never inside a repo). |

## 7. Benchmark matrix (mapping to TODO.md §1 / ADR-1)

Per branch (`threads-c11` @ `cfe412b`, `clone-futex` @ `e197df1`), built with
`make CC=gcc clean all` inside its own detached work tree:

- **Modes** (`bin/bench_librbipc_isolated`, ring capacity 2,048 slots, batch
  size 32, warmup auto):
  - `--ptr` — 8-byte pointer/scalar exchange (Ptr-8B),
  - `--copy` — 64-byte payload `memcpy` (Copy-64B),
  - `--batch` — B-queue vector batch, 32 items (Batch-32).
- **Topologies**: `--mpmc P C` for `1x1, 2x2, 4x4, 8x8` (1P-1C … 8P-8C), i.e.
  uncontended through heavy MPMC contention.
- **Affinity**: `--pin` (workers pinned over the SLURM-affinity CPU set) —
  exercises the affinity-control dimension TODO.md §1 asks about.
- **Wait policy**: `--adaptive` by default (matches the published v3 matrix
  baselines); `LIBRBIPC_ADR1_POLICIES="adaptive zero-spin"` extends the sweep.
- **Result**: throughput (Mops/s) + mean latency (ns/op) per config, in both
  the streamed log and one per-repetition JSON snapshot
  (`<mode>_<policy>_<P>x<C>_r<K>.json`); per-config median/min/max throughput
  rows are appended to `results/<branch>/SUMMARY.tsv` (TAB-separated:
  `branch mode policy topo reps median_mops min_mops max_mops`).

### 7.1 Determinism protocol

The job implements the determinism requirements of
`BENCHMARKS.md` §2.3 (Benchmark Environment, Determinism & Reproducibility
Protocol) on the compute node:

1. **In-job CPU warmup before the matrix.** After both branches are built and
   before the first timed run, the job spawns one pure-bash busy-spin burner
   per allocated CPU (pinned with `taskset -c` when available), keeps them
   running for `LIBRBIPC_ADR1_WARMUP_MS` (default `2000`, minimum `100`), then
   kills and reaps them. This drives the cpufreq governor to its steady
   high-P-state so the first (timed) runs are not measured on idle-down clocks.
   The `scaling_cur_freq` minimum before and maximum after the warmup (kHz →
   integer MHz) are recorded as `freq_warmup_before_mhz_min` /
   `freq_warmup_after_mhz_max` in **each** branch's `build_context.txt`.
2. **≥ 3 repetitions with median reporting.** Every
   (branch, mode, policy, topo) config runs `LIBRBIPC_ADR1_REPS` times
   (default `3`, minimum `1`); each rep is captured separately
   (`<mode>_<policy>_<P>x<C>_r<K>.log` + `_r<K>.json`). The job extracts
   `throughput_mops` from each rep JSON (plain sed/awk — no python/jq assumed
   on nodes), computes median/min/max, appends one row per config to
   `results/<branch>/SUMMARY.tsv`, and logs
   `result <key> <mode> <policy> <P>P-<C>C: median=<m> Mops/s over <reps> runs (min=<a>, max=<b>)`.
   A config whose reps do not all succeed gets **no** summary row (partial
   data is never median-reported); the per-rep artifacts remain in the
   tarball. **Published tables must quote the median**, with min/max as the
   observed spread.
3. **Controlled allocation strongly recommended.** Request `--exclusive`
   allocations (or `salloc`/`srun -c` covering **all cores of one socket**)
   so the warmup burners and the matrix own the machine: co-located jobs
   invalidate both the warmup and the measurements. `LIBRBIPC_ADR1_CPUS=16`
   (default) already covers the largest default topology (8P-8C).
4. **Dataset provenance.** Only datasets that satisfy the `BENCHMARKS.md` §2.3
   protocol (full context per §9 below) may back rows in published
   `BENCHMARKS.md` tables; the tarball is the backing dataset and its path
   must be recorded with the results.

Mapping to TODO.md §1 deliverables: **MPMC throughput under contention**
(modes × topologies), **CPU affinity control** (`--pin`), and **payload-size
sensitivity** (8 B / 64 B / 32-item batch) are covered. Thread-**startup cost**
and **wakeup-latency percentiles** (p50/p99/p99.9/max) are *not* emitted by
`bench_librbipc_isolated`; if the study needs them, extend the matrix with
`bench_deep_dive` / the latency tooling in a follow-up (record as a new TODO
item — do not silently redefine this harness). **TSan compatibility** is
already documented in ADR-1 (glibc `thrd_create` segfaults under TSan, exit
66) and is intentionally not re-run on the cluster.

## 8. Expected outputs

A single gzip tarball at `LIBRBIPC_ADR1_RESULTS` (fetched to the frontend
temp dir by the wrapper — **kept outside the repository working tree**):

```
host_context.txt            date, uname -a, gcc --version/-dumpmachine, libc,
                            full lscpu, nproc, page size, cpufreq governors
                            (deliberately NO hostname — internal node names
                            must never flow into repository files)
quota_before.txt/.after     quota -v captures (or "unavailable" markers)
results/SHA256SUMS          manifest of all result files
results/threads-c11/        build.log, build_context.txt (exact auto-probed
results/clone-futex/        CSTD/MARCH/flags + freq_warmup_before_mhz_min /
                            freq_warmup_after_mhz_max from the in-job CPU
                            warmup), SUMMARY.tsv (per-config
                            reps/median/min/max throughput rows), and
                            per-rep <mode>_<policy>_<P>x<C>_r<K>.log + .json
```

## 9. Flowing results into `BENCHMARKS.md` / ADR-1

Per the documentation-parity rule in `AGENTS.md`, a dataset may only be
recorded with its **complete context — zero invented metrics**:

- enabled `librbipc` flags/features per run (`build_context.txt` +
  `LIBRBIPC_ADR1_EXTRA_FLAGS` actually used),
- payload size, ring capacity (2,048), wait policy, iterations, repetitions
  and the reported median/min/max (`SUMMARY.tsv`), plus the warmup cpufreq
  capture (`freq_warmup_before_mhz_min` / `freq_warmup_after_mhz_max`),
- host CPU model, core count, kernel, cpufreq governor, `uname -a`
  (`host_context.txt`; sanitize node hostnames out — they must never be
  committed),
- compiler and exact optimization flags (`CSTD` / `MARCH` / `LTO` /
  hardening from `build_context.txt`),
- the competitor implementation under comparison: branch + pinned commit
  (`exp/threads-c11` @ `cfe412b`, `exp/threads-clone-futex` @ `e197df1`) and
  its threading model,
- the backing dataset path (the tarball / its permanent home if archived).

Then: update `BENCHMARKS.md` (new dated section), annotate the ADR-1 table in
`ARCHITECTURE.md` §7.12 with the measured columns, and add a ROADMAP note.
Sanitize any host identifier from logs before committing anything.

## 10. Full-verification-ladder harness (`make slurm-ladder`)

The **cluster-primary gate policy** (`AGENTS.md` §2) runs the complete
verification ladder on the SLURM cluster for every code iteration:

```bash
LIBRBIPC_SLURM_HOST="<cluster-login-host>" make slurm-ladder
```

Frontend (`scripts/slurm/verify_ladder_collect.sh`): creates a git bundle of
the current HEAD, stages it plus the job script on the login node (`/tmp`
only, never `$HOME`), requests an allocation and `sbcast`s the bundle into
the node, fetches the results tarball through a `=== LADDER_TARBALL_BEGIN/END ===`
base64 fence (also on failure, for diagnostics), then enforces the mandatory
cleanup with leftover verification on both login and compute nodes even when
the job failed, and prints the quota delta.

Compute-node job (`scripts/slurm/verify_ladder_job.sh`) — knobs (all
optional unless noted):

| Variable | Meaning | Default |
|---|---|---|
| `LIBRBIPC_SRC_BUNDLE` | **required** — bundle path on the node | — |
| `LIBRBIPC_LADDER_RESULTS` | **required** — tarball path on the node (must not be under `$HOME`) | — |
| `LIBRBIPC_LADDER_REF` | git ref to verify (default: the bundle's HEAD) | bundle HEAD |
| `LIBRBIPC_LADDER_PARALLEL` | `1` = concurrent gate streams, `0` = sequential | `1` |
| `LIBRBIPC_LADDER_JOBS` | `make -j` level per stream | `nproc` |

Streams: gcc build (`clean` + `all`, parallel, niced 19) → gcc test
(**serialized by `flock`, un-niced** — timing-sensitive tests need a quiet
machine, mirroring `BENCHMARKS.md` §2.3); clang build+test; fused asan / tsan
(build+test in one make invocation, holding the test lock); analysis stream
(clang-tidy, format-check, ABI parity, Doxygen docs — each sub-gate
independently recorded). Unavailable tools and un-linkable sanitizer runtimes
(probe recorded in `context.txt`) are reported as `SKIPPED` **with their
reason** — never silently dropped. The verdict is `LADDER_PASSED` only when
every non-skipped gate is `PASS`.

The results tarball carries per-stream logs, `SUMMARY.tsv`, `SHA256SUMS`,
and the toolchain context. Decode with:

```bash
sed -n '/=== LADDER_TARBALL_BEGIN ===/,/=== LADDER_TARBALL_END ===/p' log.txt \
	| grep -vE '^(===)' | base64 -d > ladder-results.tar.gz
```

Gates the cluster cannot run (tool missing / sanitizer runtime not linkable)
are covered on the development workstation against the same HEAD, per the
laptop policy in `AGENTS.md` §2.

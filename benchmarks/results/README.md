# Empirical Benchmark Datasets (`benchmarks/results/`)

This directory stores raw, empirical benchmark datasets and hardware profiling artifacts captured for `librbipc` across three host/power profiles. Every table in [`BENCHMARKS.md`](../../BENCHMARKS.md), [`PROFILING_ANALYSIS.md`](../../PROFILING_ANALYSIS.md), and [`README.md`](../../README.md) must trace directly to these artifacts (or to documented multi-core cluster runs) with complete execution context.

## 1. Directory Structure

```txt
benchmarks/results/
├── README.md                                  # This document
├── home_pc/                                   # Intel Core i5-10400F (5C/10T exposed in WSL2)
│   ├── architecture_benchmark.json            # Multi-tier latency, streaming, batching, pubsub, SIMD, hugepages
│   ├── baseline_active_spin.json              # Historical v1.0 active-spin baseline
│   ├── bench_crc32c.json                      # Hardware SSE4.2 vs Slicing-by-8 CRC32C
│   ├── competitors_benchmark.json             # librbipc vs in-repo C rte_ring/Disruptor models, mqueue, AF_UNIX
│   ├── deep_dive_features.json                # Adaptive vs zero-spin, streaming stores, pubsub, reactor, SIMD, leases
│   ├── idle_strategies_benchmark.json         # Idle wait strategies across librbipc, rte_ring, and Disruptor models
│   ├── isolated_benchmark.json                # Standalone isolated pointer/copy/batch harness
│   ├── post_roadmap_v2.json                   # Historical v2.0 post-roadmap snapshot
│   ├── zero_spin_initial.json                 # Historical v1.5 initial zero-spin snapshot
│   └── zero_spin_optimized.json               # Streaming, ping-pong, batching, payload scaling, MPMC
├── laptop/                                    # Intel Core i5-6300U (2C/4T, AC Performance Mode)
│   ├── architecture_benchmark.json            # Multi-tier architecture suite
│   ├── bench_crc32c.json                      # Hardware SSE4.2 vs Slicing-by-8 CRC32C
│   ├── competitors_benchmark.json             # 5-transport comparison (AC mode)
│   ├── comprehensive_profiling_telemetry.json # Thermal/frequency telemetry, perf stat counters, E2E fork modes
│   ├── deep_dive_features.json                # Microarchitectural feature suite
│   ├── flamegraphs/                           # Captured SVG flamegraphs (competitors, isolated batch/copy/ptr)
│   ├── idle_strategies_benchmark.json         # Idle wait strategy comparison
│   ├── isolated_benchmark.json                # Standalone isolated harness
│   ├── perf_c2c_batch.txt                     # Linux perf c2c cache-to-cache trace (batch)
│   ├── perf_c2c_competitors.txt               # Linux perf c2c cache-to-cache trace (competitors)
│   ├── v3_matrix.json                         # v3.0.0 AoS vs SOA vs SOA+REMAP matrix (i5-6300U AC)
│   └── zero_spin_optimized.json               # Streaming, ping-pong, batching, payload scaling, MPMC
├── laptop_powersave/                          # Intel Core i5-6300U (2C/4T, Battery Power-Save Mode)
│   ├── bench_crc32c.json                      # CRC32C under battery governor
│   ├── competitors_benchmark.json             # 5-transport comparison under battery governor
│   ├── deep_dive_features.json                # Feature suite under battery governor
│   ├── hardware_throttling_telemetry.json     # Thermal/frequency throttling trace
│   ├── idle_strategies_benchmark.json         # Idle wait strategies under battery governor
│   └── zero_spin_optimized.json               # Streaming, ping-pong, batching, MPMC under battery governor
└── slurm_i9_14900/                            # Intel Core i9-14900 (24C/32T, 8 pinned non-SMT P-cores)
    └── v3_matrix.json                         # v3.0.0 AoS vs SOA vs SOA+REMAP 1P-1C/2P-2C/4P-4C matrix
```

---

## 2. Recorded Hardware Profiles (Verified Against JSON Metadata)

### Profile: `home_pc`
- **CPU Model:** Intel Core i5-10400F @ 2.90 GHz (Comet Lake)
- **Topology (as exposed to guest kernel):** 5 Cores / 10 Logical Threads (`"cores": 5, "threads": 10` in JSON metadata)
- **OS & Kernel:** Linux `6.18.33.2-microsoft-standard-WSL2` x86_64
- **Notes:** Desktop TDP, WSL2 virtualized kernel timer/scheduler; no thread oversubscription up to 4P-4C (8 threads).

### Profile: `laptop`
- **CPU Model:** Intel Core i5-6300U @ 2.40 GHz (Skylake Mobile)
- **Topology:** 2 Physical Cores / 4 Logical Threads (SMT enabled)
- **Caches:** 32 KiB L1d/core, 256 KiB L2/core, 3 MiB shared L3
- **OS & Kernel:** Linux `7.2.9-2-cachyos` x86_64 (Preempt Dynamic)
- **Power State:** Plugged in (`AC/online = 1`); 2× thread oversubscription on 4P-4C (8 threads on 4 logical CPUs).

### Profile: `laptop_powersave`
- **CPU Model / Topology:** Intel Core i5-6300U (2C/4T), Linux `7.2.9-2-cachyos` / `7.3.6-1-cachyos` x86_64
- **Power State:** Battery power (`AC/online = 0`), power-saving frequency governor active.

### Profile: `slurm_i9_14900`
- **CPU Model:** Intel Core i9-14900 (Raptor Lake, 24 Physical Cores / 32 Logical Threads; 8 non-SMT P-cores `0,2,4,6,8,10,12,14` allocated per run)
- **Caches:** 896 KiB L1d (24 instances), 32 MiB L2 (12 instances), 36 MiB shared L3
- **OS & Kernel:** Linux `6.1.184-1.el9.elrepo.x86_64`, GCC `11.5.0`
- **Hardware Features Active:** Real Intel `WAITPKG` (`UMONITOR`/`UMWAIT`), `PKU`/`OSPKE` (MPK), `CLWB`, `io_uring`, `sys_futex_waitv`.

---

## 3. Running Benchmarks with Profile Routing

Benchmarks select a profile automatically or via `RBIPC_BENCH_PROFILE`:

```bash
make bench                  # Auto-detected profile
make bench-laptop           # Explicit laptop (AC performance)
make bench-laptop-powersave # Explicit laptop_powersave (battery)
make bench-home-pc          # Explicit home_pc
```

> **Reporting Requirement:** Whenever results are summarized in documentation, always record the complete context: enabled `librbipc` flags/features, payload size, ring capacity, wait policy, host CPU/cores/kernel/power mode, compiler and optimization flags, and exact competitor implementation details.

---

## 4. Dataset Compliance Policy

> **Dataset Compliance Policy (Benchmark Determinism Protocol, `BENCHMARKS.md` §2.3):** Only **protocol-compliant** datasets may back tables in [`BENCHMARKS.md`](../../BENCHMARKS.md), [`PROFILING_ANALYSIS.md`](../../PROFILING_ANALYSIS.md), and [`README.md`](../../README.md) — i.e., datasets captured with the mandatory CPU warmup (`bench_prepare_environment()`, `RBIPC_BENCH_WARMUP_MS`), the controlled-environment gates (`performance` governor, AC power / battery not discharging, 1-min loadavg $\le 25\%$ of `nproc`), $\ge 3$ repetitions with median reporting under the CV $\le 5\%$ reproducibility gate (`scripts/bench_env.py`, `scripts/bench_run.py`), and the full environment fingerprint (governor, pre/post/max frequencies, loadavg, battery, warmup duration) — embedded in the harness JSON metadata (currently: the isolated harness) or carried by the `scripts/bench_run.py` envelope for harnesses whose emitters do not embed it yet. Datasets collected **before** this protocol existed — including the existing snapshots in this tree — must be explicitly **labeled as pre-protocol** and must not be cited as evidence for published performance claims until re-collected under the protocol.

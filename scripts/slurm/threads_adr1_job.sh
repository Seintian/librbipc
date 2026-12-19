#!/usr/bin/env bash
# =============================================================================
# librbipc — SLURM ADR-1 threading-study job (COMPUTE-NODE side)
#
# ROADMAP Phase 18.6 / TODO.md §1 / ARCHITECTURE.md §7.12 ADR-1:
# multi-core empirical comparison of the two preserved experimental threading
# branches:
#   - exp/threads-c11          @ cfe412b  (ISO C11 <threads.h> thrd_create)
#   - exp/threads-clone-futex  @ e197df1  (clone(2) + futex(2) direct threading)
#
# Invoked on a compute node (via `srun ... bash -s`, `sbatch`, or directly for
# smoke tests) by scripts/slurm/threads_adr1_collect.sh. This script NEVER
# references a cluster host: it only runs where it is placed.
#
# Cluster policy (AGENTS.md):
#   - ALL staging, builds, and benchmarks happen under ${TMPDIR:-/tmp}, never
#     under $HOME (strict GB/inode quota).
#   - `quota -v` is captured before and after the run.
#   - The staging directory is ALWAYS removed (EXIT/INT/TERM trap), even on
#     failure — mandatory cleanup on compute nodes before disconnect.
#   - GPUs are not required for this study.
#
# Environment contract (all supplied by the caller / collect wrapper):
#   LIBRBIPC_SRC_BUNDLE   Path to a `git bundle` of the repository, readable on
#                         this node (shared scratch FS). Mutually exclusive
#                         with LIBRBIPC_SRC_DIR.
#   LIBRBIPC_SRC_DIR      Path to an existing git checkout readable on this
#                         node (shared scratch FS). Mutually exclusive with
#                         LIBRBIPC_SRC_BUNDLE.
#   LIBRBIPC_ADR1_RESULTS (required) Output tarball path. MUST be readable and
#                         writable on this node and MUST NOT be under $HOME
#                         and MUST NOT be inside a repository working tree.
#                         The srun frontend fetches a node-local /tmp path
#                         back with `salloc srun cat`; the sbatch frontend
#                         requires storage shared with the login node.
#   LIBRBIPC_ADR1_ITERS   Iterations per benchmark config (default: 1000000,
#                         conservative; ~5 ms per config at published
#                         throughputs — raise for production datasets).
#   LIBRBIPC_ADR1_CC      Compiler (default: gcc).
#   LIBRBIPC_ADR1_POLICIES  Space-separated wait policies to sweep, each of
#                         adaptive | zero-spin | hw-monitor (default: adaptive,
#                         matching the published v3 baselines).
#   LIBRBIPC_ADR1_TOPOS   Space-separated MPMC topologies PxC to sweep
#                         (default: "1x1 2x2 4x4 8x8"). Topologies needing
#                         more cores than allocated are skipped.
#   LIBRBIPC_ADR1_EXTRA_FLAGS  Extra flags appended verbatim to every
#                         bench_librbipc_isolated invocation (e.g. "--trusted
#                         --packed --soa" for tier sweeps).
#   LIBRBIPC_ADR1_WARMUP_MS  CPU warmup duration in milliseconds, run across
#                         all allocated cores BEFORE the benchmark matrix
#                         (default: 2000, minimum: 100) — benchmark
#                         determinism protocol (BENCHMARKS.md §2.3).
#   LIBRBIPC_ADR1_REPS    Repetitions per (branch, mode, policy, topo) config;
#                         median/min/max throughput is reported per config
#                         (default: 3, minimum: 1).
#
# Outputs: a single gzip tarball at LIBRBIPC_ADR1_RESULTS containing
#   host_context.txt           gcc version, uname, lscpu, governor, page size,
#                              core count, exact MARCH/CSTD per branch (full
#                              benchmark context per AGENTS.md; deliberately
#                              NO hostname — internal node names must never
#                              flow into repository files).
#   quota_before.txt/.after   quota -v capture (or "unavailable" marker).
#   results/<branch>/...      per-rep bench stdout log + per-rep
#                             isolated_benchmark JSON
#                             (<mode>_<policy>_<P>x<C>_r<K>.log/.json),
#                             SUMMARY.tsv (per-config reps/median/min/max
#                             throughput rows), build log + Makefile build
#                             context (incl. cpufreq warmup capture).
#   results/SHA256SUMS        manifest of all result files.
# =============================================================================
set -Eeuo pipefail

readonly C11_SHA="cfe412b"
readonly CLONE_FUTEX_SHA="e197df1"
readonly BENCH_SHM_FILE="/dev/shm/rbench_isolated" # BENCH_SHM_NAME in bench_librbipc_isolated.c

log() { printf '[librbipc-adr1-job] %s\n' "$*"; }
die() { printf '[librbipc-adr1-job] ERROR: %s\n' "$*" >&2; exit 1; }

# --- Mandatory compute-node cleanup: remove the staging dir on ANY exit ------
STAGE=""
cleanup() {
	local rc=$?
	trap - EXIT INT TERM
	if [ -n "$STAGE" ] && [ -d "$STAGE" ]; then
		rm -rf -- "$STAGE"
	fi
	rm -f -- "$BENCH_SHM_FILE" 2>/dev/null || true
	printf '[librbipc-adr1-job] CLEANUP_OK compute-node staging removed (rc=%d)\n' "$rc"
	exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# --- Resolve environment ------------------------------------------------------
RESULTS="${LIBRBIPC_ADR1_RESULTS:-}"
[ -n "$RESULTS" ] || die "LIBRBIPC_ADR1_RESULTS is unset — it must name the output tarball on storage shared with the login node (never under \$HOME)."
case "$RESULTS" in
"$HOME" | "$HOME"/*)
	die "LIBRBIPC_ADR1_RESULTS must NOT live under \$HOME (cluster quota policy): $RESULTS"
	;;
esac

ITERS="${LIBRBIPC_ADR1_ITERS:-1000000}"
CC_BIN="${LIBRBIPC_ADR1_CC:-gcc}"
POLICIES="${LIBRBIPC_ADR1_POLICIES:-adaptive}"
TOPOS="${LIBRBIPC_ADR1_TOPOS:-1x1 2x2 4x4 8x8}"
WARMUP_MS="${LIBRBIPC_ADR1_WARMUP_MS:-2000}"
REPS="${LIBRBIPC_ADR1_REPS:-3}"
SRC_BUNDLE="${LIBRBIPC_SRC_BUNDLE:-}"
SRC_DIR="${LIBRBIPC_SRC_DIR:-}"

case "$WARMUP_MS" in
'' | *[!0-9]*)
	die "LIBRBIPC_ADR1_WARMUP_MS must be a non-negative integer (milliseconds): $WARMUP_MS"
	;;
esac
if [ "$WARMUP_MS" -lt 100 ]; then
	log "LIBRBIPC_ADR1_WARMUP_MS=$WARMUP_MS below the 100 ms minimum — clamping to 100"
	WARMUP_MS=100
fi

case "$REPS" in
'' | *[!0-9]*)
	die "LIBRBIPC_ADR1_REPS must be a non-negative integer (repetitions per config): $REPS"
	;;
esac
if [ "$REPS" -lt 1 ]; then
	log "LIBRBIPC_ADR1_REPS=$REPS below the minimum of 1 — clamping to 1"
	REPS=1
fi

if [ -n "$SRC_BUNDLE" ] && [ -n "$SRC_DIR" ]; then
	die "LIBRBIPC_SRC_BUNDLE and LIBRBIPC_SRC_DIR are mutually exclusive"
fi
if [ -n "$SRC_BUNDLE" ]; then
	[ -r "$SRC_BUNDLE" ] || die "LIBRBIPC_SRC_BUNDLE not readable on this node: $SRC_BUNDLE"
elif [ -n "$SRC_DIR" ]; then
	[ -d "$SRC_DIR/.git" ] || [ -d "$SRC_DIR" ] || die "LIBRBIPC_SRC_DIR not found on this node: $SRC_DIR"
else
	die "Either LIBRBIPC_SRC_BUNDLE or LIBRBIPC_SRC_DIR must name the repository source readable on this node."
fi

command -v git >/dev/null 2>&1 || die "git not found on this node"
command -v "$CC_BIN" >/dev/null 2>&1 || die "compiler not found on this node: $CC_BIN"

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/librbipc-adr1.XXXXXX")"
log "staging directory: $STAGE (removed unconditionally on exit)"

# --- quota before -------------------------------------------------------------
capture_quota() {
	if command -v quota >/dev/null 2>&1; then
		quota -v || echo "quota(1) returned nonzero (quota not configured for this user?)"
	else
		echo "quota(1) not available on this node"
	fi
}
capture_quota >"$STAGE/quota_before.txt"
log "quota before captured: $STAGE/quota_before.txt"

# --- Host context (full benchmark context per AGENTS.md; NO hostname) --------
HOST_CTX="$STAGE/host_context.txt"
{
	echo "date_utc: $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
	echo "kernel: $(uname -a)"
	echo "compiler: $("$CC_BIN" --version | head -n 1)"
	echo "compiler_target: $("$CC_BIN" -dumpmachine)"
	if command -v ldd >/dev/null 2>&1; then
		echo "libc: $(ldd --version 2>/dev/null | head -n 1)"
	fi
	if command -v lscpu >/dev/null 2>&1; then
		echo "--- lscpu ---"
		lscpu
	fi
	echo "nproc: $(nproc)"
	echo "page_size_bytes: $(getconf PAGESIZE)"
	if command -v lscpu >/dev/null 2>&1; then
		echo "cpu_model: $(lscpu | awk -F: '/Model name/ {gsub(/^ +/, "", $2); print $2; exit}')"
	fi
	echo "cpufreq_governors: $(cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | sort -u | tr '\n' ' ')"
	if [ ! -e /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor ]; then
		echo "cpufreq_governors: (not exposed — governor likely managed by firmware/BIOS)"
	fi
} >"$HOST_CTX"

# --- Obtain source + pin both experimental branches into work trees -----------
REPO="$STAGE/repo"
if [ -n "$SRC_BUNDLE" ]; then
	git clone --quiet "$SRC_BUNDLE" "$REPO"
else
	git clone --quiet --no-hardlinks "$SRC_DIR" "$REPO"
fi
git -C "$REPO" config advice.detachedHead false

for sha in "$C11_SHA" "$CLONE_FUTEX_SHA"; do
	git -C "$REPO" cat-file -e "${sha}^{commit}" ||
		die "commit $sha not present in the supplied source (bundle/dir must contain both experimental branches)"
done

WT_C11="$STAGE/wt-threads-c11"
WT_CLONE="$STAGE/wt-clone-futex"
git -C "$REPO" worktree add --quiet --detach "$WT_C11" "$C11_SHA"
git -C "$REPO" worktree add --quiet --detach "$WT_CLONE" "$CLONE_FUTEX_SHA"

# --- Build both branches -------------------------------------------------------
CORES="$(nproc)"
RESULTS_DIR="$STAGE/results"
mkdir -p "$RESULTS_DIR/threads-c11" "$RESULTS_DIR/clone-futex"

build_branch() {
	local key="$1" wt="$2" sha="$3"
	log "building $key @ $sha"
	{
		echo "branch_key: $key"
		echo "pinned_commit: $sha"
		echo "git_describe: $(git -C "$wt" log -1 --format='%H %s')"
		echo "make_invocation: make CC=$CC_BIN clean all"
	} >"$RESULTS_DIR/$key/build_context.txt"
	if ! make -C "$wt" CC="$CC_BIN" clean all >"$RESULTS_DIR/$key/build.log" 2>&1; then
		die "build failed for $key (see results/$key/build.log in the results tarball)"
	fi
	# `all` covers lib/tests/tools but NOT the benchmark binaries (same on
	# main — they belong to the `bench` target), so build the harness
	# explicitly; the generic `$(BINDIR)/%: $(BENCHDIR)/%.c` rule exists on
	# all three trees.
	if ! make -C "$wt" CC="$CC_BIN" bin/bench_librbipc_isolated \
		>>"$RESULTS_DIR/$key/build.log" 2>&1; then
		die "bench harness build failed for $key (see results/$key/build.log in the results tarball)"
	fi
	# Record the exact auto-probed MARCH / CSTD / flags the Makefile selected.
	make -C "$wt" CC="$CC_BIN" -pn -n all 2>/dev/null |
		grep -E '^(CSTD|MARCH|ARCH_FLAGS|LTO_FLAGS|PROD_HARDEN_CFLAGS|COMMON_CFLAGS) =' \
			>>"$RESULTS_DIR/$key/build_context.txt" || true
	[ -x "$wt/bin/bench_librbipc_isolated" ] ||
		die "bin/bench_librbipc_isolated missing after build in $key"
}

build_branch "threads-c11" "$WT_C11" "$C11_SHA"
build_branch "clone-futex" "$WT_CLONE" "$CLONE_FUTEX_SHA"

# --- CPU warmup + cpufreq capture (determinism protocol, BENCHMARKS.md §2.3) --
# Burn every allocated core for LIBRBIPC_ADR1_WARMUP_MS so the cpufreq governor
# reaches its steady high-P-state before the matrix is timed; capture the
# scaling_cur_freq minimum before and maximum after (kHz -> MHz, integer).
# scaling_cur_freq values are read with plain cat/awk — no python/jq.
freq_khz_values() {
	local f
	for f in /sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq; do
		if [ -r "$f" ]; then
			cat "$f"
		fi
	done
	return 0
}

FREQ_BEFORE_MHZ="$(freq_khz_values | awk '
	NF && $1 ~ /^[0-9]+$/ {
		if (!seen || $1 + 0 < m) {
			m = $1 + 0
			seen = 1
		}
	}
	END {
		if (seen) printf "%d", m / 1000
	}')"
[ -n "$FREQ_BEFORE_MHZ" ] || FREQ_BEFORE_MHZ="unknown"

# Pure-builtin busy spin per core (no forks, no external deps beyond bash;
# pinned one burner per ALLOCATED CPU when taskset(1) is available). No $
# inside the single-quoted body, so it survives being handed to `bash -c`
# verbatim.
BURNER='while :; do : ; done'

# Pin burners to the ALLOCATED CPU IDs, not 0..CORES-1: on a SLURM slice
# allocation the allowed set is arbitrary (e.g. "8,9,16-21") and every
# `taskset -c <id outside the mask>` would fail silently for a backgrounded
# burner, degenerating the warmup into a bare sleep.
ALLOWED_LIST="$(awk '/^Cpus_allowed_list/{print $2}' /proc/self/status 2>/dev/null)"
[ -n "$ALLOWED_LIST" ] || ALLOWED_LIST="0-$((CORES - 1))"
BURN_CPU_IDS=()
IFS=',' read -ra _ALLOWED_SEGS <<< "$ALLOWED_LIST"
for _seg in "${_ALLOWED_SEGS[@]}"; do
	if [[ "$_seg" == *-* ]]; then
		for ((c = ${_seg%-*}; c <= ${_seg#*-}; c++)); do
			BURN_CPU_IDS+=("$c")
		done
	else
		BURN_CPU_IDS+=("$_seg")
	fi
done
[ "${#BURN_CPU_IDS[@]}" -gt 0 ] || BURN_CPU_IDS=(0)

WARMUP_PIDS=()
PINNED=0
UNPINNED=0
for cpu in "${BURN_CPU_IDS[@]}"; do
	if command -v taskset >/dev/null 2>&1 &&
		taskset -c "$cpu" true >/dev/null 2>&1; then
		taskset -c "$cpu" bash -c "$BURNER" &
		PINNED=$((PINNED + 1))
	else
		bash -c "$BURNER" &
		UNPINNED=$((UNPINNED + 1))
	fi
	WARMUP_PIDS+=("$!")
done
log "CPU warmup: $WARMUP_MS ms across ${#BURN_CPU_IDS[@]} allocated CPU(s) (allowed_list=$ALLOWED_LIST pinned=$PINNED unpinned_fallback=$UNPINNED)"
sleep "$(awk -v ms="$WARMUP_MS" 'BEGIN { printf "%.3f", ms / 1000 }')"
kill "${WARMUP_PIDS[@]}" 2>/dev/null || true
wait "${WARMUP_PIDS[@]}" 2>/dev/null || true

FREQ_AFTER_MHZ="$(freq_khz_values | awk '
	NF && $1 ~ /^[0-9]+$/ {
		if (!seen || $1 + 0 > m) {
			m = $1 + 0
			seen = 1
		}
	}
	END {
		if (seen) printf "%d", m / 1000
	}')"
[ -n "$FREQ_AFTER_MHZ" ] || FREQ_AFTER_MHZ="unknown"
log "cpufreq warmup capture: before_min=${FREQ_BEFORE_MHZ} MHz after_max=${FREQ_AFTER_MHZ} MHz"

for key in threads-c11 clone-futex; do
	{
		printf 'freq_warmup_before_mhz_min: %s\n' "$FREQ_BEFORE_MHZ"
		printf 'freq_warmup_after_mhz_max: %s\n' "$FREQ_AFTER_MHZ"
	} >>"$RESULTS_DIR/$key/build_context.txt"
done

# --- Benchmark matrix ----------------------------------------------------------
policy_flag() {
	case "$1" in
	adaptive) printf -- '--adaptive' ;;
	zero-spin) printf -- '--zero-spin' ;;
	hw-monitor) printf -- '--hw-monitor' ;;
	*) die "unknown wait policy in LIBRBIPC_ADR1_POLICIES: $1 (allowed: adaptive, zero-spin, hw-monitor)" ;;
	esac
}

mode_flag() {
	case "$1" in
	ptr) printf -- '--ptr' ;;
	copy) printf -- '--copy' ;;
	batch) printf -- '--batch' ;;
	*) die "internal error: unknown benchmark mode $1" ;;
	esac
}

EXTRA_FLAGS=()
if [ -n "${LIBRBIPC_ADR1_EXTRA_FLAGS:-}" ]; then
	read -r -a EXTRA_FLAGS <<<"${LIBRBIPC_ADR1_EXTRA_FLAGS}"
fi

# Extract the single scalar "throughput_mops" from an isolated_benchmark.json
# (benchmarks/bench_librbipc_isolated.c emits exactly one, in "result"). Plain
# sed/awk only — no python/jq dependency may be assumed on compute nodes.
extract_mops() {
	sed -n 's/^[[:space:]]*"throughput_mops":[[:space:]]*\([0-9][0-9.]*\).*/\1/p' "$1" |
		awk 'NF && !done { print $1; done = 1 }'
}

# stdin: one numeric value per line -> stdout: "median min max" (%.6f each).
# Median = middle value (odd n) or mean of the two middle values (even n).
stats3() {
	sort -n | awk '
		NF {
			v[++n] = $1 + 0
		}
		END {
			if (n == 0) {
				exit 1
			}
			if (n % 2) {
				m = v[(n + 1) / 2]
			} else {
				m = (v[n / 2] + v[n / 2 + 1]) / 2
			}
			printf "%.6f %.6f %.6f\n", m, v[1], v[n]
		}'
}

FAILURES=0
run_matrix() {
	local key="$1" wt="$2"
	local profile="slurm_adr1_${key}"
	local mode policy topo p c pf needed rep val stats median mmin mmax cfg_ok
	local json_prefix
	local vals=()

	# One summary table per branch: header, then one row per config.
	printf 'branch\tmode\tpolicy\ttopo\treps\tmedian_mops\tmin_mops\tmax_mops\n' \
		>"$RESULTS_DIR/$key/SUMMARY.tsv"

	for policy in $POLICIES; do
		pf="$(policy_flag "$policy")"
		for mode in ptr copy batch; do
			for topo in $TOPOS; do
				p="${topo%x*}"
				c="${topo#*x}"
				needed=$((p + c))
				if [ "$needed" -gt "$CORES" ]; then
					log "skip $key $mode $policy ${p}P-${c}C (needs $needed cores, allocated $CORES)"
					continue
				fi
				json_prefix="$RESULTS_DIR/$key/${mode}_${policy}_${p}x${c}"
				vals=()
				cfg_ok=1
				for ((rep = 1; rep <= REPS; rep++)); do
					log "run $key: mode=$mode policy=$policy topo=${p}P-${c}C rep=$rep/$REPS iters=$ITERS"
					if ! (
						cd "$wt" &&
							RBIPC_BENCH_PROFILE="$profile" \
								./bin/bench_librbipc_isolated \
								"$(mode_flag "$mode")" --pin "$pf" --mpmc "$p" "$c" \
								--iters "$ITERS" \
								${EXTRA_FLAGS[@]+"${EXTRA_FLAGS[@]}"}
					) | tee "${json_prefix}_r${rep}.log"; then
						log "FAILED: $key $mode $policy ${p}x${c} rep=$rep"
						FAILURES=$((FAILURES + 1))
						cfg_ok=0
						break
					fi
					# Each run overwrites <profile>/isolated_benchmark.json —
					# snapshot it per rep.
					if [ -f "$wt/benchmarks/results/$profile/isolated_benchmark.json" ]; then
						cp "$wt/benchmarks/results/$profile/isolated_benchmark.json" \
							"${json_prefix}_r${rep}.json"
					else
						log "WARNING: no JSON emitted for $key $mode $policy ${p}x${c} rep=$rep"
						FAILURES=$((FAILURES + 1))
						cfg_ok=0
						break
					fi
					val="$(extract_mops "${json_prefix}_r${rep}.json")"
					if [ -z "$val" ]; then
						log "WARNING: no throughput_mops in JSON for $key $mode $policy ${p}x${c} rep=$rep"
						FAILURES=$((FAILURES + 1))
						cfg_ok=0
						break
					fi
					vals+=("$val")
				done
				if [ "$cfg_ok" -eq 1 ] && [ "${#vals[@]}" -eq "$REPS" ]; then
					if ! stats="$(printf '%s\n' "${vals[@]}" | stats3)"; then
						die "internal error: median/min/max computation failed for $key $mode $policy ${p}x${c}"
					fi
					read -r median mmin mmax <<<"$stats"
					printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
						"$key" "$mode" "$policy" "$topo" "$REPS" \
						"$median" "$mmin" "$mmax" >>"$RESULTS_DIR/$key/SUMMARY.tsv"
					log "result $key $mode $policy ${p}P-${c}C: median=$median Mops/s over $REPS runs (min=$mmin, max=$mmax)"
				else
					log "summary row skipped for $key $mode $policy ${p}x${c} (${#vals[@]}/$REPS reps succeeded)"
				fi
			done
		done
	done
}

run_matrix "threads-c11" "$WT_C11"
run_matrix "clone-futex" "$WT_CLONE"

# --- Manifest, quota after, tarball --------------------------------------------
(
	cd "$STAGE"
	# Exclude the manifest itself: it is the redirect target of this command,
	# so hashing it would embed a self-referential checksum that can never
	# verify.
	find results -type f ! -path results/SHA256SUMS -print0 |
		sort -z | xargs -0 sha256sum
) >"$RESULTS_DIR/SHA256SUMS"

capture_quota >"$STAGE/quota_after.txt"
log "quota after captured: $STAGE/quota_after.txt"

mkdir -p "$(dirname "$RESULTS")"
tar -czf "$RESULTS" -C "$STAGE" results quota_before.txt quota_after.txt host_context.txt
log "results tarball: $RESULTS"
log "NOTE: copy the tarball to the login-node staging area (scp from the frontend); never write results into \$HOME or a repository working tree."

if [ "$FAILURES" -gt 0 ]; then
	die "$FAILURES benchmark config(s) failed — results tarball still contains the successful runs"
fi
log "ALL_CONFIGS_OK"

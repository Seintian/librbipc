#!/usr/bin/env bash
# =============================================================================
# librbipc — SLURM full-verification-ladder job (COMPUTE-NODE side)
#
# Runs the complete verification ladder for one source snapshot on a compute
# node, parallelized as independent gate streams on isolated work trees
# (reliability WITH speed — no gate is skipped; unavailable tools are recorded
# as SKIPPED with their reason).
#
# Gates (each on its own detached work tree, streams run concurrently):
#   gcc      : make CC=gcc clean all test
#   clang    : make CC=clang clean all test           (skipped if no clang)
#   asan     : make CC=gcc asan    (ASan+LSan+UBSan, exhaustive)
#   tsan     : make CC=gcc tsan    (TSan+UBSan, exhaustive)
#   analysis : make clang-tidy, make format-check,
#              python3 scripts/inspect_codebase.py, make docs (sub-gates)
#
# SECURITY — READ BEFORE EDITING:
#   * Everything is staged under mktemp -d "${TMPDIR:-/tmp}/librbipc-ladder.*"
#     (NEVER $HOME) and removed unconditionally by a trap on EXIT/INT/TERM.
#   * NO hostnames, usernames, IPs, or endpoint strings are captured anywhere:
#     context uses `uname -sr` + `-m` only (never `uname -n`), and no `hostname`
#     calls. The cluster endpoint is supplied exclusively via the
#     LIBRBIPC_SLURM_HOST environment variable by the frontend wrapper
#     (scripts/slurm/verify_ladder_collect.sh) and must never be committed.
#
# Usage (inside a SLURM allocation):
#   LIBRBIPC_SRC_BUNDLE=/tmp/librbipc-ladder-src.bundle \
#   LIBRBIPC_LADDER_RESULTS=/tmp/librbipc-ladder-results.tar.gz \
#       bash scripts/slurm/verify_ladder_job.sh
#
# Environment knobs:
#   LIBRBIPC_LADDER_REF       git ref to verify (default: the bundle's HEAD)
#   LIBRBIPC_LADDER_PARALLEL  1 = concurrent gate streams (default), 0 = sequential
#   LIBRBIPC_LADDER_JOBS      make -j level per stream (default: nproc)
#
# NOTE on goal ordering: `make -j clean all` is a race (parallel goals are NOT
# ordered), so `clean` always runs as its own serial invocation before the
# parallel build/test goals. Sanitizer targets clean internally and are run as
# a single parallel goal.
# =============================================================================

set -u

log() { printf '[librbipc-ladder] %s\n' "$*"; }
die() { printf '[librbipc-ladder] FATAL: %s\n' "$*" >&2; exit 1; }

SRC_BUNDLE="${LIBRBIPC_SRC_BUNDLE:-}"
RESULTS_TARBALL="${LIBRBIPC_LADDER_RESULTS:-}"
REF="${LIBRBIPC_LADDER_REF:-}"
PARALLEL="${LIBRBIPC_LADDER_PARALLEL:-1}"
JOBS="${LIBRBIPC_LADDER_JOBS:-$(nproc)}"

[ -n "$SRC_BUNDLE" ] || die "LIBRBIPC_SRC_BUNDLE is required"
[ -f "$SRC_BUNDLE" ] || die "source bundle not found: $SRC_BUNDLE"
[ -n "$RESULTS_TARBALL" ] || die "LIBRBIPC_LADDER_RESULTS is required"
case "$RESULTS_TARBALL" in "$HOME"|"$HOME"/*) die "results must NOT live under \$HOME" ;; esac

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/librbipc-ladder.XXXXXX")"
log "staging directory: $STAGE (removed unconditionally on exit)"
# The benchmark ring in /dev/shm is deleted on cleanup ONLY if this job
# created it: on a shared (non---exclusive) node a pre-existing ring may
# belong to a concurrent job and must not be removed.
RB_RING=/dev/shm/rbench_isolated
RB_RING_PREEXISTED=0
[ -e "$RB_RING" ] && RB_RING_PREEXISTED=1
	# SC2329 false positive: invoked via `trap cleanup EXIT INT TERM` below.
	# shellcheck disable=SC2329
	cleanup() {
	if [ "$RB_RING_PREEXISTED" = "0" ]; then
		rm -f -- "$RB_RING" 2>/dev/null || true
	fi
	rm -rf -- "$STAGE"
	log "CLEANUP_OK"
}
trap cleanup EXIT INT TERM

mkdir -p "$STAGE/logs"
if command -v quota >/dev/null 2>&1; then
	quota -v >"$STAGE/logs/quota_before.txt" 2>&1 || true
else
	echo "quota(1) not available on this node" >"$STAGE/logs/quota_before.txt"
fi

have() { command -v "$1" >/dev/null 2>&1; }

# --- toolchain probe (recorded verbatim; missing tools => SKIPPED gates) ------
tool_version() {
	case "$1" in
	gcc | clang) "$1" --version 2>/dev/null | head -1 ;;
	clang-tidy) "$1" --version 2>/dev/null | sed -n '2p' ;;
	*) "$1" --version 2>/dev/null | head -1 ;;
	esac
}
{
	echo "kernel: $(uname -sr) $(uname -m)"
	echo "nproc: $(nproc)"
	echo "page_size_bytes: $(getconf PAGESIZE)"
	for t in gcc clang clang-tidy clang-format python3 doxygen gitleaks; do
		if have "$t"; then
			echo "$t: $(tool_version "$t")"
		else
			echo "$t: NOT_INSTALLED"
		fi
	done
	echo "cpufreq_governor: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown)"
	echo "parallel_streams: $PARALLEL"
	echo "make_jobs: $JOBS"
} >"$STAGE/context.txt"

# Sanitizer-runtime availability probe: mirrors the link requirement of the
# Makefile's sanitizer targets. When the runtime libs are absent (common on
# minimal cluster images), the gate is recorded as SKIPPED with this reason
# instead of failing the whole ladder with an opaque ld error.
san_probe() {
	local label="$1"
	shift
	local probe="$STAGE/san_probe_$label.c"
	printf 'int main(void){return 0;}\n' >"$probe"
	# shellcheck disable=SC2086
	if gcc "$@" "$probe" -o "$STAGE/san_probe_$label.bin" >/dev/null 2>&1; then
		echo "san_${label}_link_probe: ok" >>"$STAGE/context.txt"
		return 0
	fi
	echo "san_${label}_link_probe: failed (sanitizer runtime not linkable)" >>"$STAGE/context.txt"
	return 1
}
SAN_ASAN_OK=0
SAN_TSAN_OK=0
if have gcc; then
	san_probe asan -fsanitize=address -fsanitize=undefined \
		-fno-sanitize-recover=all && SAN_ASAN_OK=1
	san_probe tsan -fsanitize=thread -fsanitize=undefined \
		-fno-sanitize-recover=all && SAN_TSAN_OK=1
fi

# --- source snapshot ------------------------------------------------------------
git clone -q "$SRC_BUNDLE" "$STAGE/wt-src" || die "git clone from bundle failed"
if [ -n "$REF" ]; then
	git -C "$STAGE/wt-src" checkout -q "$REF" || die "checkout $REF failed"
fi
log "verified ref: $(git -C "$STAGE/wt-src" log --oneline -n 1)"

for s in gcc clang asan tsan analysis; do
	git -C "$STAGE/wt-src" worktree add -q --detach "$STAGE/wt-$s" HEAD ||
		die "worktree $s failed"
done

# --- stream runner --------------------------------------------------------------
# Each stream appends rows to its OWN summary file; the parent assembles
# SUMMARY.tsv after all streams finish (race-free).
#
# Determinism rule (mirrors BENCHMARKS.md 2.3): timing-sensitive tests require
# a quiet machine. Therefore BUILDS run in parallel but `nice`d (lowest
# priority), while TEST phases are serialized by an flock and run un-niced —
# an un-niced test always preempts niced builds. The fused sanitizer targets
# (asan/tsan build+test in one make invocation) hold the test lock for their
# whole duration so their internal test phase never overlaps another stream's.
#
# build_stream <name> <cc> [serial goals] -- [parallel goals]
build_stream() {
	local name="$1" cc="$2"
	shift 2
	local phase1=() phase2=() in2=0 arg
	for arg in "$@"; do
		if [ "$arg" = "--" ]; then
			in2=1
		elif [ "$in2" -eq 0 ]; then
			phase1+=("$arg")
		else
			phase2+=("$arg")
		fi
	done
	local rc=0
	{
		if [ "${#phase1[@]}" -gt 0 ]; then
			make -C "$STAGE/wt-$name" CC="$cc" "${phase1[@]}"
		fi
		if [ "${#phase2[@]}" -gt 0 ]; then
			nice -n 19 env MAKEFLAGS="-j$JOBS" make -C "$STAGE/wt-$name" \
				CC="$cc" "${phase2[@]}"
		fi
	} >"$STAGE/logs/$name-build.log" 2>&1 || rc=$?
	if [ "$rc" -eq 0 ]; then
		printf 'gate\t%s-build\tcc=%s\trc=0\tstatus=PASS\n' "$name" "$cc" \
			>"$STAGE/logs/$name-build.summary"
	else
		printf 'gate\t%s-build\tcc=%s\trc=%s\tstatus=FAIL\treason=see logs/%s-build.log\n' \
			"$name" "$cc" "$rc" "$name" >"$STAGE/logs/$name-build.summary"
	fi
	log "stream $name-build finished rc=$rc"
}

# test_stream <name> <cc> — exclusive, un-niced test phase (quiet machine).
test_stream() {
	local name="$1" cc="$2"
	local rc=0
	flock "$STAGE/test.lock" \
		make -C "$STAGE/wt-$name" CC="$cc" test \
		>"$STAGE/logs/$name-test.log" 2>&1 || rc=$?
	if [ "$rc" -eq 0 ]; then
		printf 'gate\t%s\tcc=%s\trc=0\tstatus=PASS\n' "$name" "$cc" \
			>"$STAGE/logs/$name.summary"
	else
		printf 'gate\t%s\tcc=%s\trc=%s\tstatus=FAIL\treason=see logs/%s-test.log\n' \
			"$name" "$cc" "$rc" "$name" >"$STAGE/logs/$name.summary"
	fi
	log "stream $name-test finished rc=$rc"
}

# fused_stream <name> <cc> <target> — build+test in one make invocation;
# holds the test lock for the whole duration (its test phase is exclusive).
fused_stream() {
	local name="$1" cc="$2" target="$3"
	local rc=0
	flock "$STAGE/test.lock" \
		make -C "$STAGE/wt-$name" CC="$cc" "$target" \
		>"$STAGE/logs/$name.log" 2>&1 || rc=$?
	if [ "$rc" -eq 0 ]; then
		printf 'gate\t%s\tcc=%s\trc=0\tstatus=PASS\n' "$name" "$cc" \
			>"$STAGE/logs/$name.summary"
	else
		printf 'gate\t%s\tcc=%s\trc=%s\tstatus=FAIL\treason=see logs/%s.log\n' \
			"$name" "$cc" "$rc" "$name" >"$STAGE/logs/$name.summary"
	fi
	log "stream $name finished rc=$rc"
}

skip_stream() {
	local name="$1" reason="$2"
	printf 'gate\t%s\tcc=-\trc=-\tstatus=SKIPPED\treason=%s\n' "$name" "$reason" \
		>"$STAGE/logs/$name.summary"
	log "stream $name SKIPPED: $reason"
}

# --- analysis stream (sequential sub-gates, each independently recorded) --------
analysis_stream() {
	local subs="$STAGE/logs/analysis_sub.tsv"
	printf 'sub-gate\trc\tstatus\n' >"$subs"
	sub_pass() { printf '%s\t0\tPASS\n' "$1" >>"$subs"; }
	sub_fail() { printf '%s\t%s\tFAIL\n' "$1" "$2" >>"$subs"; }
	sub_skip() { printf '%s\t-\tSKIPPED (%s)\n' "$1" "$2" >>"$subs"; }

	if have clang-tidy; then
		if MAKEFLAGS="-j$JOBS" make -C "$STAGE/wt-analysis" clang-tidy \
			>"$STAGE/logs/sub-clang-tidy.log" 2>&1; then
			sub_pass clang-tidy
		else
			sub_fail clang-tidy "$?"
		fi
	else
		sub_skip clang-tidy "clang-tidy not installed"
	fi
	if have clang-format; then
		if make -C "$STAGE/wt-analysis" format-check \
			>"$STAGE/logs/sub-format-check.log" 2>&1; then
			sub_pass format-check
		else
			sub_fail format-check "$?"
		fi
	else
		sub_skip format-check "clang-format not installed"
	fi
	if have python3; then
		# The parity gate inspects lib/librbipc.so with nm — the analysis
		# work tree starts fresh, so build the shared library first
		# (niced: this is phase-1 work running beside other builds).
		if nice -n 19 env MAKEFLAGS="-j$JOBS" make -C "$STAGE/wt-analysis" \
			lib/librbipc.so >>"$STAGE/logs/sub-abi-parity.log" 2>&1 &&
			(cd "$STAGE/wt-analysis" &&
				python3 scripts/inspect_codebase.py) \
			>>"$STAGE/logs/sub-abi-parity.log" 2>&1; then
			sub_pass abi-parity
		else
			sub_fail abi-parity "$?"
		fi
	else
		sub_skip abi-parity "python3 not installed"
	fi
	if have doxygen; then
		if make -C "$STAGE/wt-analysis" docs >"$STAGE/logs/sub-docs.log" 2>&1; then
			sub_pass docs
		else
			sub_fail docs "$?"
		fi
	else
		sub_skip docs "doxygen not installed"
	fi

	local fails
	fails="$(awk -F'\t' 'NR>1 && $3=="FAIL"' "$subs" | wc -l)"
	if [ "$fails" -eq 0 ]; then
		printf 'gate\tanalysis\tcc=mixed\trc=0\tstatus=PASS\tsub-gates=%s\n' \
			"$(tail -n +2 "$subs" | tr '\n' ';' )" >"$STAGE/logs/analysis.summary"
		log "analysis stream PASS (0 failing sub-gates)"
		return 0
	fi
	printf 'gate\tanalysis\tcc=mixed\trc=1\tstatus=FAIL\treason=%s failing sub-gate(s), see logs/analysis_sub.tsv\n' \
		"$fails" >"$STAGE/logs/analysis.summary"
	log "analysis stream FAIL ($fails failing sub-gate(s))"
	return 1
}

# --- run the ladder ---------------------------------------------------------------
log "starting verification ladder (parallel=$PARALLEL jobs=$JOBS)"
if ! have flock; then
	log "flock not installed — falling back to fully sequential mode"
	PARALLEL=0
fi
if [ "$PARALLEL" = "1" ]; then
	# Phase 1 — parallel builds (niced) + lock-holding fused sanitizer streams
	# + analysis. asan/tsan keep the test lock for their whole fused
	# build+test duration, so their internal tests never overlap others'.
	build_stream gcc gcc clean -- all &
	if have clang; then
		build_stream clang clang clean -- all &
	else
		skip_stream clang "clang not installed"
	fi
	if [ "$SAN_ASAN_OK" = "1" ]; then
		fused_stream asan gcc asan &
	else
		skip_stream asan "sanitizer runtime not linkable (see context.txt san_asan_link_probe)"
	fi
	if [ "$SAN_TSAN_OK" = "1" ]; then
		fused_stream tsan gcc tsan &
	else
		skip_stream tsan "sanitizer runtime not linkable (see context.txt san_tsan_link_probe)"
	fi
	analysis_stream &
	wait
	# Phase 2 — sequential, un-niced test phases on a quiet machine (all
	# phase-1 jobs have joined; nothing else is running).
	test_stream gcc gcc
	if have clang; then
		test_stream clang clang
	fi
else
	build_stream gcc gcc clean -- all
	test_stream gcc gcc
	if have clang; then
		build_stream clang clang clean -- all
		test_stream clang clang
	else
		skip_stream clang "clang not installed"
	fi
	if [ "$SAN_ASAN_OK" = "1" ]; then
		fused_stream asan gcc asan
	else
		skip_stream asan "sanitizer runtime not linkable (see context.txt san_asan_link_probe)"
	fi
	if [ "$SAN_TSAN_OK" = "1" ]; then
		fused_stream tsan gcc tsan
	else
		skip_stream tsan "sanitizer runtime not linkable (see context.txt san_tsan_link_probe)"
	fi
	analysis_stream || true
fi

# --- assemble summary ---------------------------------------------------------------
printf 'gate\tcc\trc\tstatus\treason\n' >"$STAGE/SUMMARY.tsv"
for s in gcc-build gcc clang-build clang asan tsan analysis; do
	[ -f "$STAGE/logs/$s.summary" ] && cat "$STAGE/logs/$s.summary" >>"$STAGE/SUMMARY.tsv"
done
if command -v quota >/dev/null 2>&1; then
	quota -v >"$STAGE/logs/quota_after.txt" 2>&1 || true
else
	echo "quota(1) not available on this node" >"$STAGE/logs/quota_after.txt"
fi

log "ladder summary:"
cat "$STAGE/SUMMARY.tsv"
# Status lives in the 5th column of every summary row (see run_stream/
# skip_stream/analysis_stream writers).
FAILS="$(awk -F'\t' '$5=="status=FAIL"' "$STAGE/SUMMARY.tsv" | wc -l)"
if [ "$FAILS" -ne 0 ]; then
	log "LADDER_FAILED ($FAILS failing gate(s))"
	RC=1
else
	log "LADDER_PASSED (all non-skipped gates green)"
	RC=0
fi

# --- results tarball -----------------------------------------------------------------
(
	cd "$STAGE" &&
		find logs context.txt SUMMARY.tsv -type f -print0 | sort -z |
		xargs -0 sha256sum >SHA256SUMS &&
		tar -czf "$RESULTS_TARBALL" logs context.txt SUMMARY.tsv SHA256SUMS
) || die "tarball creation failed"
log "results tarball: $RESULTS_TARBALL"

exit "$RC"

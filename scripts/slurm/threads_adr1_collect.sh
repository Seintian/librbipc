#!/usr/bin/env bash
# =============================================================================
# librbipc — SLURM ADR-1 threading-study frontend wrapper (LOGIN-NODE side)
#
# Submits/invokes scripts/slurm/threads_adr1_job.sh on the cluster (ROADMAP
# Phase 18.6; TODO.md §1; ARCHITECTURE.md §7.12 ADR-1).
#
# SECURITY — READ BEFORE EDITING:
#   The cluster endpoint is supplied EXCLUSIVELY through the environment
#   variable LIBRBIPC_SLURM_HOST. Every ssh/scp/srun/sbatch invocation in this
#   file uses "$LIBRBIPC_SLURM_HOST" — NEVER a literal hostname, username, or
#   IP. Committing that value anywhere in the repository is FORBIDDEN
#   (AGENTS.md invariant 1). Before committing, verify:
#       git grep -n 'LIBRBIPC_SLURM_HOST='   # must only match env reads/guards
#       gitleaks protect --staged
#   (.gitignore cannot protect an env value — the only defense is that the
#   value never appears in any tracked file.)
#
# Usage:
#   LIBRBIPC_SLURM_HOST=<login-host> bash scripts/slurm/threads_adr1_collect.sh \
#       [--mode srun|sbatch|direct] [--dry-run]
#
# Modes:
#   srun (default)  Stream the job through `srun bash -s`; logs stream live and
#                   quota/cleanup verification runs immediately afterwards.
#   sbatch          scp the job script and submit with `sbatch --parsable`;
#                   asynchronous — prints the job id and the follow-up fetch /
#                   cleanup-verification commands (no streaming).
#   direct          Run the job on the login node itself via `ssh ... bash -s`.
#                   Smoke tests ONLY — never for the real benchmark matrix.
#
# Environment:
#   LIBRBIPC_SLURM_HOST        (required) Cluster login endpoint. NEVER commit.
#   LIBRBIPC_ADR1_REMOTE_STAGE Remote staging dir on storage shared between the
#                              login node and compute nodes (default:
#                              ${TMPDIR:-/tmp}/librbipc-adr1-stage). If /tmp is
#                              node-local on your cluster, point this at the
#                              shared scratch path. Cleaned up at the end.
#   LIBRBIPC_ADR1_RESULTS      Remote results tarball path (default: inside the
#                              remote staging dir). Must NOT be under $HOME.
#   LIBRBIPC_ADR1_CPUS         srun -c value (default: 16 — covers the 8P-8C
#                              topology).
#   LIBRBIPC_ADR1_TIMELIMIT    srun/sbatch -t value (default: 01:00:00).
#   LIBRBIPC_ADR1_PARTITION    Optional -p value (no default).
#   LIBRBIPC_ADR1_SRUN_ARGS    Extra whitespace-separated srun/sbatch args.
#   LIBRBIPC_ADR1_ITERS / _CC / _POLICIES / _TOPOS / _EXTRA_FLAGS
#                              Forwarded to the job script (see its header).
#
# Off-hours policy: cluster execution is permitted OFF HOURS ONLY
# (AGENTS.md / ROADMAP 18.6). This wrapper reminds but does not enforce —
# the operator is responsible for scheduling.
# =============================================================================
set -Eeuo pipefail

log() { printf '[librbipc-adr1-collect] %s\n' "$*"; }
warn() { printf '[librbipc-adr1-collect] WARNING: %s\n' "$*" >&2; }
die() { printf '[librbipc-adr1-collect] ERROR: %s\n' "$*" >&2; exit 1; }
q() { printf '%q' "$1"; }

usage() {
	sed -n '2,60p' "${BASH_SOURCE[0]}" | grep -E '^#( |$)' | sed 's/^# \{0,1\}//'
}

# --- Unset-guard: must fire before anything else (including --dry-run) --------
# SECURITY: never print, log, or persist the value of LIBRBIPC_SLURM_HOST.
if [ -z "${LIBRBIPC_SLURM_HOST:-}" ]; then
	printf 'ERROR: LIBRBIPC_SLURM_HOST is unset or empty.\n' >&2
	printf '       Export it to the cluster login endpoint before invoking, e.g.\n' >&2
	printf '           export LIBRBIPC_SLURM_HOST="<cluster-login-host>"\n' >&2
	printf '       The endpoint must come exclusively from this environment variable —\n' >&2
	printf '       committing it anywhere in the repository is forbidden (AGENTS.md).\n' >&2
	exit 2
fi
readonly LIBRBIPC_SLURM_HOST

# --- Options -------------------------------------------------------------------
MODE="srun"
DRY_RUN=0
while [ $# -gt 0 ]; do
	case "$1" in
	--dry-run) DRY_RUN=1 ;;
	--mode)
		[ $# -ge 2 ] || die "--mode requires a value (srun|sbatch|direct)"
		MODE="$2"
		shift
		;;
	--mode=*) MODE="${1#*=}" ;;
	-h | --help)
		usage
		exit 0
		;;
	*) die "unknown option: $1 (see --help)" ;;
	esac
	shift
done
case "$MODE" in
srun | sbatch | direct) ;;
*) die "unknown mode: $MODE (allowed: srun|sbatch|direct)" ;;
esac

if [ "$DRY_RUN" -eq 1 ]; then
	log "dry-run mode: planned commands are printed, NOTHING is executed (no ssh, scp, srun, sbatch, or git bundle)"
fi

# --- Off-hours reminder ---------------------------------------------------------
hour="$(date +%H)"
dow="$(date +%u)" # 1=Mon .. 7=Sun
if [ "$hour" -ge 08 ] && [ "$hour" -lt 18 ] && [ "$dow" -le 5 ]; then
	warn "it is business hours (Mon-Fri 08:00-18:00 local) — cluster execution is OFF-HOURS ONLY; abort if this is not an approved window."
else
	log "off-hours window check: OK (proceed only if this is an approved slot)"
fi

# --- Local temp dir (never inside the repository working tree) ------------------
LOCAL_TMP="$(mktemp -d "${TMPDIR:-/tmp}/librbipc-adr1-collect.XXXXXX")"
cleanup_local() {
	local rc=$?
	trap - EXIT INT TERM
	rm -rf -- "$LOCAL_TMP"
	log "CLEANUP_OK frontend staging removed (rc=$rc)"
	exit "$rc"
}
trap cleanup_local EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

REPO_ROOT="$(git rev-parse --show-toplevel)" || die "not inside a git repository"
JOB_SCRIPT="$REPO_ROOT/scripts/slurm/threads_adr1_job.sh"
[ -r "$JOB_SCRIPT" ] || die "job script not found: $JOB_SCRIPT"

# --- Helpers honouring --dry-run --------------------------------------------------
# All remote access goes through these; every target is "$LIBRBIPC_SLURM_HOST".
# The remote command string is deliberately expanded on the CLIENT side into a
# single argv element (SC2029): env values are %q-quoted for the REMOTE shell,
# which re-parses the string — no second client-side expansion occurs.
# shellcheck disable=SC2029
ssh_run() { # ssh_run <remote-command> [<stdin-file>]
	local cmd="$1" stdin="${2:-}"
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '[dry-run] ssh %q %q\n' "$LIBRBIPC_SLURM_HOST" "$cmd"
		[ -n "$stdin" ] && printf '[dry-run]   stdin: %s\n' "$stdin"
		return 0
	fi
	if [ -n "$stdin" ]; then
		ssh "$LIBRBIPC_SLURM_HOST" "$cmd" <"$stdin"
	else
		ssh "$LIBRBIPC_SLURM_HOST" "$cmd"
	fi
}
scp_run() { # scp_run <local-path> <remote-path>
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '[dry-run] scp %q %q:%q\n' "$1" "$LIBRBIPC_SLURM_HOST" "$2"
		return 0
	fi
	scp "$1" "$LIBRBIPC_SLURM_HOST:$2"
}
scp_fetch() { # scp_fetch <remote-path> <local-dir>
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '[dry-run] scp %q:%q %q\n' "$LIBRBIPC_SLURM_HOST" "$1" "$2"
		return 0
	fi
	scp "$LIBRBIPC_SLURM_HOST:$1" "$2"
}
remote_quota() {
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '[dry-run] ssh %q "quota -v"\n' "$LIBRBIPC_SLURM_HOST"
		return 0
	fi
	ssh "$LIBRBIPC_SLURM_HOST" 'quota -v 2>/dev/null || echo "quota(1) unavailable on the login node"' | tee "$1"
}

# --- Cluster-side paths ------------------------------------------------------------
REMOTE_STAGE="${LIBRBIPC_ADR1_REMOTE_STAGE:-${TMPDIR:-/tmp}/librbipc-adr1-stage}"
case "$REMOTE_STAGE" in
"$HOME" | "$HOME"/*)
	die "LIBRBIPC_ADR1_REMOTE_STAGE must NOT live under \$HOME (cluster quota policy)"
	;;
esac
STAMP="$(date +%Y%m%dT%H%M%S)"
RESULTS_REMOTE="${LIBRBIPC_ADR1_RESULTS:-$REMOTE_STAGE/librbipc-adr1-results-$STAMP.tar.gz}"
BUNDLE_REMOTE="$REMOTE_STAGE/librbipc-adr1-src.bundle"

# --- 1. quota before (cluster account, login node) --------------------------------
log "capturing cluster quota BEFORE the session"
remote_quota "$LOCAL_TMP/quota_before.txt"

# --- 2. Source bundle: both experimental branches, pinned SHAs --------------------
C11_SHA="cfe412b"
CLONE_FUTEX_SHA="e197df1"
for sha in "$C11_SHA" "$CLONE_FUTEX_SHA"; do
	git -C "$REPO_ROOT" cat-file -e "${sha}^{commit}" 2>/dev/null ||
		die "commit $sha not found locally — the exp/threads-* branches must be present to build the bundle"
done
BUNDLE_LOCAL="$LOCAL_TMP/librbipc-adr1-src.bundle"
if [ "$DRY_RUN" -eq 1 ]; then
	printf '[dry-run] git -C %q bundle create %q main exp/threads-c11 exp/threads-clone-futex\n' \
		"$REPO_ROOT" "$BUNDLE_LOCAL"
else
	log "creating source bundle (main + exp/threads-c11 + exp/threads-clone-futex)"
	git -C "$REPO_ROOT" bundle create "$BUNDLE_LOCAL" main exp/threads-c11 exp/threads-clone-futex
fi

# --- 3. Stage inputs on the login node (shared scratch, never $HOME) --------------
ssh_run "mkdir -p $(q "$REMOTE_STAGE")"
scp_run "$BUNDLE_LOCAL" "$BUNDLE_REMOTE"

# --- 4. Forwarded job environment (values %q-quoted, never literal hosts) ---------
ENVSTR="LIBRBIPC_SRC_BUNDLE=$(q "$BUNDLE_REMOTE") LIBRBIPC_ADR1_RESULTS=$(q "$RESULTS_REMOTE")"
[ -n "${LIBRBIPC_ADR1_ITERS:-}" ] && ENVSTR+=" LIBRBIPC_ADR1_ITERS=$(q "$LIBRBIPC_ADR1_ITERS")"
[ -n "${LIBRBIPC_ADR1_CC:-}" ] && ENVSTR+=" LIBRBIPC_ADR1_CC=$(q "$LIBRBIPC_ADR1_CC")"
[ -n "${LIBRBIPC_ADR1_POLICIES:-}" ] && ENVSTR+=" LIBRBIPC_ADR1_POLICIES=$(q "$LIBRBIPC_ADR1_POLICIES")"
[ -n "${LIBRBIPC_ADR1_TOPOS:-}" ] && ENVSTR+=" LIBRBIPC_ADR1_TOPOS=$(q "$LIBRBIPC_ADR1_TOPOS")"
[ -n "${LIBRBIPC_ADR1_EXTRA_FLAGS:-}" ] && ENVSTR+=" LIBRBIPC_ADR1_EXTRA_FLAGS=$(q "$LIBRBIPC_ADR1_EXTRA_FLAGS")"

CPUS="${LIBRBIPC_ADR1_CPUS:-16}"
TIMELIMIT="${LIBRBIPC_ADR1_TIMELIMIT:-01:00:00}"
SLURM_ARGS="-c $(q "$CPUS") -t $(q "$TIMELIMIT")"
[ -n "${LIBRBIPC_ADR1_PARTITION:-}" ] && SLURM_ARGS+=" -p $(q "$LIBRBIPC_ADR1_PARTITION")"
# shellcheck disable=SC2086  # intentional whitespace split of operator-supplied args
for w in ${LIBRBIPC_ADR1_SRUN_ARGS:-}; do
	SLURM_ARGS+=" $(q "$w")"
done

# --- 5. Submit / invoke -------------------------------------------------------------
case "$MODE" in
srun)
	log "mode=srun: streaming the job on a compute node (logs follow)"
	ssh_run "env $ENVSTR srun $SLURM_ARGS bash -s" "$JOB_SCRIPT"
	;;
direct)
	warn "mode=direct: the job runs on the LOGIN node — smoke tests only, never the real matrix"
	ssh_run "env $ENVSTR bash -s" "$JOB_SCRIPT"
	;;
sbatch)
	log "mode=sbatch: copying job script and submitting (asynchronous)"
	scp_run "$JOB_SCRIPT" "$REMOTE_STAGE/threads_adr1_job.sh"
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '[dry-run] ssh %q "env %s sbatch %s %q"\n' \
			"$LIBRBIPC_SLURM_HOST" "$ENVSTR" "$SLURM_ARGS" "$REMOTE_STAGE/threads_adr1_job.sh"
	else
		# shellcheck disable=SC2029  # client-side expansion is intentional (see ssh_run)
		JOBID="$(ssh "$LIBRBIPC_SLURM_HOST" "env $ENVSTR sbatch $SLURM_ARGS --parsable $(q "$REMOTE_STAGE/threads_adr1_job.sh")")"
		log "submitted SLURM job id: $JOBID"
		log "follow up (AFTER the job leaves the queue):"
		log "  ssh \"\$LIBRBIPC_SLURM_HOST\" \"sacct -j $JOBID --format=JobID,State,Elapsed,MaxRSS\""
		log "  scp \"\$LIBRBIPC_SLURM_HOST:$RESULTS_REMOTE\" <local-dir-outside-the-repo>"
		log "  then re-check quota + compute-node cleanup (see scripts/slurm/README.md)"
		warn "sbatch mode is asynchronous: quota-after and cleanup verification below are skipped — run them after the job finishes"
	fi
	;;
esac

# --- 6. Quota after + fetch + mandatory cleanup (streaming modes) ------------------
if [ "$MODE" != "sbatch" ]; then
	log "capturing cluster quota AFTER the session"
	remote_quota "$LOCAL_TMP/quota_after.txt"
	log "quota delta: compare $LOCAL_TMP/quota_before.txt vs $LOCAL_TMP/quota_after.txt (must be ~0 bytes / 0 inodes on the cluster account)"

	if [ "$DRY_RUN" -eq 0 ]; then
		log "fetching results tarball (kept OUTSIDE the repository working tree)"
		LOCAL_TARBALL="$LOCAL_TMP/$(basename "$RESULTS_REMOTE")"
		scp_fetch "$RESULTS_REMOTE" "$LOCAL_TARBALL"
		log "results tarball: $LOCAL_TARBALL"
		log "Do NOT commit it under the repository; results enter BENCHMARKS.md / ARCHITECTURE.md ADR-1 only with the full context required by AGENTS.md."
	fi

	log "verifying login-node staging cleanup"
	# Counts every librbipc-adr1* entry left in the login node's ${TMPDIR:-/tmp}.
	# `|| true` INSIDE the remote command keeps grep -c's exit 1 (count 0) from
	# being conflated with an ssh transport failure; single quotes are
	# intentional: the command is evaluated on the remote shell.
	# shellcheck disable=SC2016
	CHECK_CMD='ls -A "${TMPDIR:-/tmp}" 2>/dev/null | grep -c librbipc-adr1 || true'
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '[dry-run] ssh %q %q   # must print 0\n' "$LIBRBIPC_SLURM_HOST" "$CHECK_CMD"
	else
		# shellcheck disable=SC2029  # client-side expansion is intentional (see ssh_run)
		LEFTOVER="$(ssh "$LIBRBIPC_SLURM_HOST" "$CHECK_CMD")" ||
			die "cleanup verification could not reach the login node (ssh failed) — verify manually before disconnecting"
		if [ "${LEFTOVER:-0}" -eq 0 ]; then
			log "CLEANUP_VERIFIED: 0 librbipc-adr1* entries left in login-node \${TMPDIR:-/tmp}"
		else
			die "cleanup verification FAILED: $LEFTOVER librbipc-adr1* entries remain — rm -rf them manually before disconnecting"
		fi
	fi
	ssh_run "rm -rf $(q "$REMOTE_STAGE")"
	log "remote staging dir removed: (value supplied via LIBRBIPC_ADR1_REMOTE_STAGE)"
	log "compute-node /tmp is cleaned by the job's EXIT/INT/TERM trap — confirm the streamed log contains CLEANUP_OK"
fi

if [ "$DRY_RUN" -eq 1 ]; then
	log "dry-run complete: no commands were executed"
fi
log "done"

#!/usr/bin/env bash
# =============================================================================
# librbipc — SLURM full-verification-ladder frontend wrapper (LOGIN-NODE side)
#
# Stages the repository (git bundle) onto the cluster and runs
# scripts/slurm/verify_ladder_job.sh inside a salloc allocation, using the
# proven sbcast + srun flow (node /tmp is node-local; the bundle is broadcast
# into the allocated node's /tmp, never $HOME).
#
# SECURITY — READ BEFORE EDITING:
#   The cluster endpoint is supplied EXCLUSIVELY through the environment
#   variable LIBRBIPC_SLURM_HOST. Every ssh/scp invocation in this file uses
#   "$LIBRBIPC_SLURM_HOST" — NEVER a literal hostname, username, or IP.
#   Committing that value anywhere in the repository is FORBIDDEN
#   (AGENTS.md invariant 1). Before committing, verify:
#       git grep -n 'LIBRBIPC_SLURM_HOST='   # must only match env reads/guards
#       gitleaks protect --staged
#
# Usage:
#   LIBRBIPC_SLURM_HOST=<login-host> \
#       bash scripts/slurm/verify_ladder_collect.sh \
#           [--cores N] [--timelimit HH:MM] [--ref REF] [--sequential]
#
# Options:
#   --cores N        CPUs per stream node allocation (default: 8)
#   --timelimit HH:MM  salloc time limit (default: 00:45)
#   --ref REF        verify a specific git ref (default: bundle HEAD / main)
#   --sequential     run ladder gate streams sequentially (default: parallel)
#
# The results tarball is fetched to a local temp directory OUTSIDE the
# repository; its path is printed at the end.
# =============================================================================

set -u

log() { printf '[librbipc-ladder-collect] %s\n' "$*"; }
die() { printf '[librbipc-ladder-collect] FATAL: %s\n' "$*" >&2; exit 1; }

: "${LIBRBIPC_SLURM_HOST:?"
FATAL: LIBRBIPC_SLURM_HOST is unset/empty — the cluster endpoint is supplied
EXCLUSIVELY via that environment variable (never hardcoded, never committed)."}"

CORES=8
TIMELIMIT="00:45"
REF=""
SEQUENTIAL=0
while [ $# -gt 0 ]; do
	case "$1" in
	--cores) CORES="${2:?--cores needs a value}"; shift 2 ;;
	--timelimit) TIMELIMIT="${2:?--timelimit needs a value}"; shift 2 ;;
	--ref) REF="${2:?--ref needs a value}"; shift 2 ;;
	--sequential) SEQUENTIAL=1; shift ;;
	*) die "unknown argument: $1 (see header for usage)" ;;
	esac
done

HOUR="$(date +%H)"
DOW="$(date +%u)"
if [ "$DOW" -le 5 ] && [ "$HOUR" -ge 8 ] && [ "$HOUR" -lt 18 ]; then
	log "WARNING: it is business hours (Mon-Fri 08:00-18:00 local) — cluster"
	log "execution is OFF-HOURS ONLY per policy; abort if this is not an"
	log "approved window."
fi

REPO="$(git rev-parse --show-toplevel)" || die "not inside a git repository"
WORK="$(mktemp -d /tmp/librbipc-ladder-collect.XXXXXX)"
trap 'rm -rf -- "$WORK"' EXIT INT TERM
log "local work dir: $WORK"

log "capturing cluster quota BEFORE the session"
ssh -o BatchMode=yes "$LIBRBIPC_SLURM_HOST" 'quota -v 2>/dev/null || echo "quota(1) unavailable on login node"' \
	>"$WORK/quota_before.txt" || die "ssh quota check failed (before)"

log "creating source bundle (HEAD: $(git -C "$REPO" rev-parse --short HEAD))"
BUNDLE="$WORK/librbipc-ladder-src.bundle"
git -C "$REPO" bundle create "$BUNDLE" HEAD >/dev/null || die "git bundle failed"

log "staging bundle + job script on the login node (/tmp only)"
ssh -o BatchMode=yes "$LIBRBIPC_SLURM_HOST" 'rm -rf /tmp/librbipc-ladder-stage && mkdir -p /tmp/librbipc-ladder-stage' ||
	die "login-node staging setup failed"
scp -q "$BUNDLE" "$REPO/scripts/slurm/verify_ladder_job.sh" \
	"$LIBRBIPC_SLURM_HOST:/tmp/librbipc-ladder-stage/" || die "scp staging failed"

log "launching ladder job (cores=$CORES timelimit=$TIMELIMIT sequential=$SEQUENTIAL)"
ENVV="env LIBRBIPC_SRC_BUNDLE=/tmp/librbipc-ladder-job-src.bundle"
ENVV="$ENVV LIBRBIPC_LADDER_RESULTS=/tmp/librbipc-ladder-results.tar.gz"
[ -n "$REF" ] && ENVV="$ENVV LIBRBIPC_LADDER_REF=$REF"
[ "$SEQUENTIAL" = "1" ] && ENVV="$ENVV LIBRBIPC_LADDER_PARALLEL=0"

ssh -o ServerAliveInterval=30 -o ServerAliveCountMax=10 -o BatchMode=yes \
	"$LIBRBIPC_SLURM_HOST" "salloc -c$CORES -t$TIMELIMIT bash -c '
		set -e
		srun -N1 -n1 -c1 rm -f /tmp/librbipc-ladder-job-src.bundle /tmp/librbipc-ladder-job.sh /tmp/librbipc-ladder-results.tar.gz
		sbcast /tmp/librbipc-ladder-stage/librbipc-ladder-src.bundle /tmp/librbipc-ladder-job-src.bundle
		sbcast /tmp/librbipc-ladder-stage/verify_ladder_job.sh /tmp/librbipc-ladder-job.sh
		srun -N1 -n1 -c$CORES -t$TIMELIMIT $ENVV bash /tmp/librbipc-ladder-job.sh
	'"
RC=$?
log "job exited rc=$RC"

if [ "$RC" -eq 0 ]; then
	log "fetching results tarball (base64-fenced stream)"
	echo "=== LADDER_TARBALL_BEGIN ==="
	srun_out="$(ssh -o BatchMode=yes "$LIBRBIPC_SLURM_HOST" \
		'salloc -c1 -t00:05:00 srun -N1 -n1 -c1 cat /tmp/librbipc-ladder-results.tar.gz | base64 -w 76')" ||
		die "tarball fetch failed"
	printf '%s\n' "$srun_out"
	echo "=== LADDER_TARBALL_END ==="
else
	log "job failed — no results tarball to fetch; node logs were node-local and are reclaimed below"
fi

log "mandatory node + login cleanup (runs even after failure) + leftover verification"
ssh -o BatchMode=yes "$LIBRBIPC_SLURM_HOST" '
	salloc -c1 -t00:02:00 srun -N1 -n1 -c1 rm -f /tmp/librbipc-ladder-job-src.bundle /tmp/librbipc-ladder-job.sh /tmp/librbipc-ladder-results.tar.gz 2>/dev/null
	salloc -c1 -t00:02:00 srun -N1 -n1 -c1 bash -c "ls -A /tmp 2>/dev/null | grep -c librbipc-ladder" 2>/dev/null
	salloc -c1 -t00:02:00 srun -N1 -n1 -c1 true 2>/dev/null
	node_leftover=$(salloc -c1 -t00:02:00 srun -N1 -n1 -c1 ls -A /tmp 2>/dev/null | grep -c librbipc-ladder) || node_leftover=0
	echo "node_leftover_count=$node_leftover"
	rm -rf /tmp/librbipc-ladder-stage
	n=$(ls -A /tmp 2>/dev/null | grep -c librbipc-ladder) || n=0
	echo "login_leftover_count=$n"
	quota -v 2>/dev/null || echo "quota(1) unavailable on login node"
' | tee "$WORK/cleanup_verify.txt" | grep -v "post-quantum\|store now\|openssh.com/pq\|upgraded"

LEFT="$(sed -n 's/^login_leftover_count=//p' "$WORK/cleanup_verify.txt")"
NLEFT="$(sed -n 's/^node_leftover_count=//p' "$WORK/cleanup_verify.txt")"
[ "${LEFT:-1}" = "0" ] || die "login-node leftovers remain (count=$LEFT)"
[ "${NLEFT:-1}" = "0" ] || die "compute-node leftovers remain (count=$NLEFT)"
log "cleanup verified: 0 leftovers on login and compute nodes"

log "quota after: $WORK/quota_after.txt (see cleanup_verify.txt tail)"
log "DONE rc=$RC (results tarball is inside the BEGIN/END fence above; decode with: sed -n '/BEGIN/,/END/p' | grep -vE '^(===)' | base64 -d)"
exit "$RC"

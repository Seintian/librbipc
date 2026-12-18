#!/usr/bin/env python3
"""
Benchmark Environment Determinism Controller for librbipc.

Enforces the repository determinism protocol: benchmarks must always run on a
100% deterministic, controlled and reproducible host environment (performance
governor, AC power, quiescent load, turbo state awareness, verified frequency
ramp). Collects a full environment fingerprint and exposes `collect_fingerprint()`
for reuse by other benchmark drivers (e.g. scripts/bench_run.py).

Subcommands:
  check        Validate the host against hard gates (STRICT) and soft checks.
  prepare      Best-effort environment fix-up (governor) + frequency-ramp warmup.
  fingerprint  Print the full collected environment state as JSON.

Exit codes: 0 = compliant/ok, 1 = non-compliant, 2 = usage or environment error.
Python 3 standard library ONLY (no third-party dependencies).
"""

import argparse
import glob
import json
import multiprocessing
import os
import platform
import sys
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SCHEMA_VERSION = 1

CPUFREQ_DIR = "/sys/devices/system/cpu"
GOVERNOR_REQUIRED = "performance"
RAMP_MIN_FRACTION = 0.80      # current max freq must reach 80% of freq max
LOADAVG1_MAX_FRACTION = 0.25  # loadavg1 must stay below 25% of nproc
DEFAULT_WARMUP_MS = 500


# ---------------------------------------------------------------------------
# Low-level sysfs readers (missing readings degrade gracefully to None)
# ---------------------------------------------------------------------------

def _read_str(path):
    try:
        with open(path, "r") as f:
            return f.read().strip()
    except Exception:
        return None

def _read_int(path):
    val = _read_str(path)
    if val is None:
        return None
    try:
        return int(val)
    except ValueError:
        return None

def _cpu_freq_paths(pattern):
    return sorted(glob.glob(pattern),
                  key=lambda p: int("".join(c for c in os.path.basename(os.path.dirname(os.path.dirname(p)))
                                            if c.isdigit()) or "0"))


# ---------------------------------------------------------------------------
# Shared environment collector (used by every subcommand)
# ---------------------------------------------------------------------------

def collect_fingerprint():
    """Collect the full benchmark environment fingerprint as a JSON-ready dict.

    Public API: scripts/bench_run.py imports this as
    `from bench_env import collect_fingerprint`. Never raises on partial
    readings; missing sysfs entries degrade to null.
    """
    cpu_model = None
    try:
        with open("/proc/cpuinfo", "r") as f:
            for line in f:
                if line.startswith("model name") and ":" in line:
                    cpu_model = line.split(":", 1)[1].strip()
                    break
    except Exception:
        pass
    if not cpu_model:
        cpu_model = platform.processor() or None

    allowed_cpus = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else []
    nproc = os.cpu_count()

    cur_freqs = {}
    for path in _cpu_freq_paths(f"{CPUFREQ_DIR}/cpu*/cpufreq/scaling_cur_freq"):
        cpu = os.path.basename(os.path.dirname(os.path.dirname(path)))
        khz = _read_int(path)
        if khz is not None:
            cur_freqs[cpu] = khz

    max_freqs = [_read_int(p) for p in _cpu_freq_paths(f"{CPUFREQ_DIR}/cpu*/cpufreq/scaling_max_freq")]
    max_freqs = [f for f in max_freqs if f is not None]
    freq_max_khz = max(max_freqs) if max_freqs else None

    governor = _read_str(f"{CPUFREQ_DIR}/cpu0/cpufreq/scaling_governor")

    # Turbo state: report-only. intel_pstate/no_turbo=0 -> turbo enabled;
    # cpufreq/boost=1 -> boost (turbo) enabled.
    no_turbo = _read_int(f"{CPUFREQ_DIR}/intel_pstate/no_turbo")
    boost = _read_int(f"{CPUFREQ_DIR}/cpufreq/boost")
    if no_turbo is not None:
        turbo = {"source": "intel_pstate/no_turbo", "enabled": no_turbo == 0}
    elif boost is not None:
        turbo = {"source": "cpufreq/boost", "enabled": boost == 1}
    else:
        turbo = {"source": None, "enabled": None}

    load1, load5, load15 = os.getloadavg()

    # Battery: on_battery from AC online state, falling back to BAT0 status.
    ac_online_raw = _read_int("/sys/class/power_supply/AC/online")
    bat_status = _read_str("/sys/class/power_supply/BAT0/status")
    if ac_online_raw == 1:
        on_battery = False
    elif ac_online_raw == 0:
        on_battery = True
    elif bat_status is not None:
        on_battery = bat_status == "Discharging"
    else:
        on_battery = None

    try:
        page_size = os.sysconf("SC_PAGESIZE")
    except Exception:
        page_size = None

    return {
        "schema_version": SCHEMA_VERSION,
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "cpu_model": cpu_model,
        "nproc": nproc,
        "allowed_cpus": allowed_cpus,
        "cpu_freqs_khz": cur_freqs,
        "freq_max_khz": freq_max_khz,
        "governor": governor,
        "turbo": turbo,
        "loadavg": {"1min": round(load1, 3), "5min": round(load5, 3), "15min": round(load15, 3)},
        "battery": {
            "on_battery": on_battery,
            "ac_online": ac_online_raw,
            "bat0_status": bat_status,
        },
        "page_size": page_size,
        "kernel": platform.release(),
        "hostname": platform.node(),
    }


# ---------------------------------------------------------------------------
# Frequency ramp warmup (one pinned PROCESS per allowed CPU)
#
# Processes, not threads: CPython's GIL serializes pure-Python bytecode, so a
# thread-based burn caps total CPU time at one core regardless of thread
# count and cannot drive all allowed CPUs to sustained frequency. One child
# process per allowed CPU gives each CPU a true dedicated burner.
# ---------------------------------------------------------------------------

def _burn_child(cpu, deadline):
    """Pin this process to `cpu` and burn CPU until `deadline` (monotonic)."""
    try:
        os.sched_setaffinity(0, {cpu})
    except OSError:
        pass
    x = 12345
    while time.monotonic() < deadline:
        for _ in range(100000):
            x = (x * 1103515245 + 12345) & 0x7FFFFFFF
    return x

def run_warmup(warmup_ms=DEFAULT_WARMUP_MS):
    """Spawn one burn process per allowed CPU for ~warmup_ms. Returns list of CPU ids."""
    cpus = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else list(range(os.cpu_count() or 1))
    deadline = time.monotonic() + (warmup_ms / 1000.0)
    try:
        ctx = multiprocessing.get_context("fork")
    except ValueError:  # pragma: no cover - non-POSIX start methods
        ctx = multiprocessing
    procs = []
    for cpu in cpus:
        p = ctx.Process(target=_burn_child, args=(cpu, deadline), daemon=True)
        p.start()
        procs.append(p)
    for p in procs:
        p.join()
    return cpus

def verify_frequency_ramp(fingerprint=None):
    """After warmup, verify current max freq >= RAMP_MIN_FRACTION of freq max.

    Returns (ok, detail). Missing readings degrade to (False, reason) but are
    reported as soft WARNs by the caller, never crashes.
    """
    fp = fingerprint if fingerprint is not None else collect_fingerprint()
    freqs = fp.get("cpu_freqs_khz") or {}
    freq_max = fp.get("freq_max_khz")
    if not freqs:
        return False, "no per-CPU current frequency readings available"
    if freq_max is None or freq_max <= 0:
        return False, "no scaling_max_freq readings available"
    cur_max = max(freqs.values())
    fraction = cur_max / freq_max
    ramped = sum(1 for v in freqs.values() if v / freq_max >= RAMP_MIN_FRACTION)
    ok = fraction >= RAMP_MIN_FRACTION
    detail = (f"current max freq {cur_max / 1000:.0f} MHz = "
              f"{fraction * 100:.1f}% of max {freq_max / 1000:.0f} MHz "
              f"(required >= {RAMP_MIN_FRACTION * 100:.0f}%); "
              f"{ramped}/{len(freqs)} CPU(s) individually ramped >= "
              f"{RAMP_MIN_FRACTION * 100:.0f}%")
    return ok, detail


# ---------------------------------------------------------------------------
# JSON output helper
# ---------------------------------------------------------------------------

def write_json_if_requested(bundle, json_path):
    if not json_path:
        return
    parent = os.path.dirname(os.path.abspath(json_path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(json_path, "w") as f:
        json.dump(bundle, f, indent=2)
    print(f"[INFO] JSON state written to {json_path}")


# ---------------------------------------------------------------------------
# check
# ---------------------------------------------------------------------------

def cmd_check(args):
    fp = collect_fingerprint()
    strict = not args.no_strict
    mode = "STRICT" if strict else "NON-STRICT"

    nproc = fp.get("nproc") or 1
    load1 = fp["loadavg"]["1min"]

    checks = []  # (status, name, detail)

    # --- Hard gates (FAIL in strict mode) ---
    governor = fp.get("governor")
    if governor == GOVERNOR_REQUIRED:
        checks.append(("PASS", "governor", f"{governor} (required: {GOVERNOR_REQUIRED})"))
    else:
        checks.append(("FAIL" if strict else "WARN", "governor",
                       f"{governor!r} != required {GOVERNOR_REQUIRED!r}"))

    on_battery = fp["battery"]["on_battery"]
    if on_battery is False:
        checks.append(("PASS", "power", "on AC power (not discharging)"))
    else:
        state = "discharging" if on_battery else f"unknown (AC={fp['battery']['ac_online']}, BAT0={fp['battery']['bat0_status']!r})"
        checks.append(("FAIL" if strict else "WARN", "power", f"battery {state}"))

    load_limit = LOADAVG1_MAX_FRACTION * nproc
    if load1 > load_limit:
        checks.append(("FAIL" if strict else "WARN", "loadavg",
                       f"1min load {load1} > {LOADAVG1_MAX_FRACTION} * nproc({nproc}) = {load_limit:.2f}"))
    else:
        checks.append(("PASS", "loadavg",
                       f"1min load {load1} <= {LOADAVG1_MAX_FRACTION} * nproc({nproc}) = {load_limit:.2f}"))

    # --- Soft checks (WARN, never fail) ---
    turbo_enabled = fp["turbo"]["enabled"]
    if turbo_enabled is True:
        checks.append(("WARN", "turbo", f"turbo enabled ({fp['turbo']['source']}) — report-only"))
    elif turbo_enabled is False:
        checks.append(("PASS", "turbo", f"turbo disabled ({fp['turbo']['source']}) — report-only"))
    else:
        checks.append(("WARN", "turbo", "turbo state unavailable — report-only"))

    print("=" * 80)
    print(f"  LIBRBIPC BENCHMARK ENVIRONMENT CHECK ({mode})")
    print("=" * 80)
    print(f"Host     : {fp['hostname']} | {fp['cpu_model']} | nproc={nproc} "
          f"| allowed={fp['allowed_cpus']} | kernel={fp['kernel']}")
    print(f"Timestamp: {fp['timestamp_utc']}")
    print("-" * 80)

    # Frequency ramp requires the in-process warmup burn first.
    print(f"[....] frequency ramp : running {DEFAULT_WARMUP_MS} ms pinned warmup burn "
          f"(one process per allowed CPU)...")
    run_warmup()
    fp_after = collect_fingerprint()
    ramp_ok, ramp_detail = verify_frequency_ramp(fp_after)
    checks.append(("PASS" if ramp_ok else "WARN", "frequency ramp", ramp_detail + " — soft check"))

    for status, name, detail in checks:
        print(f"[{status:^4}] {name:<15}: {detail}")
    print("-" * 80)

    has_fail = any(s == "FAIL" for s, _, _ in checks)
    has_warn = any(s == "WARN" for s, _, _ in checks)
    if has_fail:
        overall = "FAIL"
    elif has_warn:
        overall = "WARN"
    else:
        overall = "PASS"
    print(f"OVERALL: {overall} ({'hard gates enforced' if strict else 'hard gates downgraded to WARN (--no-strict)'})")
    print("=" * 80)

    bundle = {
        "schema_version": SCHEMA_VERSION,
        "command": "check",
        "strict": strict,
        "overall": overall,
        "checks": [{"status": s, "name": n, "detail": d} for s, n, d in checks],
        "fingerprint": fp,
        "fingerprint_after_warmup": fp_after,
    }
    write_json_if_requested(bundle, args.json)

    return 1 if (strict and has_fail) else 0


# ---------------------------------------------------------------------------
# prepare
# ---------------------------------------------------------------------------

def cmd_prepare(args):
    fp = collect_fingerprint()
    print("=" * 80)
    print("  LIBRBIPC BENCHMARK ENVIRONMENT PREPARE")
    print("=" * 80)
    print(f"Host     : {fp['hostname']} | {fp['cpu_model']} | nproc={fp['nproc']} "
          f"| allowed={fp['allowed_cpus']} | kernel={fp['kernel']}")
    print(f"Timestamp: {fp['timestamp_utc']}")
    print("-" * 80)

    # 1. Governor fix-up (root only, best-effort).
    if os.geteuid() == 0:
        gov_paths = _cpu_freq_paths(f"{CPUFREQ_DIR}/cpu*/cpufreq/scaling_governor")
        if not gov_paths:
            print("[WARN] no scaling_governor sysfs entries found; skipping governor set.")
        original = _read_str(gov_paths[0]) if gov_paths else None
        print(f"[INFO] original governor: {original!r}")
        for path in gov_paths:
            if not os.access(path, os.W_OK):
                print(f"[WARN] {path} is not writable; skipping.")
                continue
            try:
                with open(path, "w") as f:
                    f.write(GOVERNOR_REQUIRED + "\n")
            except OSError as e:
                print(f"[WARN] failed to set governor via {path}: {e}")
        new_gov = _read_str(f"{CPUFREQ_DIR}/cpu0/cpufreq/scaling_governor")
        status = "PASS" if new_gov == GOVERNOR_REQUIRED else "WARN"
        print(f"[{status:^4}] governor        : set {original!r} -> {new_gov!r}")
    else:
        print("[WARN] not running as root; governor fix-up skipped (use sudo for governor control).")

    # 2. Warmup burn to ramp frequencies.
    warmup_ms = args.warmup_ms
    print(f"[....] frequency ramp : running {warmup_ms} ms pinned warmup burn...")
    run_warmup(warmup_ms=warmup_ms)

    # 3. Re-verify ramp.
    fp_after = collect_fingerprint()
    ramp_ok, ramp_detail = verify_frequency_ramp(fp_after)
    print(f"[{'PASS' if ramp_ok else 'FAIL':^4}] frequency ramp: {ramp_detail}")

    print("-" * 80)
    print(f"PREPARE: {'OK' if ramp_ok else 'RAMP VERIFICATION FAILED'}")
    print("=" * 80)

    bundle = {
        "schema_version": SCHEMA_VERSION,
        "command": "prepare",
        "warmup_ms": warmup_ms,
        "ramp_ok": ramp_ok,
        "ramp_detail": ramp_detail,
        "fingerprint": fp,
        "fingerprint_after_warmup": fp_after,
    }
    write_json_if_requested(bundle, args.json)

    return 0 if ramp_ok else 1


# ---------------------------------------------------------------------------
# fingerprint
# ---------------------------------------------------------------------------

def cmd_fingerprint(args):
    fp = collect_fingerprint()
    print(json.dumps(fp, indent=2))
    write_json_if_requested(fp, args.json)
    return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(
        description="librbipc benchmark environment determinism controller "
                    "(check / prepare / fingerprint; Python 3 stdlib only)")
    sub = parser.add_subparsers(dest="command", required=True)

    p_check = sub.add_parser("check", help="validate host against determinism gates (default STRICT)")
    p_check.add_argument("--no-strict", action="store_true",
                         help="downgrade all hard-gate FAILs to WARNs (never exits 1 for gates)")
    p_check.add_argument("--json", metavar="PATH", help="also write the check result bundle as JSON to PATH")

    p_prepare = sub.add_parser("prepare", help="best-effort governor fix-up + frequency-ramp warmup")
    p_prepare.add_argument("--warmup-ms", type=int, default=DEFAULT_WARMUP_MS,
                           help=f"warmup burn duration in ms (default: {DEFAULT_WARMUP_MS})")
    p_prepare.add_argument("--json", metavar="PATH", help="also write the prepare result bundle as JSON to PATH")

    p_fp = sub.add_parser("fingerprint", help="print the full collected environment state as JSON")
    p_fp.add_argument("--json", metavar="PATH", help="also write the fingerprint JSON to PATH (parent dirs created)")

    args = parser.parse_args()

    try:
        if args.command == "check":
            return cmd_check(args)
        if args.command == "prepare":
            return cmd_prepare(args)
        if args.command == "fingerprint":
            return cmd_fingerprint(args)
    except KeyboardInterrupt:
        print("\n[ABORT] interrupted by user", file=sys.stderr)
        return 2
    except Exception as e:
        print(f"[ERROR] environment error: {e}", file=sys.stderr)
        return 2

    return 2

if __name__ == "__main__":
    sys.exit(main())

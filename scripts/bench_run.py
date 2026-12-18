#!/usr/bin/env python3
"""Deterministic repetition runner for librbipc benchmarks.

Runs a measured command N times sequentially, extracts a per-run metric
(from a results JSON the command overwrites each run, or from wall time),
computes run-to-run stability statistics, and gates on the coefficient of
variation so that only stable ("100% deterministic, controlled and
reproducible") repetitions pass.

Python 3 stdlib only.

Usage:
    scripts/bench_run.py [OPTIONS] -- CMD ARGS... [OPTIONS after --]

Runner options (may appear before or after the bare ``--`` separator; the
measured command is everything after ``--`` that is not a runner option):
    --reps N            number of sequential repetitions (default: 3)
    --max-cv PCT        maximum allowed coefficient of variation in percent
                        (default: 5.0)
    --tag LABEL         free-form label recorded in the envelope (default: "")
    --results-json PATH results JSON the measured command overwrites each run;
                        the metric is read fresh from it after every run
    --metric-key KEY    dotted path of the metric inside the results JSON
                        (default: "throughput_mops"; e.g. "result.throughput_mops")
    --json-out PATH     where to write the envelope JSON (also printed on stdout)
    --help              show this help

Exit codes:
    0  all runs succeeded and cv_pct <= --max-cv
    1  any run exited non-zero, metric extraction failed for every run, or
       cv_pct > --max-cv
"""

import argparse
import json
import os
import platform
import statistics
import subprocess
import sys
import time

SCHEMA_VERSION = 1
DEFAULT_REPS = 3
DEFAULT_MAX_CV = 5.0
DEFAULT_METRIC_KEY = "result.throughput_mops"
STDERR_TAIL_CHARS = 2000

# Script's own directory, so `bench_env` (same scripts/ directory) is importable
# regardless of the caller's CWD.
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

# Value-taking runner options: name -> value converter.
VALUE_OPTS = {
    "--reps": int,
    "--max-cv": float,
    "--tag": str,
    "--results-json": str,
    "--metric-key": str,
    "--json-out": str,
}
FLAG_OPTS = {"--help"}


def _usage():
    return __doc__.strip()


def parse_argv(argv):
    """Split argv into runner options and the measured command.

    The bare ``--`` separates runner options from the measured command: the
    command is everything after the first ``--``. Runner options are
    recognized on either side of ``--``; on the command side, recognized
    runner options (and their values) are extracted, and the remaining
    tokens, in order, form the command.
    """
    opts = {
        "reps": DEFAULT_REPS,
        "max_cv": DEFAULT_MAX_CV,
        "tag": "",
        "results_json": None,
        "metric_key": DEFAULT_METRIC_KEY,
        "json_out": None,
        "help": False,
    }
    cmd = []

    sep = argv.index("--") if "--" in argv else None
    sides = [argv] if sep is None else [argv[:sep], argv[sep + 1:]]

    for side_idx, side in enumerate(sides):
        i = 0
        while i < len(side):
            tok = side[i]
            if tok in FLAG_OPTS:
                if tok == "--help":
                    opts["help"] = True
                i += 1
                continue
            if tok in VALUE_OPTS:
                if i + 1 >= len(side):
                    raise SystemExit(
                        "error: %s requires a value\n\n%s" % (tok, _usage()))
                try:
                    value = VALUE_OPTS[tok](side[i + 1])
                except ValueError:
                    raise SystemExit(
                        "error: invalid value for %s: %r\n\n%s"
                        % (tok, side[i + 1], _usage()))
                key = {"--reps": "reps", "--max-cv": "max_cv",
                       "--tag": "tag", "--results-json": "results_json",
                       "--metric-key": "metric_key",
                       "--json-out": "json_out"}[tok]
                opts[key] = value
                i += 2
                continue
            if tok.startswith("--") and side_idx == 0:
                raise SystemExit(
                    "error: unknown option %s\n\n%s" % (tok, _usage()))
            # Command token (only meaningful after "--").
            if sep is None:
                raise SystemExit(
                    "error: no '--' separator; the measured command must "
                    "follow a bare '--'\n\n%s" % _usage())
            cmd.append(tok)
            i += 1

    if opts["help"]:
        print(_usage())
        raise SystemExit(0)
    if not cmd:
        raise SystemExit(
            "error: empty measured command; usage: bench_run.py [OPTIONS] "
            "-- CMD ARGS...\n\n%s" % _usage())
    if opts["reps"] < 1:
        raise SystemExit("error: --reps must be >= 1")
    if opts["reps"] < 3:
        print("[WARN] --reps=%d is below the protocol minimum of 3 "
              "(BENCHMARKS.md §2.3); the CV gate is trivially satisfied "
              "with a single sample" % opts["reps"], file=sys.stderr)
    if opts["max_cv"] < 0.0:
        raise SystemExit("error: --max-cv must be >= 0")
    return opts, cmd


def extract_metric(doc, metric_key):
    """Extract a metric from a parsed JSON document via a dotted path."""
    node = doc
    for part in metric_key.split("."):
        if not isinstance(node, dict) or part not in node:
            return None
        node = node[part]
    if isinstance(node, bool) or not isinstance(node, (int, float)):
        return None
    return float(node)


def read_metric(results_json, metric_key):
    """Read the results JSON fresh and extract the metric; None on failure."""
    try:
        with open(results_json, "r", encoding="utf-8") as fp:
            doc = json.load(fp)
    except (OSError, ValueError) as exc:
        print("[WARN] could not read results JSON %r: %s"
              % (results_json, exc), file=sys.stderr)
        return None
    metric = extract_metric(doc, metric_key)
    if metric is None:
        print("[WARN] metric key %r not found (or not numeric) in %s"
              % (metric_key, results_json), file=sys.stderr)
    return metric


def minimal_fingerprint():
    """Degrade-path fingerprint when bench_env is unavailable."""
    try:
        with open("/proc/loadavg", "r", encoding="utf-8") as fp:
            loadavg = fp.read().split()[:3]
    except OSError:
        loadavg = []
    return {
        "schema_version": 0,
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                       time.gmtime()),
        "cpu_model": platform.processor() or platform.machine(),
        "nproc": os.cpu_count(),
        "kernel": platform.release(),
        "hostname": platform.node(),
        "loadavg": loadavg,
        "note": "bench_env.collect_fingerprint() unavailable; "
                "minimal inline fingerprint used",
    }


def collect_environment():
    """Full fingerprint from bench_env (same scripts/ dir), or degrade."""
    try:
        import bench_env  # noqa: PLC0415 (stdlib-only script, deferred import)
        return bench_env.collect_fingerprint()
    except Exception as exc:  # bench_env may be mid-write by a sibling agent
        print("[WARN] bench_env.collect_fingerprint() unavailable (%s); "
              "using minimal inline fingerprint" % exc, file=sys.stderr)
        return minimal_fingerprint()


def compute_stats(samples):
    """Stats over metric samples (nulls already dropped)."""
    n = len(samples)
    if n == 0:
        return {"n": 0, "median": None, "mean": None, "stddev": None,
                "min": None, "max": None, "cv_pct": None}
    mean = statistics.fmean(samples)
    stddev = statistics.stdev(samples) if n >= 2 else 0.0
    if mean == 0.0:
        cv_pct = 0.0 if stddev == 0.0 else None
    else:
        cv_pct = 100.0 * stddev / mean
    return {
        "n": n,
        "median": statistics.median(samples),
        "mean": mean,
        "stddev": stddev,
        "min": min(samples),
        "max": max(samples),
        "cv_pct": cv_pct,
    }


def main(argv=None):
    opts, cmd = parse_argv(list(sys.argv[1:] if argv is None else argv))

    results_json = opts["results_json"]
    metric_key = opts["metric_key"]

    print("[INFO] tag=%r reps=%d max_cv=%.3f%% metric_key=%r results_json=%r"
          % (opts["tag"], opts["reps"], opts["max_cv"], metric_key,
             results_json))
    print("[INFO] cmd: %s" % " ".join(cmd))

    runs = []
    failed_runs = []      # non-zero exit codes
    extraction_failures = 0
    for index in range(opts["reps"]):
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, shell=False,
                              stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
        wall_seconds = time.perf_counter() - t0

        if results_json is not None:
            if proc.returncode == 0:
                metric = read_metric(results_json, metric_key)
                if metric is None:
                    extraction_failures += 1
            else:
                # Never attribute a stale results JSON (left over from a
                # previous run) to a run that failed before writing it.
                metric = None
        else:
            metric = wall_seconds

        runs.append({
            "index": index,
            "wall_seconds": wall_seconds,
            "exit_code": proc.returncode,
            "metric": metric,
        })
        print("[RUN %d/%d] exit=%d wall=%.6fs metric=%s"
              % (index + 1, opts["reps"], proc.returncode, wall_seconds,
                 ("%.6f" % metric) if metric is not None else "null"))
        if proc.returncode != 0:
            failed_runs.append((index, proc.stderr))

    samples = [r["metric"] for r in runs if r["metric"] is not None]
    stats = compute_stats(samples)

    gate_passed = (not failed_runs) and extraction_failures < opts["reps"] \
        and stats["cv_pct"] is not None and stats["cv_pct"] <= opts["max_cv"]
    gate = {"max_cv": opts["max_cv"], "passed": gate_passed}

    envelope = {
        "schema_version": SCHEMA_VERSION,
        "tag": opts["tag"],
        "cmd": cmd,
        "reps": opts["reps"],
        "metric_key": metric_key,
        "runs": runs,
        "stats": stats,
        "gate": gate,
        "environment": collect_environment(),
    }

    envelope_text = json.dumps(envelope, indent=2)
    print(envelope_text)

    if opts["json_out"] is not None:
        parent = os.path.dirname(os.path.abspath(opts["json_out"]))
        os.makedirs(parent, exist_ok=True)
        with open(opts["json_out"], "w", encoding="utf-8") as fp:
            fp.write(envelope_text + "\n")
        print("[INFO] envelope written to %s" % opts["json_out"])

    if failed_runs:
        for index, stderr in failed_runs:
            print("[FAIL] run %d exited non-zero; stderr tail:"
                  % index, file=sys.stderr)
            tail = stderr[-STDERR_TAIL_CHARS:]
            if tail:
                print(tail, file=sys.stderr)
            else:
                print("(no stderr output)", file=sys.stderr)
        print("[FAIL] %d/%d runs exited non-zero" %
              (len(failed_runs), opts["reps"]), file=sys.stderr)
        return 1

    if extraction_failures == opts["reps"]:
        print("[FAIL] no usable metric samples (all %d extraction attempt(s) "
              "failed); cannot evaluate the CV gate" % opts["reps"],
              file=sys.stderr)
        return 1

    if stats["cv_pct"] is None:
        print("[FAIL] coefficient of variation is undefined (mean == 0 with "
              "non-zero stddev over %d sample(s)); cannot evaluate the CV "
              "gate" % stats["n"], file=sys.stderr)
        return 1

    if stats["cv_pct"] > opts["max_cv"]:
        print("[FAIL] run-to-run instability: cv_pct=%.3f%% exceeds "
              "max-cv=%.3f%% (metric_key=%r)" %
              (stats["cv_pct"], opts["max_cv"], metric_key), file=sys.stderr)
        print("[FAIL] all metric samples: %s" %
              ", ".join("%.6f" % s for s in samples), file=sys.stderr)
        return 1

    print("[PASS] cv_pct=%.3f%% <= max-cv=%.3f%% over n=%d sample(s)"
          % (stats["cv_pct"], opts["max_cv"], stats["n"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())

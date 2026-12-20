#!/usr/bin/env python3
"""Unit tests for the pure helpers of the benchmark harness scripts.

Covers the pure helper surface of scripts/bench_env.py (sysfs readers with
graceful degradation, numeric CPU ordering) and scripts/bench_run.py
(argument parsing, dotted-path metric extraction, CV statistics) per
ROADMAP 19.10(b) / AGENTS.md invariant 5. Filesystem touchpoints use only
temporary files. Python 3 stdlib only; run with:

    python3 scripts/test_bench_helpers.py   (or: make test-python)
"""

import json
import os
import sys
import tempfile
import unittest

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import bench_env  # noqa: E402
import bench_run  # noqa: E402


class TestBenchEnvReaders(unittest.TestCase):
    def test_read_str_valid(self):
        with tempfile.NamedTemporaryFile("w", suffix=".txt",
                                         delete=False) as fp:
            fp.write("  performance\n")
            path = fp.name
        try:
            self.assertEqual(bench_env._read_str(path), "performance")
        finally:
            os.unlink(path)

    def test_read_str_missing_file_degrades_to_none(self):
        self.assertIsNone(
            bench_env._read_str("/nonexistent/rbipc-test/path"))

    def test_read_int_valid(self):
        with tempfile.NamedTemporaryFile("w", suffix=".txt",
                                         delete=False) as fp:
            fp.write("2400000\n")
            path = fp.name
        try:
            self.assertEqual(bench_env._read_int(path), 2400000)
        finally:
            os.unlink(path)

    def test_read_int_non_numeric_degrades_to_none(self):
        with tempfile.NamedTemporaryFile("w", suffix=".txt",
                                         delete=False) as fp:
            fp.write("not-a-number\n")
            path = fp.name
        try:
            self.assertIsNone(bench_env._read_int(path))
        finally:
            os.unlink(path)

    def test_cpu_freq_paths_orders_cpu10_after_cpu2(self):
        with tempfile.TemporaryDirectory() as tmp:
            for cpu in ("cpu0", "cpu2", "cpu10"):
                d = os.path.join(tmp, cpu, "cpufreq")
                os.makedirs(d)
                with open(os.path.join(d, "scaling_cur_freq"), "w") as fp:
                    fp.write("0\n")
            pattern = os.path.join(tmp, "cpu*", "cpufreq",
                                   "scaling_cur_freq")
            paths = bench_env._cpu_freq_paths(pattern)
            basenames = [p.split(os.sep)[-3] for p in paths]
            # Numeric ordering, not lexicographic (cpu10 must not precede
            # cpu2).
            self.assertEqual(basenames, ["cpu0", "cpu2", "cpu10"])


class TestBenchRunParseArgv(unittest.TestCase):
    def test_defaults(self):
        opts, cmd = bench_run.parse_argv(["--", "true"])
        self.assertEqual(opts["reps"], bench_run.DEFAULT_REPS)
        self.assertEqual(opts["max_cv"], bench_run.DEFAULT_MAX_CV)
        self.assertEqual(opts["metric_key"],
                         bench_run.DEFAULT_METRIC_KEY)
        self.assertEqual(cmd, ["true"])

    def test_options_before_and_after_separator(self):
        opts, cmd = bench_run.parse_argv(
            ["--reps", "5", "--", "bench", "--tag", "x"])
        self.assertEqual(opts["reps"], 5)
        self.assertEqual(opts["tag"], "x")
        self.assertEqual(cmd, ["bench"])

    def test_empty_command_rejected(self):
        with self.assertRaises(SystemExit):
            bench_run.parse_argv(["--reps", "3"])

    def test_value_option_missing_value_rejected(self):
        with self.assertRaises(SystemExit):
            bench_run.parse_argv(["--reps", "--", "true"])

    def test_invalid_value_rejected(self):
        with self.assertRaises(SystemExit):
            bench_run.parse_argv(["--reps", "abc", "--", "true"])

    def test_unknown_option_rejected(self):
        with self.assertRaises(SystemExit):
            bench_run.parse_argv(["--no-such-opt", "--", "true"])

    def test_reps_below_minimum_rejected(self):
        with self.assertRaises(SystemExit):
            bench_run.parse_argv(["--reps", "0", "--", "true"])


class TestBenchRunExtractMetric(unittest.TestCase):
    def test_nested_path(self):
        doc = {"result": {"throughput_mops": 12.5}}
        self.assertEqual(bench_run.extract_metric(
            doc, "result.throughput_mops"), 12.5)

    def test_missing_path_returns_none(self):
        self.assertIsNone(bench_run.extract_metric({}, "result.mops"))
        self.assertIsNone(bench_run.extract_metric(
            {"result": {}}, "result.mops"))
        self.assertIsNone(bench_run.extract_metric(
            {"result": "scalar"}, "result.mops"))

    def test_non_numeric_returns_none(self):
        self.assertIsNone(bench_run.extract_metric(
            {"result": {"mops": "12.5"}}, "result.mops"))

    def test_bool_is_not_a_metric(self):
        self.assertIsNone(bench_run.extract_metric(
            {"result": {"ok": True}}, "result.ok"))

    def test_int_is_accepted(self):
        self.assertEqual(bench_run.extract_metric(
            {"n": 7}, "n"), 7.0)


class TestBenchRunComputeStats(unittest.TestCase):
    def test_empty_samples(self):
        stats = bench_run.compute_stats([])
        self.assertEqual(stats["n"], 0)
        self.assertIsNone(stats["median"])
        self.assertIsNone(stats["cv_pct"])

    def test_single_sample(self):
        stats = bench_run.compute_stats([4.0])
        self.assertEqual(stats["n"], 1)
        self.assertEqual(stats["median"], 4.0)
        self.assertEqual(stats["stddev"], 0.0)
        self.assertEqual(stats["cv_pct"], 0.0)

    def test_multiple_samples(self):
        stats = bench_run.compute_stats([1.0, 2.0, 3.0])
        self.assertEqual(stats["n"], 3)
        self.assertEqual(stats["median"], 2.0)
        self.assertEqual(stats["mean"], 2.0)
        self.assertAlmostEqual(stats["stddev"], 1.0)
        self.assertAlmostEqual(stats["cv_pct"], 50.0)
        self.assertEqual(stats["min"], 1.0)
        self.assertEqual(stats["max"], 3.0)

    def test_zero_mean_all_zero_samples(self):
        stats = bench_run.compute_stats([0.0, 0.0, 0.0])
        self.assertEqual(stats["mean"], 0.0)
        self.assertEqual(stats["cv_pct"], 0.0)


class TestEnvelopeSchemaRoundTrip(unittest.TestCase):
    def test_env_json_dump_load_round_trip(self):
        """The C emitters' shape contract: a fingerprint dict survives a
        JSON round trip with numeric fields intact (mirrors what
        bench_run.py reads back from results JSONs)."""
        fingerprint = {
            "schema_version": bench_run.SCHEMA_VERSION,
            "governor": "performance",
            "freq_before_mhz": -1,
            "freq_after_mhz": 4000,
            "loadavg1": 0.25,
            "on_battery": False,
        }
        with tempfile.NamedTemporaryFile("w", suffix=".json",
                                         delete=False) as fp:
            json.dump(fingerprint, fp)
            path = fp.name
        try:
            with open(path, "r", encoding="utf-8") as fp:
                doc = json.load(fp)
            self.assertEqual(doc["freq_before_mhz"], -1)
            self.assertEqual(
                bench_run.extract_metric(doc, "freq_after_mhz"), 4000.0)
            self.assertIsNone(
                bench_run.extract_metric(doc, "on_battery"))
        finally:
            os.unlink(path)


if __name__ == "__main__":
    unittest.main(verbosity=2)

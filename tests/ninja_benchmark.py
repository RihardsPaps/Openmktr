#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Portable checks for paired Ninja performance evidence accounting."""

import importlib.util
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


spec = importlib.util.spec_from_file_location(
    "benchmark_ninja", Path(__file__).resolve().parents[1] / "validation/benchmark_ninja.py")
benchmark = importlib.util.module_from_spec(spec)
spec.loader.exec_module(benchmark)


class Evidence(unittest.TestCase):
    def test_no_regression_gate_requires_every_requested_cell_and_sample(self):
        complete = [dict(pairs=7, parity_passed=True) for _ in range(5)]
        self.assertTrue(benchmark.no_regression_passed(complete, complete, 5, 7))
        self.assertFalse(benchmark.no_regression_passed(complete[:-1], complete, 5, 7))
        self.assertFalse(benchmark.no_regression_passed(complete, [], 5, 7))
        self.assertFalse(benchmark.no_regression_passed([], [], 0, 7))
        self.assertFalse(benchmark.no_regression_passed(complete, complete, 5, 9))
        regressing = [*complete[:-1], dict(pairs=7, parity_passed=False)]
        self.assertFalse(benchmark.no_regression_passed(regressing, complete, 5, 7))
        self.assertFalse(benchmark.no_regression_passed(complete, regressing, 5, 7))

    def test_direct_and_make_lanes_include_no_generation(self):
        for kind, entrypoint in (("make", "build"), ("make", "legacy"),
                                 ("omktr", "direct")):
            self.assertEqual(benchmark.invocation_commands(
                "/tool", entrypoint, 8, ["MODE=release"], kind=kind),
                [("invocation", ["/tool", "-j8", "MODE=release", "all"])])
        commands = benchmark.invocation_commands("/tool", "legacy", 8, [])
        self.assertEqual(len(commands), 2)
        self.assertIn("--emit-ninja=.", commands[0][1])

    def test_parity_requires_enough_pairs_and_no_median_regression(self):
        def rows(count, ratio):
            return [dict(project="synthetic", entrypoint="direct", jobs=8,
                         scenario="noop", sample=sample, variant=variant,
                         total_seconds=seconds, warmup=False)
                    for sample in range(count)
                    for variant, seconds in (("baseline", 1), ("candidate", ratio))]
        self.assertFalse(benchmark.parity_summary(rows(6, .5))[0]["parity_passed"])
        self.assertFalse(benchmark.parity_summary(rows(7, 1.01))[0]["parity_passed"])
        self.assertTrue(benchmark.parity_summary(rows(7, .99))[0]["parity_passed"])

    def test_memory_gate_cannot_pass_with_missing_or_regressing_samples(self):
        rows = [dict(project="synthetic", entrypoint="direct", jobs=4,
                     scenario="clean", sample=sample, variant=variant,
                     peak_rss_kib=peak, total_seconds=1, warmup=False)
                for sample in range(7)
                for variant, peak in (("baseline", 100), ("candidate", 120))]
        self.assertFalse(benchmark.memory_summary(rows)[0]["parity_passed"])
        for row in rows:
            row.pop("peak_rss_kib")
        self.assertEqual(benchmark.memory_summary(rows), [])

    def test_pc_qualification_pairs_both_backends_and_rejects_incomplete_libreoffice(self):
        spec = importlib.util.spec_from_file_location(
            "qualify_core", Path(benchmark.__file__).with_name("qualify_core.py"))
        qualification = importlib.util.module_from_spec(spec)
        with mock.patch.dict(sys.modules, benchmark_ninja=benchmark):
            spec.loader.exec_module(qualification)
        config = dict(root="/disposable/qualification", candidate="/pc/omktr", make="/pc/gmake",
                      archives="/pc/archives", candidate_revision="candidate", make_revision="4.4.1",
                      cc="clang", cxx="clang++", jobs=[4], libreoffice=dict(
                          version="25.2.7.2", archive="libreoffice-25.2.7.2.tar.xz",
                          configuration="/pc/libreoffice.json"))
        plan = qualification.make_plan(config, 7, 2)
        self.assertEqual({item["project"] for item in plan}, {"linux", "ffmpeg", "libreoffice"})
        lo = [item for item in plan if item["project"] == "libreoffice"]
        self.assertEqual(len(lo), 2 * 9 * 2)
        self.assertEqual({item["lane"] for item in lo}, {"gnu", "direct", "default"})
        self.assertEqual([item["variant"] for item in lo[:4]],
                         ["baseline", "candidate", "candidate", "baseline"])
        self.assertTrue(all("--incremental" in item["command"] for item in lo))
        with self.assertRaises(ValueError):
            qualification.libreoffice_rows(lo[0], dict(status="incomplete", lanes={"gnu": {}}))
        with self.assertRaises(ValueError):
            qualification.compare_libreoffice(dict(normalized_config_sha256="one"),
                                               dict(normalized_config_sha256="two"))

    def test_dependency_budget_survives_failure_and_reopen(self):
        spec = importlib.util.spec_from_file_location(
            "qualify_dependencies", Path(benchmark.__file__).with_name("qualify_dependencies.py"))
        qualification = importlib.util.module_from_spec(spec)
        with mock.patch.dict(sys.modules, benchmark_ninja=benchmark):
            spec.loader.exec_module(qualification)
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            ledger = root / "budget.jsonl"
            budget = qualification.Budget(ledger)
            budget.reserve([sys.executable, "-c", "raise SystemExit(7)"], root, "failed build")
            budget.close()
            budget = qualification.Budget(ledger)
            self.assertEqual(budget.used, 1)
            # Reservations consume slots even if the process never starts.
            for _ in range(199):
                budget.reserve(["not-executed"], root, "reserved")
            with self.assertRaisesRegex(RuntimeError, "budget exhausted"):
                budget.reserve(["must-not-start"], root, "over budget")
            budget.close()
            self.assertEqual(len(ledger.read_text().splitlines()), 200)
            prefix = ledger.read_bytes()
            # An explicit increased cap retains every consumed reservation.
            budget = qualification.Budget(ledger, limit=250)
            self.assertEqual(budget.used, 200)
            for _ in range(50):
                budget.reserve(["not-executed"], root, "authorized continuation")
            with self.assertRaisesRegex(RuntimeError, "250-command budget exhausted"):
                budget.reserve(["must-not-start"], root, "over extended budget")
            budget.close()
            self.assertTrue(ledger.read_bytes().startswith(prefix))
            self.assertEqual(len(ledger.read_text().splitlines()), 250)
            budget = qualification.Budget(ledger)
            with self.assertRaisesRegex(RuntimeError, "200-command budget exhausted"):
                budget.reserve(["must-not-start"], root, "default cap retained")
            budget.close()
            ledger.write_text('{"slot": 2}\n')
            with self.assertRaisesRegex(RuntimeError, "invalid budget ledger"):
                qualification.Budget(ledger)

    def test_budgeted_campaign_rejects_extra_work_before_running_tools(self):
        script = Path(benchmark.__file__).with_name("benchmark_graph_budget.py")
        for limit, used in ((20, 3), (21, 0), (20, -1)):
            with self.subTest(limit=limit, used=used), tempfile.TemporaryDirectory() as temp:
                root = Path(temp) / "must-not-be-created"
                result = subprocess.run([
                    sys.executable, str(script), "--root", str(root),
                    "--archives", temp, "--baseline", str(Path(temp) / "missing-baseline"),
                    "--candidate", str(Path(temp) / "missing-candidate"),
                    "--toolchain-dir", temp, "--limit", str(limit), "--used-builds", str(used),
                ], capture_output=True, text=True)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertFalse(root.exists())

    def test_effective_settings_record_defaults_and_ablations(self):
        default = benchmark.effective_settings([])
        self.assertEqual(default["profile"], "default")
        self.assertTrue(default["adaptive_recursive"])
        for name in ("monitor", "recursive", "statement_replay", "depfiles", "pinned_recipes"):
            self.assertEqual(default["enabled"][name], name in ("monitor", "depfiles"))
            enabled = "--internal-enable-graph-optimization=" + name
            disabled = "--internal-disable-graph-optimization=" + name
            self.assertTrue(benchmark.effective_settings([disabled, enabled])["enabled"][name])
            self.assertFalse(benchmark.effective_settings([enabled, disabled])["enabled"][name])
        explicit = benchmark.effective_settings([
            "--internal-enable-graph-optimization=recursive", "--internal-enable-graph-optimization=statement_replay",
            "--internal-disable-graph-optimization=evaluation"])
        self.assertTrue(explicit["enabled"]["recursive"])
        self.assertFalse(explicit["adaptive_recursive"])
        self.assertFalse(explicit["general_state_replay"])
        self.assertFalse(benchmark.effective_settings(
            ["--internal-disable-graph-optimization=recursive"])["adaptive_recursive"])
        off = benchmark.effective_settings(
            ["--internal-graph-optimizations=off", "--internal-enable-graph-optimization=monitor"])
        self.assertFalse(any(off["enabled"].values()))
        self.assertFalse(off["adaptive_recursive"])

    def test_pairs_match_samples_and_discard_warmups_and_incomplete_pairs(self):
        def row(sample, variant, seconds, warmup=False):
            return dict(project="synthetic", entrypoint="build", jobs=8,
                        scenario="clean", sample=sample, variant=variant,
                        total_seconds=seconds, warmup=warmup)
        rows = [row(0, "baseline", 10, True), row(0, "candidate", 100, True),
                row(1, "baseline", 10), row(2, "candidate", 3),
                row(2, "baseline", 4), row(1, "candidate", 5),
                row(3, "baseline", 99)]
        report, = benchmark.paired_summary(rows)
        self.assertEqual(report["pairs"], 2)
        self.assertEqual(sorted(report["paired_improvement_percent"]), [25, 50])
        self.assertEqual(report["median_improvement_percent"], 37.5)
        self.assertEqual(report["bootstrap_95_percent"], [25, 50])
        self.assertFalse(report["supported_improvement"])

    def test_source_manifest_tracks_symlinks_and_removed_files(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "file").write_text("original")
            (root / "link").symlink_to("file")
            before = benchmark.source_manifest(root)
            (root / "file").unlink()
            (root / "link").unlink()
            (root / "link").symlink_to("missing")
            after = benchmark.source_manifest(root)
            self.assertEqual(before["link"], "link:file")
            self.assertEqual(after, {"link": "link:missing"})

    def test_failed_commands_remain_in_journal(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            journal = root / "commands.jsonl"
            with self.assertRaises(RuntimeError):
                benchmark.run([sys.executable, "-c", "raise SystemExit(7)"], root,
                              root / "failure.log", dict(os.environ), journal)
            record = json.loads(journal.read_text())
            self.assertEqual(record["status"], 7)
            self.assertGreater(record["seconds"], 0)

    def test_retained_campaign_separates_setup_and_preserves_each_log(self):
        binary = Path(os.environ.get("OMKTR_BINARY", str(
            Path(__file__).resolve().parents[1] / "omktr"))).resolve()
        if not binary.is_file() or not shutil.which("clang"):
            self.skipTest("built Openmktr and distribution Clang are required")
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "campaign"
            result = subprocess.run([
                sys.executable, str(Path(benchmark.__file__)),
                "--root", str(root), "--project", "synthetic",
                "--baseline", str(binary), "--candidate", str(binary),
                "--baseline-revision", "test", "--candidate-revision", "test",
                "--baseline-option=--internal-graph-optimizations=off",
                "--entrypoints", "build", "--jobs", "2", "--samples", "1",
                "--warmups", "1", "--retained", "--monitor",
            ], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            report = json.loads((root / "report.json").read_text())
            self.assertIsNone(report["failure"])
            self.assertEqual(report["metadata"]["build_state"], "retained incremental only")
            self.assertEqual({r["scenario"] for r in report["summary"]},
                             {"noop", "source", "missing", "graph"})
            self.assertTrue(all(r["pairs"] == 1 and not r["supported_improvement"]
                                for r in report["summary"]))
            rows = [json.loads(line) for line in (root / "samples.jsonl").read_text().splitlines()]
            self.assertEqual(len(rows), 16)
            self.assertEqual(sum(row["warmup"] for row in rows), 8)
            self.assertTrue(all(not row["changed_objects"] for row in rows
                                if row["scenario"] == "noop"))
            commands = [json.loads(line) for line in (root / "commands.jsonl").read_text().splitlines()]
            logs = [r["log"] for r in commands]
            self.assertEqual(len(logs), len(set(logs)))
            self.assertTrue(all(Path(log).is_file() for log in logs))
            self.assertEqual(sum(Path(log).name == "setup-clean.log" for log in logs), 2)
            self.assertEqual(sum(Path(log).name == "setup-monitor-start.log" for log in logs), 1)
            self.assertFalse(any("monitor_startup" in row["phases"] for row in rows))
            status = subprocess.run([str(binary), "--monitor", "status"],
                                    cwd=root / "build-j2-retained-candidate",
                                    capture_output=True, text=True)
            self.assertNotEqual(status.returncode, 0)


if __name__ == "__main__":
    unittest.main()

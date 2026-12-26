#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Portable tests of migration checks. No GNU Make oracle is invoked."""
import argparse
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]


def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / f"validation/{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


inc = load("incremental")
gate = load("incremental/gate")


class Migration(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name) / "tree with [glob] characters"
        self.root.mkdir()
        self.source = self.root / "source"
        self.source.mkdir()
        (self.source / "input").write_text("old old")
        self.args = argparse.Namespace(output=self.root / "proof", env=[], jobs=1,
                                       cc=sys.executable, make=sys.executable,
                                       omktr=Path(sys.executable), timeout=5, measure=None)

    def test_installed_binary_requires_project_or_manifest(self):
        binary = self.root / "bin/omktr"
        binary.parent.mkdir()
        shutil.copy(os.environ.get("OMKTR_BINARY", ROOT / "omktr"), binary)
        helper = self.root / "libexec/openmktr/compare.py"
        helper.parent.mkdir(parents=True)
        shutil.copy(ROOT / "validation/incremental.py", helper)
        result = subprocess.run([binary, "--compare", "--output", self.args.output],
                                cwd=self.root, capture_output=True, text=True)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertNotIn("Traceback", result.stderr)
        self.assertIn("--manifest", result.stderr)
        self.assertIn("--source", result.stderr)
        self.assertFalse(self.args.output.exists())

    def test_reject_invalid_selection_before_writing(self):
        for extra in (["--replace", "input", "old", "new"],
                      ["--artifact", "../outside"],
                      ["--optional-artifact", "out"],
                      ["--delete", "input", "--touch", "./input"],
                      ["--edit-at", "1", "--measure", "2"],
                      ["--share-report", str(self.source / "submission")],
                      ["--measure", "1"], ["--project", "unknown"]):
            with self.subTest(extra=extra):
                args = ["--omktr", sys.executable, "--source", str(self.source), "--artifact", "out",
                        "--output", str(self.args.output)] + extra
                stderr = io.StringIO()
                with patch.object(sys, "argv", ["compare", *args]), contextlib.redirect_stderr(stderr):
                    with self.assertRaises(SystemExit) as exc:
                        inc.main()
                self.assertEqual(exc.exception.code, 2, stderr.getvalue())
                self.assertFalse(self.args.output.exists())
                self.assertEqual((self.source / "input").read_text(), "old old")

    def test_each_required_pattern_and_file_set(self):
        observed = inc.snapshot(self.source, ["input"], ["optional-*"], require="test")
        self.assertEqual(set(observed), {"input"})
        with self.assertRaisesRegex(ValueError, "missing"):
            inc.snapshot(self.source, ["input", "missing*.o"], require="direct baseline")
        self.assertEqual(inc.mismatches(observed, {"extra": {}}, {}), ["extra", "input"])
        with self.assertRaises(ValueError):
            inc.snapshot(self.source, ["../*"])

    def test_cli_writes_mutation_and_expectation_into_manifest(self):
        captured = {}
        class Stop(Exception):
            pass

        def capture(args, manifest, source):
            captured.update(manifest)
            raise Stop
        argv = ["compare", "--omktr", sys.executable, "--source", str(self.source),
                "--artifact", "out", "--optional-artifact", "extra.jar", "--write", "header", "bytes",
                "--replace", "input", "old old", "new", "--expect-rebuild", "out",
                "--expect-rebuild", "extra.jar", "--output", str(self.args.output)]
        with patch.object(sys, "argv", argv), patch.object(inc, "validate_projects", capture):
            with self.assertRaises(Stop):
                inc.main()
        project = captured["projects"][0]
        case = project["cases"][0]
        self.assertEqual(case["expected"], ["out", "extra.jar"])
        self.assertEqual(project["optional_artifacts"], ["extra.jar"])
        self.assertEqual(case["changes"], [
            dict(action="write", path="header", text="bytes"),
            dict(action="replace", path="input", old="old old", new="new")])
        self.assertFalse((self.source / "header").exists())

    def test_warm_baseline_clean_and_settled_mismatch(self):
        class Toy(inc.Campaign):
            def build(self, tree, project, mode, label, interrupt=None):
                if label in ("baseline", "clean"):
                    (tree / "result").write_text("bad" if mode == "direct" else "good")
                if label == "incremental" and mode == "build":
                    (tree / "more.o").write_text("extra")
                if label == "settled-noop" and mode == "ninja":
                    (tree / "result").unlink()

        c = Toy(self.args)
        record = c.case(dict(name="demo", source=self.source, artifacts=["result"], optional_artifacts=["*.o"]),
                        dict(name="test"), c.root / "test")["results"]
        self.assertEqual(record["direct"]["baseline_mismatch"], ["result"])
        self.assertEqual(record["build"]["stale_or_missing_outputs"], ["more.o"])
        self.assertEqual(record["ninja"]["settled_mismatch"], ["result"])
        self.assertTrue(all(record[m]["correctness_failure"] for m in ("direct", "build", "ninja")))
        self.assertFalse(record["make"]["correctness_failure"])

    def test_missing_required_clean_output(self):
        class Toy(inc.Campaign):
            def build(self, tree, project, mode, label, interrupt=None):
                if label == "baseline":
                    (tree / "output").write_text("old")
        c = Toy(self.args)
        with self.assertRaisesRegex(ValueError, "clean-oracle clean.*output"):
            c.case(dict(name="demo", source=self.source, artifacts=["output", "input"]),
                   dict(name="test"), c.root / "test")

    def test_cli_summary_reports_each_failure_without_sharing_local_context(self):
        item = dict(rebuilt=[], command_failure="failed /home/user/session/secret")
        item.update({name: ["answer"] for name in inc.DIFFERENCES})
        item.update(after={}, settled={}, correctness_failure=True,
                    missing_dependencies={"missing.d": ["private.h"]})
        report = dict(tools={"omktr": {"path": "/home/user/tool", "sha256": "0" * 64,
                                       "version": "GNU Make 4.2.1\nomktr 0123456\nsecret"}},
                      selection={"jobs": 4}, environment={"KEY": "secret"},
                      manifest={"payload": "secret"}, errors=[{"error": "secret"}],
                      runs=[dict(project="p", scenario="edit", clean_oracle={"answer": {"sha256": "d"}},
                                 results={"make": item})])
        public = json.dumps(inc.shareable(report))
        self.assertNotIn("/home/user", public)
        self.assertNotIn("secret", public)
        self.assertIn("0123456", public)
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            inc.summarize(report, self.root)
        for term in ("baseline-noop", "incremental", "settled-noop", "command failure", ".log",
                     "answer", "private.h", "expected d", "GNU Make"):
            self.assertIn(term, text.getvalue())

    def test_timing_requires_a_sustained_lead_and_includes_each_phase(self):
        self.assertEqual(inc.sustained_lead([2, 4, 6], [1, 5, 5.5]), 3)
        self.assertIsNone(inc.sustained_lead([2, 4], [1, 4]))

        class Toy(inc.Campaign):
            def build(self, tree, project, mode, label, interrupt=None):
                if not (tree / "out").exists():
                    (tree / "out").write_text("ok")
                self.commands.append(dict(seconds=.001))
                if mode == "ninja":
                    self.commands.append(dict(seconds=.002))
        self.args.measure = 100
        c = Toy(self.args)
        report = c.case(dict(name="demo", source=self.source, artifacts=["out"]),
                        dict(name="test"), c.root / "test")
        self.assertEqual(report["timing"]["modes"]["ninja"]["cumulative_ms"],
                         {"1": 3, "5": 15, "20": 60, "100": 300})

    def test_gate_archives_literal_paths_and_preserves_status(self):
        def probe(args):
            tree = args.output / "parity-1/cases/escaped-colon/build"
            tree.mkdir(parents=True)
            (tree / "a:b").write_text("result")
            (args.output / "gate.json").write_text("{}")
            return status

        for status in (0, 1, 2, 3):
            evidence = self.root / str(status)
            evidence.mkdir()
            archive = evidence / "qualification.tar.gz"
            with patch.object(sys, "argv", ["gate.py", "--archive", str(archive)]), \
                    patch.object(gate, "run", probe):
                self.assertEqual(gate.main(), status)
            self.assertEqual(list(evidence.iterdir()), [archive])
            with tarfile.open(archive, "r:gz") as saved:
                path = "qualification/parity-1/cases/escaped-colon/build/a:b"
                self.assertEqual(saved.extractfile(path).read(), b"result")
                self.assertEqual(saved.extractfile("qualification/gate.json").read(), b"{}")

    def test_gate_preserves_failures_and_detects_repeat_excess(self):
        def report(extra=False):
            results = {mode: dict(correctness_failure=False, unnecessary_rebuilds=[],
                                  baseline_noop_rebuilt=[], noop_rebuilt=[]) for mode in inc.MODES}
            if extra:
                results["direct"]["noop_rebuilt"] = ["answer"]
            return dict(runs=[dict(project="project", scenario="edit", results=results)],
                        release_blocked=False, errors=[])

        for status in (0, 1, 2, 3):
            self.assertEqual(gate.work_gate(lambda _: (status, report(status == 3)))[0], status)
        status, result = gate.work_gate(lambda phase: (3, report(True)) if phase == "initial" else (0, report()))
        self.assertEqual((status, result["outcome"]), (0, "inconclusive"))
        self.assertEqual(gate.work_gate(lambda _: (3, report(False)))[0], 2)
        self.assertEqual(gate.work_gate(lambda _: (0, dict(report(), release_blocked=True)))[0], 2)

    def test_timing_gate_rechecks_only_measured_regressions(self):
        def trial(regression):
            return 0, dict(failure=None, source_changes=[], summary=[
                dict(entrypoint="direct", scenario=str(i), pairs=7,
                     supported_regression=regression, supported_improvement=False) for i in range(15)])
        self.assertEqual(gate.timing_gate(lambda _: trial(True))[0], 3)
        status, result = gate.timing_gate(lambda label: trial(label == "timing"))
        self.assertEqual((status, result["outcome"]), (0, "inconclusive"))
        self.assertEqual(gate.timing_gate(lambda _: (2, {}))[0], 2)


if __name__ == "__main__":
    unittest.main()

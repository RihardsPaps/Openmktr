#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Fail-closed campaign coordinator checks; no release builds required."""

import contextlib
import copy
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock


coordinator = Path(os.environ.get("OMKTR_CAMPAIGN_COORDINATOR", str(
    Path(__file__).resolve().parents[1] / "validation/campaign.py")))
sys.path.insert(0, str(coordinator.parent))
spec = importlib.util.spec_from_file_location("performance_campaign", coordinator)
campaign = importlib.util.module_from_spec(spec)
spec.loader.exec_module(campaign)


def fixture_applicability():
    # Capabilities are pure declarations; avoid filesystem/environment setup.
    result = {}
    for project in (*campaign.PROJECTS, "synthetic"):
        capability = campaign.Adapter.capabilities(SimpleNamespace(project=project))
        result[project] = {"scenarios": capability["scenarios"],
                           "inapplicable": capability.get("inapplicable", {})}
    return result


APPLICABILITY = fixture_applicability()
IDENTITY = {"sha256": "current", "tools": {"candidate": {"sha256": "candidate"}},
            "applicability": APPLICABILITY}


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value))


def complete_report():
    cells = [{"project": project, "jobs": jobs, "scenario": scenario,
              "pairs": 7, "parity_passed": True, "ratio_upper_95": .99}
             for project, jobs, scenario in campaign.expected_cells(
                 campaign.PROJECTS, applicability=APPLICABILITY)]
    return {"identity_sha256": "current", "tier": "qualify", "final": True,
            "qualification_passed": True, "cells": cells,
            "command_audit": {"valid": True}, "errors": [],
            "completed_rows": len(cells)*18,
            "command_audit": {"valid": True},
            "spec": {"tier": "qualify", "final": True, "samples": 7, "warmups": 2,
                     "cells": campaign.expected_cells(campaign.PROJECTS, applicability=APPLICABILITY),
                     "applicability": copy.deepcopy(APPLICABILITY)}}


def fixture_rows(warmups=2):
    return [dict(project="ffmpeg", jobs=8, scenario="warm-noop", sample=sample,
                 variant=variant, warmup=sample < warmups, status=0, seconds=seconds,
                 verified=True, evidence={"artifacts": {"binary": "same"}})
            for sample in range(warmups + 7)
            for variant, seconds in (("baseline", 1), ("candidate", .8))]


def fixture_run(run, data=None):
    run.mkdir(parents=True, exist_ok=True)
    data = fixture_rows() if data is None else data
    (run / "samples.jsonl").write_text("".join(json.dumps(row) + "\n" for row in data))
    start = dict(id="command", event="start", command=["fixture"], cwd="/work",
                 category="qualify", log="/logs/fixture")
    done = {**start, "event": "complete", "outcome": "completed", "status": 0,
            "seconds": 1, "incomplete": False}
    (run / "commands.jsonl").write_text(json.dumps(start) + "\n" + json.dumps(done) + "\n")
    spec = {"tier": "qualify", "samples": 7, "warmups": 2, "final": False,
            "cells": [("ffmpeg", 8, "warm-noop")]}
    freeze(run, spec)
    return spec


def freeze(run, spec, ident=IDENTITY):
    spec.setdefault("applicability", copy.deepcopy(ident["applicability"]))
    write_json(run / "spec.json", spec)
    write_json(run / "identity.json", ident)
    write_json(run / "cohort-start.json", {"identity_sha256": ident["sha256"],
               "spec_sha256": hashlib.sha256(json.dumps(spec, sort_keys=True).encode()).hexdigest()})


class Gates(unittest.TestCase):
    def test_only_explicit_adapter_inapplicability_removes_matrix_cells(self):
        cells = campaign.expected_cells(["ffmpeg", "linux"], applicability=APPLICABILITY)
        self.assertEqual(len([cell for cell in cells if cell[0] == "ffmpeg"]), 36)
        self.assertEqual(len([cell for cell in cells if cell[0] == "linux"]), 39)
        self.assertFalse(any(cell[0] == "ffmpeg" and cell[2] == "recursive" for cell in cells))
        self.assertTrue(APPLICABILITY["ffmpeg"]["inapplicable"]["recursive"].strip())
        self.assertEqual(campaign.expected_cells(["ffmpeg", "linux"], scenarios=["recursive"],
                                                 applicability=APPLICABILITY),
                         [("linux", jobs, "recursive") for jobs in (8, 16, 24)])

    def test_applicability_requires_complete_scenarios_and_nonempty_reasons(self):
        for change in (lambda value: value.pop("linux"),
                       lambda value: value["linux"]["scenarios"].remove("header"),
                       lambda value: value["ffmpeg"]["inapplicable"].update(recursive=""),
                       lambda value: value["linux"].update(
                           inapplicable={scenario: "skip whole project" for scenario in campaign.SCENARIOS})):
            declarations = copy.deepcopy(APPLICABILITY)
            change(declarations)
            with self.assertRaises(ValueError):
                campaign.expected_cells(["ffmpeg", "linux"], applicability=declarations)

    def test_complete_applicable_phase_unlocks_next_project(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            report = complete_report()
            report.update(final=False)
            report["cells"] = [cell for cell in report["cells"] if cell["project"] in ("ffmpeg", "linux")]
            report["completed_rows"] = len(report["cells"]) * 18
            report["spec"].update(final=False, cells=[(cell["project"], cell["jobs"], cell["scenario"])
                for cell in report["cells"]])
            run = root / "runs/phase-one"
            freeze(run, report["spec"])
            write_json(run / "report.json", report)
            campaign.phase_gate(root, ["libreoffice"], IDENTITY)
            # A complete smaller cohort still cannot supply a missing applicable cell.
            report["cells"].pop()
            report["spec"]["cells"].pop()
            report["completed_rows"] -= 18
            freeze(run, report["spec"])
            write_json(run / "report.json", report)
            with self.assertRaisesRegex(ValueError, "unqualified"):
                campaign.phase_gate(root, ["libreoffice"], IDENTITY)

    def test_report_cannot_reclassify_missing_results_as_inapplicable(self):
        report = complete_report()
        report["spec"]["applicability"]["linux"]["inapplicable"]["header"] = "missing results"
        report["cells"] = [cell for cell in report["cells"]
                           if not (cell["project"] == "linux" and cell["scenario"] == "header")]
        report["spec"]["cells"] = [(cell["project"], cell["jobs"], cell["scenario"])
                                   for cell in report["cells"]]
        report["completed_rows"] = len(report["cells"]) * 18
        self.assertFalse(campaign.accepted_cells(report, APPLICABILITY))
        self.assertFalse(campaign.complete_final(report, APPLICABILITY))
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            run = root / "runs/forged"
            freeze(run, report["spec"])
            write_json(run / "report.json", report)
            with self.assertRaisesRegex(ValueError, "unqualified"):
                campaign.phase_gate(root, ["libreoffice"], IDENTITY)

    def test_obvious_diagnostic_slowdown_budget_never_applies_to_qualification(self):
        rows=[{'seconds':2}]
        self.assertEqual(campaign.diagnostic_budget({'tier':'verify'},'candidate',rows,900),8)
        self.assertEqual(campaign.diagnostic_budget({'tier':'screen'},'candidate',[{'seconds':.01}],900),5)
        self.assertEqual(campaign.diagnostic_budget({'tier':'screen'},'baseline',rows,900),900)
        self.assertIsNone(campaign.diagnostic_budget({'tier':'qualify'},'candidate',rows,900))

    def test_failed_cohort_does_not_unlock_later_project(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            report = complete_report()
            report["qualification_passed"] = False
            write_json(root / "runs/failed/report.json", report)
            with self.assertRaisesRegex(ValueError, "unqualified"):
                campaign.phase_gate(root, ["libreoffice"], IDENTITY)

    def test_old_identity_and_failed_receipts_do_not_unlock_later_project(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            report = complete_report()
            report["identity_sha256"] = "other-binary"
            write_json(root / "runs/old/report.json", report)
            with self.assertRaises(ValueError):
                campaign.phase_gate(root, ["libreoffice"], IDENTITY)
            report.update(identity_sha256="current", failure={"error": "artifact mismatch"})
            write_json(root / "runs/old/report.json", report)
            with self.assertRaises(ValueError):
                campaign.phase_gate(root, ["libreoffice"], IDENTITY)

    def test_first_phase_requires_no_previous_qualification(self):
        with tempfile.TemporaryDirectory() as temporary:
            campaign.phase_gate(Path(temporary), ["ffmpeg", "linux"], IDENTITY)

    def test_insufficient_cell_evidence_does_not_unlock_later_project(self):
        for update in (dict(pairs=6), dict(ratio_upper_95=1.1), dict(ratio_upper_95=None)):
            with self.subTest(update=update), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                report = complete_report()
                report["cells"][0].update(update)
                write_json(root / "runs/invalid/report.json", report)
                with self.assertRaises(ValueError):
                    campaign.phase_gate(root, ["libreoffice"], IDENTITY)

    def test_complete_final_requires_exact_matrix_and_valid_cell_gates(self):
        report = complete_report()
        self.assertTrue(campaign.complete_final(report, APPLICABILITY))
        for change in (lambda data: data["cells"].pop(),
                       lambda data: data["cells"].append(data["cells"][0]),
                       lambda data: data.update(tier="screen"),
                       lambda data: data.update(qualification_passed=False),
                       lambda data: data["cells"][0].update(parity_passed=False),
                       lambda data: data["cells"][0].update(pairs=6),
                       lambda data: data["cells"][0].update(ratio_upper_95=1.01)):
            changed = copy.deepcopy(report)
            change(changed)
            self.assertFalse(campaign.complete_final(changed, APPLICABILITY), repr(changed["cells"][0]))


class Reports(unittest.TestCase):
    def test_gcc_stabilization_is_read_only_before_timing_and_full_verify_is_after(self):
        events = []

        class FakeRunner:
            def __init__(self, *args, **kwargs):
                pass

            def __call__(self, argv, cwd, env, category):
                events.append((env["variant"], "command", category))
                return dict(status=0, seconds=.01, contaminated=False)

        class FakeAdapter:
            def __init__(self, project, config, root, runner):
                pass

            def load(self, variant, jobs):
                return dict(variant=variant, cwd=Path("/pure-unused"), env={"variant": variant})

            def restore(self, state):
                events.append((state["variant"], "restore"))

            def snapshot(self, state):
                return {"object": "same"}

            def commands(self, state, variant, jobs, scenario):
                return [["mock-bootstrap"]]

            def gcc_stabilization_verify(self, state, before):
                events.append((state["variant"], "read-only"))
                return dict(kind="gcc-read-only-stabilization", passed=True, commands_executed=0)

            def steps(self, state, scenario, iteration=0):
                yield [["mock-bootstrap"]]

            def observe(self, state, scenario):
                return contextlib.nullcontext()

            def verify(self, state, before, scenario):
                events.append((state["variant"], "full-verification"))
                return dict(qualification_blockers=[], changed_objects=[], artifacts={"compiler": "same"})

            def configuration(self, state):
                return dict(comparison={"configuration": "same"})

        with tempfile.TemporaryDirectory() as directory:
            run = Path(directory)
            spec = dict(tier="screen", samples=1, warmups=0, cells=[["gcc", 24, "warm-noop"]])
            with mock.patch.object(campaign, "Runner", FakeRunner), \
                    mock.patch.object(campaign, "Adapter", FakeAdapter), \
                    mock.patch.object(campaign, "phase_gate"), \
                    mock.patch.object(campaign, "make_report", return_value={}), \
                    contextlib.redirect_stdout(io.StringIO()):
                campaign.execute({"root": directory}, run, spec, IDENTITY, resume=True)
            rows = campaign.read_jsonl(run / "samples.jsonl")
            self.assertEqual(len(rows), 2)
            self.assertTrue(all(row["stabilization"]["commands_executed"] == 0 for row in rows))
        for variant in ("baseline", "candidate"):
            self.assertEqual([event[1:] for event in events if event[0] == variant],
                             [("restore",), ("command", "warmup"), ("read-only",),
                              ("command", "screen"), ("full-verification",)])

    def test_frozen_applicability_must_match_current_identity(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            spec = fixture_run(run)
            changed = copy.deepcopy(IDENTITY)
            changed["applicability"]["ffmpeg"]["inapplicable"]["recursive"] += " changed"
            with self.assertRaisesRegex(ValueError, "applicability"):
                campaign.check_frozen(run, spec, changed)
            spec.pop("applicability")
            with self.assertRaisesRegex(ValueError, "applicability"):
                campaign.check_frozen(run, spec, IDENTITY)

    def test_changed_candidate_cannot_produce_a_qualified_report(self):
        with tempfile.TemporaryDirectory() as temporary:
            run=Path(temporary)
            spec=fixture_run(run)
            binary=run/'candidate'
            binary.write_text('before')
            ident=copy.deepcopy(IDENTITY)
            ident['tools']['candidate'].update(path=str(binary),sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
            freeze(run,spec,ident)
            binary.write_text('after')
            with self.assertRaisesRegex(ValueError,'executable changed'):
                campaign.make_report(run,spec,ident)

    def test_unavailable_cold_eviction_prevents_expensive_preparation(self):
        with tempfile.TemporaryDirectory() as temporary:
            run=Path(temporary)
            spec=fixture_run(run, [])
            spec.update(tier='screen',samples=1,warmups=0,cells=[['ffmpeg',8,'cold-noop']])
            freeze(run,spec)
            with mock.patch.object(campaign,'evict_linux_caches',side_effect=RuntimeError('unavailable')), \
                    mock.patch.object(campaign,'Adapter') as adapter:
                with self.assertRaisesRegex(RuntimeError,'unavailable'):
                    campaign.execute({'root':str(run)},run,spec,IDENTITY)
                adapter.assert_not_called()

    def test_modified_frozen_spec_never_qualifies(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            spec = fixture_run(run)
            changed = {**spec, "final": True}
            write_json(run / "spec.json", changed)
            try:
                report = campaign.make_report(run, changed, IDENTITY)
            except ValueError:
                pass
            else:
                self.assertFalse(report["qualification_passed"])

    def test_complete_fixture_passes_and_failure_marker_blocks(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            spec = fixture_run(run)
            self.assertTrue(campaign.make_report(run, spec, IDENTITY)["qualification_passed"])
            write_json(run / "failure.json", {"error": "failed verification"})
            self.assertFalse(campaign.make_report(run, spec, IDENTITY)["qualification_passed"])

    def test_equal_row_count_cannot_hide_duplicate_and_missing_warmups(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            data = fixture_rows()
            data[1] = dict(data[0])
            spec = fixture_run(run, data)
            self.assertFalse(campaign.make_report(run, spec, IDENTITY)["qualification_passed"])

    def test_contaminated_warmup_cannot_qualify(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            data = fixture_rows()
            data[0]["contaminated"] = True
            spec = fixture_run(run, data)
            self.assertFalse(campaign.make_report(run, spec, IDENTITY)["qualification_passed"])

    def test_interrupted_command_cannot_be_hidden_by_later_complete_samples(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            spec = fixture_run(run)
            with (run / "commands.jsonl").open("a") as journal:
                journal.write(json.dumps(dict(id="interrupted", event="start")) + "\n")
            self.assertFalse(campaign.make_report(run, spec, IDENTITY)["qualification_passed"])

    def test_truncated_sample_journal_is_not_silently_ignored(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            spec = fixture_run(run)
            with (run / "samples.jsonl").open("a") as journal:
                journal.write('{"project":')
            with self.assertRaises((ValueError, RuntimeError)):
                campaign.make_report(run, spec, IDENTITY)


@unittest.skipUnless(os.name == "posix", "coordinator workloads require POSIX")
class Operations(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.config = {"schema": 1, "root": str(self.root), "archives": str(self.root / "archives"),
                       "candidate": "/candidate", "make": "/make", "lock_path": str(self.root / "host.lock")}
        self.config_path = self.root / "config.json"
        write_json(self.config_path, self.config)
        self.identity_patch = mock.patch.object(campaign, "identity", return_value=IDENTITY)
        self.identity_patch.start()
        self.path_guard_patch = mock.patch.object(campaign, "require_local_path", create=True,
                                                 return_value={"local": True})
        self.path_guard_patch.start()

    def tearDown(self):
        self.identity_patch.stop()
        self.path_guard_patch.stop()
        self.temporary.cleanup()

    def call(self, *arguments):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = campaign.main([*arguments, "--config", str(self.config_path)])
        return result, output.getvalue()

    def test_report_rejects_stale_final_identity(self):
        report = complete_report()
        report["identity_sha256"] = "stale"
        write_json(self.root / "runs/final/report.json", report)
        _, output = self.call("report")
        self.assertFalse(json.loads(output)["final_success"])

    def test_report_rejects_subset_marked_final(self):
        report = complete_report()
        report["cells"] = report["cells"][:1]
        write_json(self.root / "runs/final/report.json", report)
        _, output = self.call("report")
        self.assertFalse(json.loads(output)["final_success"])

    def test_zero_samples_is_rejected_instead_of_selecting_default(self):
        with mock.patch.object(campaign, "execute") as execute:
            with self.assertRaises(ValueError):
                self.call("screen", "--run-id", "zero", "--samples", "0")
            execute.assert_not_called()
        self.assertFalse((self.root / "runs/zero").exists())

    def test_inapplicable_only_selection_fails_before_preparation(self):
        with mock.patch.object(campaign, "execute") as execute:
            with self.assertRaisesRegex(ValueError, "inapplicable"):
                self.call("screen", "--run-id", "not-applicable", "--project", "ffmpeg",
                          "--scenario", "recursive")
            execute.assert_not_called()
        self.assertFalse((self.root / "runs/not-applicable").exists())

    def test_new_cohort_freezes_adapter_reason_and_runs_applicable_selection(self):
        with mock.patch.object(campaign, "execute", return_value={}) as execute:
            self.call("screen", "--run-id", "recursive", "--project", "ffmpeg", "linux",
                      "--jobs", "8", "--scenario", "recursive")
        spec = json.loads((self.root / "runs/recursive/spec.json").read_text())
        self.assertEqual(spec["cells"], [["linux", 8, "recursive"]])
        self.assertEqual(spec["applicability"], APPLICABILITY)
        campaign.check_frozen(self.root / "runs/recursive", spec, IDENTITY)
        self.assertEqual(execute.call_args.args[2]["applicability"], APPLICABILITY)

    def test_final_rejects_project_or_scenario_subset(self):
        for arguments in (("--project", "ffmpeg"), ("--scenario", "warm-noop"), ("--jobs", "8")):
            with self.subTest(arguments=arguments), self.assertRaises(ValueError):
                self.call("qualify", "--run-id", "subset", "--final", *arguments)

    def prepare_resume(self, spec=None, ident=IDENTITY):
        run = self.root / "runs/resume"
        fixture_run(run)
        (run / "samples.jsonl").unlink()
        freeze(run, spec or {"tier": "screen", "samples": 1,
               "warmups": 0, "cells": [["ffmpeg", 8, "warm-noop"]], "final": False}, ident)
        return run

    def test_resume_refuses_changed_identity(self):
        self.prepare_resume(ident={**IDENTITY, "sha256": "stale"})
        with mock.patch.object(campaign, "execute", return_value={}) as execute, self.assertRaises(ValueError):
            self.call("resume", "--run-id", "resume")
        execute.assert_not_called()

    def test_resume_refuses_changed_frozen_spec(self):
        run = self.prepare_resume()
        spec = json.loads((run / "spec.json").read_text())
        spec["samples"] = 2
        write_json(run / "spec.json", spec)
        with mock.patch.object(campaign, "execute", return_value={}) as execute, self.assertRaises(ValueError):
            self.call("resume", "--run-id", "resume")
        execute.assert_not_called()

    def test_same_cohort_has_only_one_writer_even_for_diagnostics(self):
        run = self.prepare_resume()
        with campaign.MeasurementLock(exclusive=True, path=run / "cohort.lock", blocking=False):
            with mock.patch.object(campaign, "execute") as execute, self.assertRaises(BlockingIOError):
                self.call("resume", "--run-id", "resume")
            execute.assert_not_called()

    def test_resume_qualification_rechecks_review_and_correctness_receipts(self):
        self.prepare_resume(spec={"tier": "qualify", "samples": 7, "warmups": 2,
                                 "cells": [["ffmpeg", 8, "warm-noop"]], "final": False})
        with mock.patch.object(campaign, "execute") as execute, self.assertRaises(ValueError):
            self.call("resume", "--run-id", "resume")
        execute.assert_not_called()


class Receipts(unittest.TestCase):
    def receipt_config(self, root):
        evidence = root / "evidence.log"
        evidence.write_text("all checks passed\n")
        config = {}
        for kind in ("correctness", "review"):
            path = root / (kind + ".json")
            write_json(path, {"candidate_sha256": "candidate", "status": "passed",
                             "evidence": [{"path": str(evidence), "sha256":
                                hashlib.sha256(evidence.read_bytes()).hexdigest()}]})
            config[kind + "_receipt"] = str(path)
        return config, evidence

    def test_real_evidence_files_must_match_receipt_digests(self):
        with tempfile.TemporaryDirectory() as temporary:
            config, evidence = self.receipt_config(Path(temporary))
            campaign.check_receipts(config, IDENTITY)
            evidence.write_text("logs replaced or changed\n")
            with self.assertRaises(ValueError):
                campaign.check_receipts(config, IDENTITY)

    def test_nonexistent_evidence_or_bare_claim_never_passes(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            config, evidence = self.receipt_config(root)
            evidence.unlink()
            with self.assertRaises((ValueError, OSError)):
                campaign.check_receipts(config, IDENTITY)
            config, evidence = self.receipt_config(root)
            receipt = json.loads(Path(config["review_receipt"]).read_text())
            receipt["evidence"] = ["passed; trust this string"]
            write_json(Path(config["review_receipt"]), receipt)
            with self.assertRaises(ValueError):
                campaign.check_receipts(config, IDENTITY)


if __name__ == "__main__":
    unittest.main()

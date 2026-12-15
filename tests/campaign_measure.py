#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Small deterministic checks for campaign measurement/evidence accounting."""

import importlib.util
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


spec = importlib.util.spec_from_file_location(
    "campaign_measure", Path(__file__).resolve().parents[1] / "validation/campaign_measure.py")
measure = importlib.util.module_from_spec(spec)
spec.loader.exec_module(measure)


def rows(ratios=None):
    ratios = [.9] * 7 if ratios is None else ratios
    return [dict(project="fixture", jobs=8, scenario="noop", sample=sample,
                 variant=variant, warmup=False, status=0, verified=True, seconds=value)
            for sample, ratio in enumerate(ratios)
            for variant, value in (("baseline", 2), ("candidate", 2 * ratio))]


class Statistics(unittest.TestCase):
    def test_exact_small_sample_interval_and_strict_gate(self):
        result = measure.median_ratio_interval([.8, .9, .95, .97, .98, .99, 1])
        self.assertEqual(result["ratio_lower_95"], .8)
        self.assertEqual(result["ratio_upper_95"], 1)
        self.assertEqual(result["confidence_coverage"], .984375)
        self.assertTrue(result["parity_passed"])
        self.assertFalse(result["supported_superiority"])
        self.assertFalse(measure.median_ratio_interval([.9] * 6)["parity_passed"])
        self.assertTrue(measure.median_ratio_interval([.9] * 7)["supported_superiority"])
        self.assertFalse(measure.median_ratio_interval([.9] * 6 + [1.01])["parity_passed"])

    def test_large_sample_interval_has_at_least_95_percent_coverage(self):
        for count in range(7, 100):
            result = measure.median_ratio_interval([.9] * count)
            self.assertGreaterEqual(result["confidence_coverage"], .95)
            self.assertLessEqual(result["confidence_coverage"], 1)

    def test_bad_ratios_are_rejected(self):
        for value in (0, -1, float("inf"), float("nan"), True, None, "1"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                measure.median_ratio_interval([.9] * 7 + [value])
        self.assertFalse(measure.median_ratio_interval([])["parity_passed"])

    def summary(self, data, cells=None, samples=7):
        return measure.paired_summary(data, cells or [("fixture", 8, "noop")], samples)

    def test_all_expected_cells_required(self):
        self.assertTrue(self.summary(rows())["qualification_passed"])
        self.assertFalse(self.summary(rows(), [("fixture", 8, "noop"),
                                              ("fixture", 16, "noop")])["qualification_passed"])
        self.assertFalse(measure.paired_summary([], [], 7)["qualification_passed"])
        self.assertFalse(self.summary(rows(), samples=6)["qualification_passed"])
        self.assertFalse(self.summary(rows()[:-1])["qualification_passed"])
        self.assertFalse(self.summary(rows() + [rows()[0]])["qualification_passed"])
        self.assertFalse(self.summary(rows([.9] * 8))["qualification_passed"])

    def test_invalid_measurements_never_qualify(self):
        for key, value in (("status", 1), ("status", False), ("verified", False),
                           ("seconds", 0), ("seconds", math.nan),
                           ("warmup", None), ("incomplete", True),
                           ("contaminated", True), ("excluded_reason", "load"),
                           ("variant", "other"), ("sample", "0"), ("cancelled", True)):
            data = rows()
            data[0][key] = value
            with self.subTest(key=key, value=value):
                self.assertFalse(self.summary(data)["qualification_passed"])

    def test_warmups_discarded_but_failed_warmup_blocks(self):
        warmup = {**rows()[0], "warmup": True, "seconds": 100}
        warmup_candidate = {**warmup, "variant": "candidate"}
        self.assertTrue(self.summary([warmup, warmup_candidate] + rows())["qualification_passed"])
        warmup["status"] = 1
        self.assertFalse(self.summary([warmup, warmup_candidate] + rows())["qualification_passed"])

    def test_frozen_warmup_counts_and_ids_are_enforced(self):
        data = [{**row, "sample": row["sample"] + 2} for row in rows()]
        warm = [{**rows()[0], "sample": sample, "variant": variant, "warmup": True}
                for sample in range(2) for variant in ("baseline", "candidate")]
        def qualified(data):
            return measure.paired_summary(data, [("fixture", 8, "noop")], 7, warmups=2)["qualification_passed"]
        self.assertTrue(qualified(data + warm))
        self.assertFalse(qualified(data + warm[:-1]))
        self.assertFalse(qualified(data + warm + [warm[0]]))
        warm[-1]["contaminated"] = True
        self.assertFalse(qualified(data + warm))

    def test_unexpected_cell_cannot_be_silently_dropped(self):
        data = rows() + [{**rows()[0], "project": "unexpected"}]
        self.assertFalse(self.summary(data)["qualification_passed"])

    def test_ratio_overflow_does_not_make_report_unserializable(self):
        data = rows()
        data[0]["seconds"] = 1e-300
        data[1]["seconds"] = 1e300
        report = self.summary(data)
        self.assertFalse(report["qualification_passed"])
        json.dumps(report, allow_nan=False)


class Persistence(unittest.TestCase):
    def test_symlink_storage_redirect_is_rejected_before_following(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "native").mkdir()
            (root / "redirect").symlink_to(root / "native", target_is_directory=True)
            with mock.patch.object(measure, "local_filesystem", return_value={"local": True}):
                measure.require_local_path(root / "native" / "new-owned-directory")
                with self.assertRaisesRegex(ValueError, "symlink"):
                    measure.require_local_path(root / "redirect" / "new-owned-directory")
                with self.assertRaises(ValueError):
                    measure.require_local_path(root / "redirect" / ".." / "native")
            with mock.patch.object(measure, "local_filesystem", return_value={"local": False}), \
                    mock.patch.object(Path, "lstat") as metadata:
                with self.assertRaises(ValueError):
                    measure.require_local_path(root / "remote")
                metadata.assert_not_called()

    def test_resource_ledger_preserves_failed_and_incomplete_work(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "commands.jsonl"
            events = []
            for index, outcome in enumerate(("completed", "failed", None)):
                start = dict(id=str(index), event="start", category="verification", started_unix_ns=index*10**9)
                events.append(start)
                if outcome:
                    events.append({**start, "event": "complete", "outcome": outcome,
                                   "incomplete": outcome != "completed", "seconds": .5,
                                   "user_seconds": .2, "system_seconds": .1,
                                   "peak_individual_rss_kib": 100})
            path.write_text("".join(json.dumps(row) + "\n" for row in events))
            ledger = measure.resource_ledger([path])
            self.assertEqual(ledger["started_commands"], 3)
            self.assertEqual(ledger["completed_commands"], 2)
            self.assertEqual(ledger["incomplete_commands"], 1)
            totals = ledger["categories"]["verification"]
            self.assertEqual(totals["unsuccessful"], 2)
            self.assertEqual(totals["command_wall_seconds"], 1)
            self.assertEqual(totals["user_seconds"], .4)
            self.assertEqual(totals["peak_individual_rss_kib"], 100)
            self.assertIsNone(totals["cgroup_memory_peak_bytes"])
            self.assertEqual(ledger["elapsed_span_seconds"], 2)
            self.assertFalse(ledger["errors"])
            with path.open("a") as output:
                output.write('{"id":')
            self.assertTrue(measure.resource_ledger([path])["errors"])

    def test_local_filesystem_uses_longest_mount_and_fails_closed(self):
        table = ("1 0 1:1 / / rw - ext4 /dev/local rw\n"
                 "2 1 1:2 / /nas rw - nfs server:/data rw\n"
                 "3 1 1:3 / /mnt/c rw - 9p C: rw\n"
                 "4 1 1:4 / /layers rw - overlay overlay rw\n"
                 "5 1 1:5 / /native\\040space rw - ext4 /dev/local rw\n")
        for path, expected in (("/root/build", True), ("/nas/build", False),
                               ("/mnt/c/build", False), ("/layers/build", False),
                               ("/native space/build", True), ("/nas-like", True)):
            self.assertEqual(measure.local_filesystem(path, table)["local"], expected, path)
        self.assertFalse(measure.local_filesystem("/root", "bad mount table")["local"])
        self.assertFalse(measure.local_filesystem("/root", "")["local"])
        self.assertFalse(measure.local_filesystem("/root", table +
                         "6 1 1:6 / / rw - cifs //server/data rw\n")["local"])

    def test_atomic_json_preserves_old_file_on_invalid_payload(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "state.json"
            measure.atomic_json(path, {"revision": "one"})
            with self.assertRaises(ValueError):
                measure.atomic_json(path, {"ratio": math.nan})
            self.assertEqual(json.loads(path.read_text()), {"revision": "one"})
            self.assertEqual(len(list(path.parent.iterdir())), 1)
            measure.append_jsonl(path.with_suffix(".jsonl"), {"event": "start"})
            measure.append_jsonl(path.with_suffix(".jsonl"), {"event": "complete"})
            self.assertEqual(len(path.with_suffix(".jsonl").read_text().splitlines()), 2)

    @unittest.skipUnless(measure.fcntl is not None, "POSIX flock required")
    def test_shared_work_blocks_exclusive_measurement(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "measurement.lock"
            with measure.MeasurementLock(path=path), measure.MeasurementLock(path=path):
                with self.assertRaises(BlockingIOError):
                    with measure.MeasurementLock(exclusive=True, path=path, blocking=False):
                        self.fail("exclusive timing overlapped development")
            with measure.MeasurementLock(exclusive=True, path=path, blocking=False):
                with self.assertRaises(BlockingIOError):
                    with measure.MeasurementLock(path=path, blocking=False):
                        self.fail("development overlapped timing")

    def test_failed_cache_eviction_is_explicit(self):
        with mock.patch.object(os, "sync", create=True), mock.patch.object(
                Path, "write_text", side_effect=PermissionError("read only")):
            with self.assertRaisesRegex(RuntimeError, "unmeasured"):
                measure.evict_linux_caches()

    def test_command_audit_rejects_interruption_failure_duplicates_and_truncation(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "commands.jsonl"
            start = dict(id="one", event="start", command=["tool"], cwd="/work",
                         category="qualify", log="/logs/one")
            done = {**start, "event": "complete", "outcome": "completed",
                    "status": 0, "seconds": 1, "incomplete": False}
            for events, valid in (([start, done], True), ([start], False),
                                  ([done], False), ([start, done, done], False),
                                  ([start, {**done, "outcome": "interrupted"}], False),
                                  ([start, {**done, "command": ["other"]}], False)):
                path.write_text("".join(json.dumps(event) + "\n" for event in events))
                self.assertEqual(measure.audit_command_journal(path)["valid"], valid)
            path.write_text(json.dumps(start) + "\n{\"id\":")
            self.assertFalse(measure.audit_command_journal(path)["valid"])
            path.unlink()
            self.assertFalse(measure.audit_command_journal(path)["valid"])


@unittest.skipUnless(hasattr(os, "wait4"), "POSIX wait4 required")
class Commands(unittest.TestCase):
    def test_diagnostic_deadlines_do_not_poll_or_round_short_commands(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary, diagnostic_timeout=5)
            with mock.patch.object(measure.time, 'sleep', side_effect=AssertionError('polling biases timing')):
                result = runner([sys.executable, '-c', 'pass'], temporary, category='screen')
            self.assertEqual(result['status'], 0)
            self.assertEqual(result['wait_method'], 'pidfd-readiness-and-blocking-wait4')
            self.assertEqual(result['elapsed_clock'], 'CLOCK_MONOTONIC_RAW')

    def test_missing_deadline_monitor_fails_without_leaking_the_child(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary, diagnostic_timeout=5)
            with mock.patch.object(os, 'pidfd_open', side_effect=OSError('unavailable')), self.assertRaises(measure.CommandFailed) as failed:
                runner([sys.executable, '-c', 'import time; time.sleep(30)'],temporary)
            self.assertEqual(failed.exception.record['outcome'],'launch-failed')
            self.assertTrue(failed.exception.record['incomplete'])

    def test_supplied_environment_replaces_inherited_jobserver_values(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary, env={"MAKEFLAGS": "inherited", "KATI_JOBS": "24"})
            command = [sys.executable, "-c", "import os,json; print(json.dumps(dict(os.environ)))"]
            record = runner(command, temporary, env={"CAMPAIGN": "explicit"})
            environment = json.loads(Path(record["log"]).read_text())
            self.assertEqual(environment["CAMPAIGN"], "explicit")
            self.assertNotIn("MAKEFLAGS", environment)
            self.assertNotIn("KATI_JOBS", environment)
            record = runner(command, temporary)
            self.assertEqual(json.loads(Path(record["log"]).read_text())["MAKEFLAGS"], "inherited")

    def test_success_failure_and_launch_failure_are_all_journalled(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary)
            record = runner([sys.executable, "-c", "print('complete')"], temporary)
            self.assertEqual(record["status"], 0)
            self.assertEqual(record["outcome"], "completed")
            self.assertFalse(record["incomplete"])
            self.assertGreater(record["peak_individual_rss_kib"], 0)
            self.assertIsNone(record["cgroup_memory_peak_bytes"])
            self.assertIsNotNone(record["cgroup_unavailable_reason"])
            with self.assertRaises(measure.CommandFailed) as failed:
                runner([sys.executable, "-c", "raise SystemExit(23)"], temporary)
            self.assertEqual(failed.exception.record["status"], 23)
            with self.assertRaises(measure.CommandFailed) as missing:
                runner([str(Path(temporary) / "nonexistent-program")], temporary)
            self.assertEqual(missing.exception.record["outcome"], "launch-failed")
            events = [json.loads(line) for line in runner.journal.read_text().splitlines()]
            self.assertEqual([row["event"] for row in events], ["start", "complete"] * 3)
            self.assertEqual(len({row["id"] for row in events}), 3)

    def test_timeout_cleans_up_descendant_group_and_cannot_pass(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary, diagnostic_timeout=.15)
            pidfile = Path(temporary) / "child.pid"
            program = ("import os,time,pathlib\n"
                       "child=os.fork()\n"
                       f"if child: pathlib.Path({str(pidfile)!r}).write_text(str(child))\n"
                       "time.sleep(30)\n")
            with self.assertRaises(measure.CommandFailed) as timed:
                runner([sys.executable, "-c", program], temporary, category="diagnostic")
            self.assertEqual(timed.exception.record["outcome"], "timed-out")
            self.assertTrue(timed.exception.record["incomplete"])
            self.assertLess(timed.exception.record["seconds"], 3)
            self.assertTrue(pidfile.exists(), "child was not started")
            stat = Path("/proc") / pidfile.read_text() / "stat"
            if stat.exists():
                self.assertEqual(stat.read_text().rsplit(") ", 1)[1].split()[0], "Z")

    def test_no_implicit_timeout_without_configuration(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary)
            result = runner([sys.executable, "-c", "import time; time.sleep(.02)"],
                            temporary, category="qualification")
            self.assertEqual(result["status"], 0)

    def test_explicit_timeout_applies_to_screen_and_verify(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary, diagnostic_timeout=.03)
            for category in ("screen", "verify"):
                with self.subTest(category=category), self.assertRaises(measure.CommandFailed):
                    runner([sys.executable, "-c", "import time; time.sleep(10)"],
                           temporary, category=category)
        for value in (-1, 0, math.nan, math.inf, True, "1"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                measure.Runner("/unused", diagnostic_timeout=value)

    def test_live_background_descendant_blocks_success(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary)
            command = [sys.executable, "-c", "import os,time\n"
                       "if os.fork()==0: time.sleep(30)\n"]
            with self.assertRaises(measure.CommandFailed) as unfinished:
                runner(command, temporary)
            self.assertEqual(unfinished.exception.record["outcome"], "unfinished-descendants")
            self.assertTrue(unfinished.exception.record["unfinished_descendant_pids"])

    def test_guest_swap_activity_is_recorded_as_contamination(self):
        with tempfile.TemporaryDirectory() as temporary:
            runner = measure.Runner(temporary)
            snapshots = [dict(swap_pages_in=0, swap_pages_out=0),
                         dict(swap_pages_in=4, swap_pages_out=2)]
            with mock.patch.object(measure, "resource_snapshot", side_effect=snapshots):
                result = runner([sys.executable, "-c", "pass"], temporary)
            self.assertTrue(result["contaminated"])
            self.assertEqual(result["guest_swap_page_deltas"], dict(swap_pages_in=4, swap_pages_out=2))
            self.assertEqual(result["contamination_reasons"], ["guest-swap-activity"])


if __name__ == "__main__":
    unittest.main()

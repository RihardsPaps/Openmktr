# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Pure filesystem/mocked GCC bootstrap protocol; never runs any subprocess."""
import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "validation"))
from campaign_adapters import Adapter, AdapterBlocked


class CommandFailure(RuntimeError):
    def __init__(self, record):
        super().__init__("mock comparison failed")
        self.record = record


class GCCBootstrap(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.storage = patch("campaign_adapters.require_local_path", lambda p: Path(p).absolute())
        self.storage.start()
        self.config = dict(candidate="/tools/omktr", make="/tools/gmake", archives=str(self.root / "archives"))
        self.adapter = Adapter("gcc", self.config, self.root / "gcc", self.run_mock)
        self.work = self.adapter.root / "active-j24"
        self.build = self.work / "build"
        self.build.mkdir(parents=True)
        (self.work / "source").mkdir()
        (self.build / "config.status").write_text("mock configured c,c++ bootstrap\n")
        (self.build / "Makefile").write_text("mock unmodified configured bootstrap rules\n")
        self.adapter._write_owner(self.work, "candidate", 24)
        for marker in ("stage_current", "stage_last", "stage_final"):
            (self.build / marker).write_text("stage3\n")
        for folder, stage in (("stage1-gcc", "1"), ("prev-gcc", "2"), ("gcc", "3")):
            directory = self.build / folder
            directory.mkdir()
            for name in ("xgcc", "xg++", "cc1", "cc1plus"):
                (directory / name).write_text(stage + name)
            for name in ("toplev.o", "tree.o"):
                (directory / name).write_text("object-code:" + name)
        (self.build / "compare").write_text("timestamp\n")
        (self.build / "triplet/libstdc++-v3/src/.libs").mkdir(parents=True)
        self.calls, self.smokes, self.bodies = [], [], 0
        self.fail_compare = self.fail_restore = self.corrupt_restore = self.change_object = False
        self.bad_restore_marker = None
        timing = dict(completed=True, scenario="clean", ordered_three_stages_observed=True,
                      all_three_stages_observed=True, observations=[{"stage": s} for s in ("stage1", "stage2", "stage3")])
        self.state = dict(work=self.work, source=self.work / "source", build=self.build, cwd=self.build,
                          variant="candidate", owner_variant="candidate", jobs=24,
                          layout="sequential-canonical-v1", env=self.adapter.environment(), pending=[],
                          stage_observation=timing, stage_timing_receipt=timing)
        self.bounded = patch.object(self.adapter, "_bounded_run", side_effect=self.smoke_mock)
        self.bounded.start()

    def tearDown(self):
        self.bounded.stop()
        self.storage.stop()
        self.temporary.cleanup()

    def smoke_mock(self, state, command, seconds, category):
        self.smokes.append((list(command), seconds, category))
        return {"status": 0}

    def run_mock(self, argv, cwd, env, category):
        """Model pinned upstream stamp/layout semantics, never execute argv."""
        self.calls.append((argv, cwd, env, category))
        logs = self.work / "mock-logs"
        logs.mkdir(exist_ok=True)
        log = logs / f"{len(self.calls)}.log"
        record = dict(status=0, id=f"mock-{len(self.calls)}", log=str(log))
        if argv[0] == self.config["candidate"] and "--ninja" in argv:
            output = next((Path(x.split("=", 1)[1]) for x in argv if x.startswith("--output-dir=")),
                          self.build / ".openmktr/ninja")
            output.mkdir(parents=True, exist_ok=True)
            (output / "build.ninja").write_text("mock graph for " + argv[-1])
        if argv[-1] == "compare":
            if (self.build / "compare").exists():
                log.write_text("compare is up to date\n")
                return record
            self.bodies += 1
            (self.build / "gcc").rename(self.build / "stage3-gcc")
            (self.build / "prev-gcc").rename(self.build / "stage2-gcc")
            if (self.build / "extra").exists():
                (self.build / "extra").rename(self.build / "stage3-extra")
                (self.build / "prev-extra").rename(self.build / "stage2-extra")
            (self.build / "stage_current").unlink()
            if self.change_object:
                (self.build / "stage3-gcc/tree.o").write_text("unexpected changed object")
            if self.fail_compare:
                (self.build / ".bad_compare").write_text("gcc/tree.o differs\n")
                log.write_text("Bootstrap comparison failure!\n")
                record["status"] = 1
                raise CommandFailure(record)
            log.write_text("Comparing stages 2 and 3\nComparison successful.\n")
            (self.build / "compare").write_text("timestamp\n")
        elif argv[-1] == "stage3-start":
            log.write_text("ordinary stage3-start\n")
            if self.fail_restore:
                record["status"] = 1
                raise CommandFailure(record)
            # Upstream stage3-start first stages an already-active compiler
            # out again. This also models the old verifier's ineffective
            # compare-stamp path, rather than inventing a fixture exception.
            if (self.build / "stage_current").exists():
                (self.build / "gcc").rename(self.build / "stage3-gcc")
                (self.build / "prev-gcc").rename(self.build / "stage2-gcc")
                (self.build / "stage_current").unlink()
            (self.build / "stage3-gcc").rename(self.build / "gcc")
            (self.build / "stage2-gcc").rename(self.build / "prev-gcc")
            if (self.build / "stage3-extra").exists():
                (self.build / "stage3-extra").rename(self.build / "extra")
                (self.build / "stage2-extra").rename(self.build / "prev-extra")
            (self.build / "stage_current").write_text("stage3\n")
            if self.bad_restore_marker == "missing-current":
                (self.build / "stage_current").unlink()
            elif self.bad_restore_marker == "wrong-last":
                (self.build / "stage_last").write_text("stage2\n")
            elif self.bad_restore_marker == "parked-copy":
                shutil.copytree(self.build / "gcc", self.build / "stage3-gcc")
            if self.corrupt_restore:
                (self.build / "gcc/cc1").write_text("wrong restored compiler")
        else:
            raise AssertionError("unplanned command in pure mock: " + repr(argv))
        return record

    def verify(self, scenario="clean"):
        # The old public one-argument API lets the external baseline gate
        # demonstrate stamp/stale-observation failures rather than TypeError.
        self.state["scenario"] = scenario
        return self.adapter.gcc_bootstrap_verify(self.state)

    def test_existing_stamp_forces_only_real_compare_then_restores_stage3(self):
        stamp = self.build / "compare"
        before = stamp.stat()
        receipt = self.verify()
        self.assertEqual(self.bodies, 1)
        self.assertEqual([c[0][-1] for c in self.calls], ["compare", "stage3-start"])
        self.assertFalse(any("-B" in c[0] for c in self.calls))
        self.assertEqual(len(self.smokes), 4)
        self.assertEqual(receipt["stage_timing_scope"], "current_complete_bootstrap")
        archived = next((self.work / "gcc-verifications").glob("compare-*/compare-before"))
        self.assertEqual(archived.read_text(), "timestamp\n")
        self.assertEqual((archived.stat().st_ino, archived.stat().st_mtime_ns, archived.stat().st_mode),
                         (before.st_ino, before.st_mtime_ns, before.st_mode))
        self.assertEqual(stamp.read_text(), "timestamp\n")
        self.assertNotEqual(stamp.stat().st_ino, before.st_ino)
        self.assertFalse((self.build / "stage3-gcc").exists())

    def test_baseline_and_candidate_same_jobs_selected_tool_and_protocol(self):
        self.state.update(variant="baseline", owner_variant="baseline")
        self.adapter._write_owner(self.work, "baseline", 24)
        self.verify()
        self.assertEqual([c[0] for c in self.calls], [["/tools/gmake", "-j24", "compare"],
                                                   ["/tools/gmake", "-j24", "stage3-start"]])
        self.assertTrue(all(c[2] == self.state["env"] for c in self.calls))

    def test_candidate_verification_cannot_replace_normal_bootstrap_graph(self):
        normal = self.build / ".openmktr/ninja"
        normal.mkdir(parents=True)
        graph = normal / "build.ninja"
        graph.write_text("normal bootstrap graph")
        before = (graph.read_bytes(), graph.stat().st_mtime_ns)
        self.verify()
        self.assertEqual((graph.read_bytes(), graph.stat().st_mtime_ns), before)
        directories = [next(x.split("=", 1)[1] for x in call[0] if x.startswith("--output-dir="))
                       for call in self.calls]
        self.assertEqual(len(set(directories)), 1)
        self.assertTrue(Path(directories[0]).is_relative_to(self.work / "gcc-verifications"))

    def test_disjoint_objects_cannot_be_a_successful_comparison(self):
        for p in (self.build / "prev-gcc").glob("*.o"):
            p.unlink()
        (self.build / "prev-gcc/other.o").write_text("object")
        with self.assertRaisesRegex(AdapterBlocked, "corresponding object"):
            self.verify()
        self.assertEqual(self.smokes, [])
        self.assertTrue((self.build / "stage3-gcc").is_dir())
        self.assertEqual([c[0][-1] for c in self.calls], ["compare"])

    def test_comparison_cannot_modify_provenance(self):
        self.change_object = True
        with self.assertRaisesRegex(AdapterBlocked, "changed compiler/object provenance"):
            self.verify()
        self.assertEqual(self.smokes, [])

    def test_all_modules_record_matching_objects_and_legitimate_missing_counterparts(self):
        for directory in ("extra", "prev-extra"):
            folder = self.build / directory
            folder.mkdir()
            (folder / "library.o").write_text("library object")
        (self.build / "extra/only-stage3.o").write_text("upstream permits missing stage2 counterpart")
        self.verify()
        evidence = next((self.work / "gcc-verifications").glob("compare-*/comparison-objects.json"))
        proof = json.loads(evidence.read_text())
        self.assertIn("stage3-extra/library.o", proof["all_upstream_paired_objects"])
        self.assertEqual(proof["upstream_missing_stage2_skips"], ["stage3-extra/only-stage3.o"])

    def test_absent_stamp_still_runs_ordinary_comparison(self):
        (self.build / "compare").unlink()
        self.verify()
        self.assertEqual(self.bodies, 1)

    def test_shared_stamp_cannot_be_parked_as_owned(self):
        (self.work / "shared-stamp").hardlink_to(self.build / "compare")
        with self.assertRaisesRegex(AdapterBlocked, "exclusively owned regular"):
            self.verify()
        self.assertEqual(self.calls, [])

    def test_real_failure_preserves_layout_and_invalidates_seed_without_restoration(self):
        self.fail_compare = True
        self.state["gcc_seed_bootstrap"] = {"historical": "must be preserved in failure evidence only"}
        with self.assertRaises(CommandFailure):
            self.verify()
        self.assertNotIn("gcc_seed_bootstrap", self.state)
        self.assertNotIn("stage_timing_receipt", self.state)
        self.assertNotIn("gcc_seed_bootstrap", json.loads((self.work / "adapter-state.json").read_text()))
        self.assertFalse((self.build / "compare").exists())
        self.assertEqual((self.build / ".bad_compare").read_text(), "gcc/tree.o differs\n")
        self.assertTrue((self.build / "stage3-gcc").is_dir())
        self.assertEqual([c[0][-1] for c in self.calls], ["compare"])
        failure = next((self.work / "gcc-verifications").glob("compare-*/failure-before-restoration.json"))
        captured = json.loads(failure.read_text())
        self.assertIsNone(captured["layout"]["stage_current"])
        self.assertIn("objects", captured["layout"]["directories"]["stage3-gcc"])
        self.assertEqual((failure.parent / "failure-before-restoration-.bad_compare").read_text(), "gcc/tree.o differs\n")
        self.assertEqual(self.smokes, [])

    def test_restore_failure_retained_without_recreating_pass(self):
        self.fail_restore = True
        with self.assertRaises(CommandFailure):
            self.verify()
        self.assertTrue(list((self.work / "gcc-verifications").glob("compare-*/restoration-failure.json")))
        self.assertNotIn("gcc_last_verification", self.state)
        self.assertEqual(self.smokes, [])

    def test_wrong_active_compiler_after_restore_rejected(self):
        self.corrupt_restore = True
        with self.assertRaisesRegex(RuntimeError, "stage restoration changed compiler/object provenance"):
            self.verify()
        self.assertEqual(self.smokes, [])

    def test_unowned_workspace_does_not_touch_stamp(self):
        self.state["layout"] = "unknown"
        with self.assertRaisesRegex(AdapterBlocked, "owned canonical"):
            self.verify()
        self.assertEqual(self.calls, [])
        self.assertEqual((self.build / "compare").read_text(), "timestamp\n")

    def test_symlink_stamp_does_not_touch_destination(self):
        (self.build / "compare").unlink()
        target = self.work / "not-owned-stamp"
        target.write_text("preserve")
        (self.build / "compare").symlink_to(target)
        with self.assertRaisesRegex(AdapterBlocked, "exclusively owned regular"):
            self.verify()
        self.assertEqual(target.read_text(), "preserve")
        self.assertEqual(self.calls, [])

    def test_non_upstream_regular_stamp_is_not_owned_by_protocol(self):
        (self.build / "compare").write_text("unrelated user bytes")
        with self.assertRaisesRegex(AdapterBlocked, "pinned upstream marker"):
            self.verify()
        self.assertEqual((self.build / "compare").read_text(), "unrelated user bytes")
        self.assertEqual(self.calls, [])

    def test_clean_cannot_inherit_seed_timing(self):
        self.state.pop("stage_timing_receipt")
        self.state["gcc_seed_bootstrap"] = {"stage_timing": self.state["stage_observation"]}
        with self.assertRaisesRegex(AdapterBlocked, "requires current complete"):
            self.verify()
        self.assertEqual(self.calls, [])

    def test_end_to_end_requires_its_own_current_observation(self):
        with self.assertRaisesRegex(AdapterBlocked, "requires current complete"):
            self.verify("end-to-end")
        self.assertEqual(self.calls, [])

    def test_checkpoint_retains_seed_without_claiming_warm_stages(self):
        self.verify()
        self.adapter.checkpoint(self.state)
        self.adapter.restore(self.state)
        self.assertNotIn("stage_timing_receipt", self.state)
        self.assertNotIn("stage_observation", self.state)
        self.assertTrue(self.state["gcc_seed_bootstrap"])
        receipt = self.verify("warm-noop")
        self.assertEqual(receipt["stage_timing_scope"], "retained_complete_seed")

    def test_recursive_may_use_verified_seed(self):
        self.verify()
        self.adapter.checkpoint(self.state)
        self.adapter.restore(self.state)
        self.assertEqual(self.verify("recursive")["stage_timing_scope"], "retained_complete_seed")

    def test_failed_observation_clears_current_but_keeps_historical_seed(self):
        self.state["gcc_seed_bootstrap"] = {"history": True}
        with self.assertRaisesRegex(RuntimeError, "body failed"):
            with self.adapter.observe(self.state, "clean"):
                raise RuntimeError("body failed")
        self.assertNotIn("stage_timing_receipt", self.state)
        self.assertFalse(self.state["stage_observation"]["completed"])
        self.assertEqual(self.state["gcc_seed_bootstrap"], {"history": True})

    def test_new_unseen_observation_does_not_reuse_old_current(self):
        with self.adapter.observe(self.state, "clean"):
            self.assertNotIn("stage_timing_receipt", self.state)
        self.assertNotIn("stage_timing_receipt", self.state)
        self.assertFalse(self.state["stage_observation"]["ordered_three_stages_observed"])

    def observe_sequence(self, stages):
        path = self.build / "stage_current"
        path.write_text(stages[0])
        pending = iter(stages[1:])

        class Event:
            def wait(self, seconds):
                stage = next(pending, None)
                if stage is None:
                    return True
                path.write_text(stage)
                return False

            def set(self):
                pass

        class Thread:
            def __init__(self, target, daemon):
                self.target = target

            def start(self):
                self.target()

            def join(self):
                pass

        with patch("campaign_adapters.threading.Event", Event), patch("campaign_adapters.threading.Thread", Thread):
            with self.adapter.observe(self.state, "clean"):
                pass

    def test_ordered_current_stages_are_observed_without_sleep_or_process(self):
        self.observe_sequence(["stage1", "stage2", "stage3"])
        self.assertTrue(self.state["stage_timing_receipt"]["ordered_three_stages_observed"])

    def test_all_stage_names_out_of_order_are_not_full_bootstrap_proof(self):
        self.observe_sequence(["stage3", "stage2", "stage1"])
        self.assertTrue(self.state["stage_observation"]["all_three_stages_observed"])
        self.assertFalse(self.state["stage_observation"]["ordered_three_stages_observed"])
        self.assertNotIn("stage_timing_receipt", self.state)

    def test_capture_failure_preserves_failed_layout_without_restoration(self):
        self.fail_compare = True
        self.state["gcc_seed_bootstrap"] = {"history": True}
        original = shutil.copy2

        def copy(source, destination, **kwargs):
            if Path(destination).name == "failed-comparison.log":
                raise OSError("mock evidence write failure")
            return original(source, destination, **kwargs)

        with patch("campaign_adapters.shutil.copy2", side_effect=copy):
            with self.assertRaisesRegex(OSError, "mock evidence write failure"):
                self.verify()
        self.assertEqual([c[0][-1] for c in self.calls], ["compare"])
        self.assertTrue((self.build / "stage3-gcc").is_dir())
        self.assertFalse((self.build / "compare").exists())
        self.assertNotIn("gcc_seed_bootstrap", self.state)

    def test_partial_checkpoint_refused_before_copying_build(self):
        with self.assertRaisesRegex(AdapterBlocked, "complete verified bootstrap"):
            self.adapter.checkpoint(self.state)
        self.assertFalse((self.work / "checkpoint").exists())

    def assert_no_current_checkpoint_proof(self):
        self.assertNotIn("gcc_last_verification", self.state)
        self.assertNotIn("stage_timing_receipt", self.state)
        with self.assertRaisesRegex(AdapterBlocked, "complete verified bootstrap"):
            self.adapter.checkpoint(self.state)
        self.assertFalse((self.work / "checkpoint").exists())

    def test_bad_final_after_success_invalidates_old_checkpoint_proof(self):
        self.verify()
        (self.build / "stage_final").write_text("stage2\n")
        with self.assertRaisesRegex(AdapterBlocked, "stage_final"):
            self.verify()
        self.assert_no_current_checkpoint_proof()

    def test_lean_marker_after_success_invalidates_old_checkpoint_proof(self):
        self.verify()
        (self.build / "stage2-lean").touch()
        with self.assertRaisesRegex(RuntimeError, "lean stages"):
            self.verify()
        self.assert_no_current_checkpoint_proof()

    def test_partial_observation_after_success_cannot_checkpoint_old_verification(self):
        self.verify()
        with self.adapter.observe(self.state, "clean"):
            pass
        self.assert_no_current_checkpoint_proof()

    def test_failed_observation_after_success_cannot_checkpoint_old_verification(self):
        self.verify()
        with self.assertRaisesRegex(RuntimeError, "new body failed"):
            with self.adapter.observe(self.state, "clean"):
                raise RuntimeError("new body failed")
        self.assert_no_current_checkpoint_proof()

    def retained_seed(self):
        self.verify()
        self.adapter.checkpoint(self.state)
        self.adapter.restore(self.state)
        self.calls.clear()
        return self.state["gcc_seed_bootstrap"]

    def test_seed_timing_must_equal_its_exact_verified_receipt(self):
        seed = self.retained_seed()
        seed["stage_timing"]["total_observed_seconds"] = 123
        with self.assertRaisesRegex(AdapterBlocked, "seed timing differs"):
            self.verify("warm-noop")
        self.assertEqual(self.calls, [])

    def test_seed_receipt_path_must_remain_owned(self):
        seed = self.retained_seed()
        outside = self.work / "unowned-proof.json"
        shutil.copyfile(seed["verification"]["path"], outside)
        seed["verification"]["path"] = str(outside)
        with self.assertRaisesRegex(AdapterBlocked, "owned verification evidence"):
            self.verify("warm-noop")
        self.assertEqual(self.calls, [])

    def test_seed_hash_alone_is_not_a_passed_bootstrap_proof(self):
        seed = self.retained_seed()
        proof = json.loads(Path(seed["verification"]["path"]).read_text())
        proof["passed"] = False
        directory = self.work / "gcc-verifications/compare-not-passed"
        directory.mkdir()
        path = directory / "verified-bootstrap.json"
        path.write_text(json.dumps(proof))
        import hashlib
        seed["verification"] = {"path": str(path), "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
        with self.assertRaisesRegex(AdapterBlocked, "not a complete current bootstrap"):
            self.verify("warm-noop")
        self.assertEqual(self.calls, [])

    def test_restore_success_status_without_current_marker_is_not_completion(self):
        self.bad_restore_marker = "missing-current"
        with self.assertRaisesRegex(AdapterBlocked, "final active stage3 layout"):
            self.verify()
        self.assertEqual(self.smokes, [])

    def test_restore_success_status_with_wrong_last_stage_is_not_completion(self):
        self.bad_restore_marker = "wrong-last"
        with self.assertRaisesRegex(AdapterBlocked, "final active stage3 layout"):
            self.verify()
        self.assertEqual(self.smokes, [])

    def test_restore_cannot_leave_a_parked_third_stage_copy(self):
        self.bad_restore_marker = "parked-copy"
        with self.assertRaisesRegex(AdapterBlocked, "final active stage3 layout"):
            self.verify()
        self.assertEqual(self.smokes, [])

    def test_unowned_state_cannot_activate_another_variant(self):
        parked = self.adapter.root / "baseline-j24"
        parked.mkdir()
        self.adapter._write_owner(parked, "baseline", 24)
        self.state.update(work=self.work / "unowned", variant="baseline", owner_variant="baseline")
        with self.assertRaisesRegex(AdapterBlocked, "owned canonical"):
            self.verify()
        self.assertEqual(json.loads((self.work / "campaign-owner.json").read_text())["variant"], "candidate")
        self.assertTrue(parked.is_dir())
        self.assertFalse((self.adapter.root / "candidate-j24").exists())

    def test_read_only_stabilization_runs_no_commands_or_marker_writes(self):
        self.retained_seed()
        before = self.adapter.snapshot(self.state)
        markers = {name: (self.build / name).stat().st_mtime_ns
                   for name in ("stage_current", "stage_last", "stage_final", "compare")}
        self.smokes.clear()
        result = self.adapter.gcc_stabilization_verify(self.state, before)
        self.assertEqual(result["commands_executed"], 0)
        self.assertEqual(self.calls, [])
        self.assertEqual(self.smokes, [])
        self.assertEqual(markers, {name: (self.build / name).stat().st_mtime_ns for name in markers})

    def test_read_only_stabilization_rejects_changed_checkpoint_object(self):
        self.retained_seed()
        (self.build / "gcc/tree.o").write_text("stale unexpected object")
        # Even a snapshot taken after corruption must not replace the seed's
        # independently bound compiler/object bytes.
        with self.assertRaisesRegex(AdapterBlocked, "changed proven stage/compiler"):
            self.adapter.gcc_stabilization_verify(self.state, self.adapter.snapshot(self.state))
        self.assertEqual(self.calls, [])

    def test_read_only_stabilization_rejects_changed_configuration(self):
        self.retained_seed()
        (self.build / "config.status").write_text("different configuration")
        with self.assertRaisesRegex(AdapterBlocked, "checkpoint source/configuration/artifacts"):
            self.adapter.gcc_stabilization_verify(self.state, self.adapter.snapshot(self.state))
        self.assertEqual(self.calls, [])


if __name__ == "__main__":
    unittest.main()

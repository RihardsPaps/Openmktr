#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Terminal capsule graph-change and fallback regressions (local PC)."""
import json
import os
from pathlib import Path
import subprocess
import signal
import struct
import time
import tempfile
import unittest

from graph_features import graph_flags

BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()

class CapsuleFixture:
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="omktr-capsules-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.sequence = 0

    def run_command(self, args, check=True, env=None):
        result = subprocess.run(list(map(str, args)), cwd=self.root, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=120)
        if check:
            self.assertEqual(result.returncode, 0, result.stdout)
        return result

    def write(self, text):
        (self.root / "Makefile").write_text(text)

    def ninja_args(self, mode="reuse"):
        jobs = os.environ.get("OMKTR_TEST_NINJA_JOBS")
        options = [] if mode is None else [f"--internal-graph-capsules={mode}"]
        return ["--emit-ninja=.", "--no-cache", *(["-j" + jobs] if jobs else []), *options]

    def generate(self, mode="reuse", extra=(), check=True, env=None, execute=True):
        self.sequence += 1
        stats = self.root / f"stats-{self.sequence}.jsonl"
        result = self.run_command([BINARY, *self.ninja_args(mode),
                                   f"--stats-json={stats}", *extra, "all"], check, env)
        self.counters = {}
        if result.returncode == 0:
            for row in stats.read_text().splitlines():
                self.counters.update(json.loads(row)["counters"])
            if execute:
                self.run_command(["ninja", "-j" + os.environ.get("OMKTR_TEST_NINJA_JOBS", "4")])
        return result

    def count(self, name):
        return self.counters.get("capsule." + name, 0)

    def fixture(self, n=12):
        text = "VALUE = initial\n.PHONY: all\nall: " + " ".join(f"p{i}.cap" for i in range(n)) + "\n"
        for i in range(n):
            (self.root / f"s{i}").write_text(f"source{i}")
            text += f"p{i}.cap: m{i}\n\t@printf '%s' '$(VALUE) $+ $|' > $@\nm{i}: s{i}\n\t@cp $< $@\n"
        self.write(text)
        return text

    def seed(self):
        self.generate()
        self.generate()
        self.generate()
        self.assertGreater(self.count("accepted_packets"), 0)


class Capsules(CapsuleFixture, unittest.TestCase):
    def test_demand_expression_sharing_stops_at_target_scopes(self):
        text = "VALUE = global\nall: a b c d e f g\n" + "".join(
            f"{name}: input\n\t@printf '%s' '$(VALUE) $+' > $@\n"
            for name in "abcdefg")
        (self.root / "input").write_text("source")
        self.write(text + "e: VALUE = local\n")
        self.generate()
        self.assertGreater(self.count("safety.demand_expression_hits"), 0)
        for name in "abcdefg":
            self.assertEqual((self.root / name).read_text(),
                             ("local" if name == "e" else "global") + " input")

    def test_static_inspection_rechecks_scoped_and_dynamic_commands(self):
        (self.root / "input").write_text("x")
        self.write("VALUE = global\nall: a b c d e f\n" + "".join(
            f"{name}: input\n\t@printf '%s' '$(VALUE) $@' > $@\n"
            for name in "abcdef") +
            "d: VALUE = $(shell printf x >> effects; printf local)\n")
        flags = ("--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                 "--internal-capsule-admission=forced", "--internal-recipe-preparation=off")
        self.generate(extra=flags, execute=False)
        self.assertGreater(self.counters.get("recipe.static_inspection_hits", 0), 0)
        self.assertFalse((self.root / "effects").exists())
        self.run_command(["ninja", "-j4"])
        self.assertEqual((self.root / "effects").read_text(), "x")
        for name in "abcdef":
            self.assertEqual((self.root / name).read_text(),
                             ("local" if name == "d" else "global") + " " + name)

    def test_arena_declarations_follow_demand(self):
        selected = self.fixture(2)
        other = "".join(f"extra{i}.cap: s0\n\t@cp $< $@\n" for i in range(1024))
        self.write(selected + other)
        flags = ("--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                 "--internal-capsule-admission=forced", "--internal-resolved-subgraphs=off")
        for _ in range(3):
            self.generate(extra=flags)
            self.assertLessEqual(self.count("arena.declarations"), 3)
        self.assertEqual((self.root / "p1.cap").read_text(), "initial m1 ")
        self.write(selected.replace("all: p0.cap p1.cap", "all: extra999.cap") + other)
        self.generate(extra=flags)
        self.assertEqual((self.root / "extra999.cap").read_text(), "source0")
        self.assertLessEqual(self.count("arena.declarations"), 2)

    def test_ordinary_resolver_counts_shared_prerequisite_hit(self):
        (self.root / "shared").write_text("seed")
        self.write(".SUFFIXES:\n.PHONY: all\nall: left right\n"
                   "\t@cat left right > result\n"
                   "left: shared\n\t@cat $< > $@\n"
                   "right: shared\n\t@cat $< > $@\n")
        for mode in ("direct", "ninja"):
            with self.subTest(mode=mode):
                for output in ("left", "right", "result"):
                    (self.root / output).unlink(missing_ok=True)
                stats = self.root / f"{mode}-stats.jsonl"
                options = ["--emit-ninja=.", "--no-cache"] if mode == "ninja" else []
                self.run_command([BINARY, *options, "-r", "-j1",
                                  "--internal-graph-capsules=off", "--internal-resolved-subgraphs=off",
                                  f"--stats-json={stats}", "all"])
                if mode == "ninja":
                    self.run_command(["ninja", "-j1", "all"])
                self.assertEqual((self.root / "result").read_text(), "seedseed")
                counters = json.loads(stats.read_text())["counters"]
                self.assertEqual(counters["dependency.resolver_entries"], 5)
                self.assertEqual(counters["dependency.ordinary_resolver_entries"], 5)
                self.assertEqual(counters["dependency.authoritative_node_constructions"], 4)
                self.assertNotIn("capsule.ordinary_reconstructions", counters)
                print(json.dumps({"ordinary_resolver": {"mode": mode,
                    **{key: value for key, value in counters.items()
                       if key.startswith("dependency.")}}}, sort_keys=True))

    def test_auto_cheap_skips_store_and_advances_successful_horizon(self):
        text = self.fixture(1)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-admission=auto")
        for horizon in range(1, 4):
            self.write(text + f"UNUSED = {horizon}\n")
            self.generate(extra=options)
            self.assertEqual(self.count("admission.skipped_acquisition"), 1)
            self.assertEqual(self.count("admission.skipped_capture"), 1)
            self.assertEqual(self.count("admission.summary_staged"), 1)
            self.assertEqual(self.count("admission.horizon"), horizon)
            self.assertGreater(self.count("admission.nodes"), 0)
            self.assertGreater(self.count("admission.ordinary_ns"), 0)
            self.assertEqual(self.count("admission.ordinary_sample_clean"), 1)
            self.assertGreater(self.count("admission.ordinary_materialization_ns"), 0)
            self.assertEqual(self.count("store.loaded_bytes"), 0)
            self.assertEqual(self.count("captured_packets"), 0)
            self.assertEqual(self.count("admission.calibration_attempt"), 0)
            selected = next((self.root / ".omktr-generations").glob("*/current")).resolve()
            wire = (selected / ".kati_capsules.chunk-paged-admission").read_bytes()

            def field(data, offset):
                length, = struct.unpack_from("<Q", data, offset)
                start = offset + 8
                return data[start:start + length], start + length

            magic, at = field(wire, 0)
            _, at = field(wire, at)
            payload, at = field(wire, at)
            self.assertEqual(magic, b"OMKTR_GRAPH1")
            version, at = field(payload, 0)
            self.assertEqual(version, b"capsule-admission-v12")
            # Key, epoch, profile fields (including target scope), capture fields.
            for _ in range(2 + 16 + 12):
                _, at = field(payload, at)
            source, at = field(payload, at)
            self.assertEqual(os.fsdecode(source), selected.name)
            manifest, at = field(payload, at)
            self.assertEqual(manifest, b"")  # The sample belongs to this generation.
            self.assertEqual(len(payload) - at, 4 + 256)
            self.assertEqual(payload[at + 2:at + 4], b"01")
            if horizon > 1:
                self.assertEqual(self.count("admission.ordinary_cheap"), 1)
                self.assertGreater(self.count("admission.summary_read_bytes"), 0)
        self.assertEqual((self.root / "p0.cap").read_text(), "initial m0 ")
        self.write(text + "UNUSED = new-compatibility\n")
        self.generate(extra=(*options, "DEMAND_CONTEXT=changed"))
        self.assertEqual(self.count("admission.reset_compatibility"), 1)
        self.assertEqual(self.count("admission.changed_demand"), 1)
        self.assertEqual(self.count("admission.horizon"), 1)
        self.assertEqual(self.count("store.loaded_bytes"), 0)

    def test_auto_refuses_over_budget_model_key_before_store(self):
        self.fixture(1)
        self.generate(extra=("--internal-capsule-engine=arena", "--internal-capsule-admission=auto",
                             "LONG_UNUSED=" + "x" * 8192))
        self.assertEqual(self.count("admission.reset_key_budget"), 1)
        self.assertEqual(self.count("admission.skipped_acquisition"), 1)
        self.assertEqual(self.count("admission.summary_read_bytes"), 0)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertEqual(self.count("store.loaded_bytes"), 0)
        self.assertEqual((self.root / "p0.cap").read_text(), "initial m0 ")

    def test_model_capacity_refusal_keeps_ordinary_execution(self):
        env = {**os.environ, "OMKTR_TEST_MODEL_LIMIT": "0"}
        outputs = {}
        for mode in ("off", "auto", "forced"):
            root = self.root / mode
            root.mkdir()
            (root / "source").write_text("reference input\n")
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\n"
                "output: source\n\t@cat $< > $@\n")
            stats = root / "stats.jsonl"
            options = (["--internal-graph-capsules=off"] if mode == "off" else
                       ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                        "--internal-capsule-admission=" + mode])
            subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", *options,
                            f"--stats-json={stats}", "all"], cwd=root, env=env,
                           check=True, capture_output=True, timeout=120)
            subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env,
                           check=True, capture_output=True, timeout=120)
            counters = {}
            for line in stats.read_text().splitlines():
                counters.update(json.loads(line)["counters"])
            if mode != "off":
                self.assertEqual(counters.get("capsule.admission.model_capacity_refused"), 1)
                self.assertEqual(counters.get("capsule.admission.calibration_attempt", 0), 0)
                self.assertEqual(counters.get("capsule.admission.summary_read_bytes", 0), 0)
            outputs[mode] = (root / "output").read_bytes()
        self.assertEqual(outputs, {mode: b"reference input\n"
                                   for mode in ("off", "auto", "forced")})

    def test_auto_calibrates_once_per_class_across_100_edits(self):
        options = ("--internal-capsule-engine=arena", "--internal-capsule-admission=auto")
        graphs = (self.fixture(24), self.fixture(48))
        for edit in range(100):
            # Exercise different selected components under the same CLI demand.
            text = graphs[edit % 2].replace(".cap", f"-{edit % 3}.cap")
            self.write(text + f"UNUSED = {edit}\n"
                       "EFFECT := $(shell printf x >> effects)\n")
            self.generate(extra=options, execute=False)
            self.assertEqual(self.count("admission.horizon"), min(edit + 1, 8))
            self.assertEqual(self.count("admission.summary_staged"), 1)
            self.assertEqual(self.count("admission.skipped_acquisition"), 1)
            self.assertEqual(self.count("store.loaded_bytes"), 0)
            self.assertEqual(self.count("captured_packets"), 0)
            self.assertEqual(self.count("admission.calibration_markers"),
                             min(edit + 1, 2))
            self.assertGreater(self.count("admission.model_registered_reserved_bytes"), 0)
            self.assertLessEqual(self.count("admission.model_registered_reserved_bytes"),
                                 1024 * 1024)
            if edit < 2:
                self.assertEqual(self.count("admission.calibration_attempt"), 1)
                if not self.count("admission.calibration_deadline_overshoot"):
                    self.assertGreater(self.count("admission.calibration_probes"), 0)
                self.assertLessEqual(self.count("admission.calibration_nodes"), 64)
                self.assertLessEqual(self.count("admission.calibration_probe_bytes"),
                                     8 * 1024 * 1024)
                for clock in ("cpu", "wall"):
                    elapsed = self.count(f"admission.calibration_{clock}_ns")
                    self.assertGreater(elapsed, 0)
                    if elapsed > 20_000_000:
                        self.assertEqual(
                            self.count("admission.calibration_deadline_overshoot"), 1)
            else:
                self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertEqual((self.root / "effects").read_text(), "x" * 100)
        generations = list((self.root / ".omktr-generations").glob("*/g-*"))
        self.assertGreater(len(generations), 0)
        self.assertLessEqual(len(generations), 3)
        self.run_command(["ninja", "-j1"])
        self.assertEqual((self.root / "p47-0.cap").read_text(), "initial m47 ")

        env = {**os.environ, "W08_COMPATIBILITY_CHANGE": "active"}
        self.generate(extra=options, execute=False, env=env)
        self.assertEqual(self.count("admission.reset_compatibility"), 1)
        self.assertEqual(self.count("admission.changed_environment"), 1)
        self.assertEqual(self.count("admission.horizon"), 1)
        self.assertEqual(self.count("admission.calibration_attempt"), 1)
        self.assertEqual(self.count("admission.calibration_markers"), 1)

    @unittest.skipUnless(os.name == "posix", "generation writer lease")
    def test_auto_concurrent_attempt_is_reserved_once(self):
        import fcntl

        self.fixture(1)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-admission=auto")
        self.generate(extra=options, execute=False)
        writer = next((self.root / ".omktr-generations").glob("*/.writer"))
        prior = os.readlink(writer.parent / "current")
        text = self.fixture(36)
        self.write(text + "EFFECT := $(shell printf x >> effects)\n")
        stats = [self.root / f"concurrent-{job}.jsonl" for job in range(2)]
        processes = []
        try:
            with writer.open("r+") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                for path in stats:
                    processes.append(subprocess.Popen(
                        [str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         *options, f"--stats-json={path}", "all"],
                        cwd=self.root, stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT))
                effects = self.root / "effects"
                deadline = time.monotonic() + 20
                while not effects.exists() or len(effects.read_text()) != 2:
                    self.assertTrue(all(p.poll() is None for p in processes))
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.01)
                self.assertEqual(os.readlink(writer.parent / "current"), prior)
            for process in processes:
                output = process.communicate(timeout=20)[0]
                self.assertEqual(process.returncode, 0, output)
        finally:
            for process in processes:
                if process.poll() is None:
                    process.kill()
                    process.communicate(timeout=10)

        counters = [json.loads(path.read_text().splitlines()[-1])["counters"]
                    for path in stats]
        self.assertEqual(sorted(row["capsule.admission.horizon"]
                                for row in counters), [2, 3])
        self.assertEqual(sum(row.get("capsule.admission.calibration_attempt", 0)
                             for row in counters), 1)
        self.assertEqual(sum(row.get("capsule.admission.calibration_reserved", 0)
                             for row in counters), 1)
        self.assertTrue(all(row.get("capsule.store.loaded_bytes", 0) == 0
                            for row in counters))
        self.assertEqual((self.root / "effects").read_text(), "xx")

    def test_auto_attempt_survives_failed_publication(self):
        self.fixture(36)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-admission=auto")
        launcher = self.root / "ninja.sh"
        launcher.mkdir()
        failed = self.generate(extra=options, check=False, execute=False)
        self.assertNotEqual(failed.returncode, 0)
        journal = next((self.root / ".omktr-generations").glob(
            "*/.admission-attempts"))
        self.assertGreater(journal.stat().st_size, 0)
        self.assertLessEqual(journal.stat().st_size, 32 * 1024 + 128)
        self.assertFalse((journal.parent / "current").exists())
        launcher.rmdir()

        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("admission.horizon"), 1)
        self.assertEqual(self.count("admission.calibration_markers"), 1)
        self.assertEqual(self.count("admission.calibration_reserved"), 0)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertEqual(self.count("store.loaded_bytes"), 0)
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("admission.horizon"), 2)
        self.assertEqual(self.count("admission.calibration_markers"), 1)

    def test_failed_auto_attempt_is_carried_by_compatible_forced_publication(self):
        self.fixture(36)
        auto = ("--internal-capsule-engine=arena", "--internal-capsule-admission=auto")
        forced = ("--internal-capsule-engine=arena", "--internal-capsule-admission=forced")
        launcher = self.root / "ninja.sh"
        launcher.mkdir()
        failed = self.generate(extra=auto, check=False, execute=False)
        self.assertNotEqual(failed.returncode, 0)
        journal = next((self.root / ".omktr-generations").glob(
            "*/.admission-attempts"))
        self.assertFalse((journal.parent / "current").exists())
        launcher.rmdir()

        self.generate(extra=forced, execute=False)
        self.assertEqual(self.count("admission.horizon"), 1)
        self.assertEqual(self.count("admission.calibration_markers"), 1)
        self.assertEqual(self.count("admission.calibration_reserved"), 0)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertGreater(self.count("captured_packets"), 0)
        journal.unlink()

        self.generate(extra=auto, execute=False)
        self.assertEqual(self.count("admission.horizon"), 2)
        self.assertEqual(self.count("admission.calibration_markers"), 1)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertEqual(self.count("store.loaded_bytes"), 0)

    @unittest.skipUnless(os.name == "posix", "process-group interruption")
    def test_auto_attempt_survives_kill_before_publication(self):
        self.fixture(1)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-admission=auto")
        self.generate(extra=options, execute=False)
        current = next((self.root / ".omktr-generations").glob("*/current"))
        prior = os.readlink(current)
        journal = current.parent / ".admission-attempts"
        self.fixture(2000)
        process = subprocess.Popen(
            [str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", *options, "all"],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            start_new_session=True)
        try:
            deadline = time.monotonic() + 60
            while not journal.exists():
                self.assertIsNone(process.poll())
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.001)
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate(timeout=10)
            self.assertEqual(process.returncode, -signal.SIGKILL)
            self.assertEqual(os.readlink(current), prior)
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.communicate(timeout=10)

        self.fixture(90)
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("admission.horizon"), 2)
        self.assertEqual(self.count("admission.calibration_markers"), 1)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertEqual(self.count("store.loaded_bytes"), 0)

    def test_forced_refusal_does_not_start_calibration(self):
        text = self.fixture(24)
        self.write(text + "DEPFILE =\np0.cap: .KATI_DEPFILE = $(DEPFILE)\n")
        self.generate(extra=("--internal-capsule-engine=arena",
                             "--internal-capsule-admission=forced"), execute=False)
        self.assertGreater(self.count("refused_metadata_effect"), 0)
        self.assertEqual(self.count("admission.calibration_reserved"), 0)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertFalse(list((self.root / ".omktr-generations").glob(
            "*/.admission-attempts")))

    def test_admission_control_preserves_model_compatibility(self):
        self.fixture(24)
        auto = ("--internal-capsule-engine=arena", "--internal-capsule-admission=auto")
        forced = ("--internal-capsule-engine=arena", "--internal-capsule-admission=forced")
        self.generate(extra=auto)
        self.assertEqual(self.count("admission.horizon"), 1)
        self.assertEqual(self.count("admission.calibration_attempt"), 1)
        self.run_command([BINARY, "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                          *forced, "all"])
        for horizon in (3, 4, 5):
            self.generate(extra=forced)
            self.assertEqual(self.count("admission.horizon"), horizon)
            self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        current = next((self.root / ".omktr-generations").glob("*/current"))
        store = (current / ".kati_capsules").read_bytes()
        model = (current / ".kati_capsules.chunk-paged-admission").read_bytes()
        self.assertIn(b"--internal-capsule-admission=forced", store)
        self.assertNotIn(b"--internal-capsule-admission=forced", model)
        self.generate(extra=auto)
        self.assertEqual(self.count("admission.horizon"), 6)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertEqual(self.count("store.loaded_bytes"), 0)

        self.generate(extra=(*auto, "OPTION=--internal-capsule-admission=forced"))
        self.assertEqual(self.count("admission.changed_demand"), 1)
        self.assertEqual(self.count("admission.horizon"), 1)
        self.generate(extra=(*auto, "--internal-capsule-snapshot=offset"))
        self.assertEqual(self.count("admission.changed_options"), 1)
        self.assertEqual(self.count("admission.horizon"), 1)

    def test_larger_mixed_reuse_does_not_form_cost_candidate(self):
        self.fixture(24)
        forced = ("--internal-capsule-engine=arena", "--internal-capsule-admission=forced")
        self.generate(extra=("--internal-capsule-engine=arena", "--internal-capsule-admission=auto"))
        self.assertGreater(self.count("admission.nodes"), 64)
        self.assertEqual(self.count("admission.ordinary_sample_clean"), 1)
        self.assertEqual(self.count("store.loaded_bytes"), 0)
        self.generate(extra=forced)
        self.assertGreater(self.count("admission.nodes"), 64)
        self.assertGreater(self.count("admission.ordinary_ns"), 0)
        self.assertGreater(self.count("admission.ordinary_materialization_ns"), 0)
        self.assertEqual(self.count("admission.ordinary_sample_clean"), 0)
        self.assertEqual(self.count("admission.clean_seed_class_matched"), 0)
        self.assertEqual(self.count("admission.summary_checked_capture"), 1)
        unqualified = False
        for _ in range(5):
            self.generate(extra=forced)
            if self.count("admission.final_reuse_unqualified"):
                unqualified = True
                break
        self.assertTrue(unqualified, "no observed mixed/fallback attempt")
        self.assertEqual(self.count("admission.checked_class_preserved"), 1)
        self.assertGreater(self.count("admission.nodes"), 64)
        self.assertEqual(self.count("admission.cost_candidate_matched"), 0)
        self.assertEqual(self.count("admission.final_whole_reuse"), 0)
        self.assertGreater(self.count("admission.unqualified_resolution_ns"), 0)
        self.assertGreater(self.count("admission.unqualified_materialization_ns"), 0)
        print(json.dumps({"mixed_admission": {
            name: value for name, value in self.counters.items()
            if name.startswith("capsule.admission.")}}, sort_keys=True), flush=True)
        self.generate(extra=("--internal-capsule-engine=arena", "--internal-capsule-admission=auto"))
        self.assertEqual(self.count("admission.refused_unknown_ownership"), 1,
                         self.counters)
        self.assertEqual(self.count("store.loaded_bytes"), 0)

    def test_arena_safety_certificates_survive_new_process(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        self.generate(extra=options)
        self.assertGreater(self.count("safety.certificate_builds"), 0)
        self.write(text)
        self.generate(extra=options)
        self.generate(extra=options)
        self.assertGreater(self.count("safety.loaded_generations"), 0)
        self.assertGreater(self.count("arena.loaded_namespaces"), 0)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        self.assertGreater(self.count("safety.retained_hits"), 0)
        owned = self.count("admission.raw_payload_owned_peak")
        reserved = self.count("admission.raw_payload_reserved_peak")
        self.assertGreater(owned, 0)
        self.assertGreaterEqual(reserved, owned)
        self.assertLessEqual(reserved, 128 * 1024 * 1024)
        self.assertGreater(self.count("admission.unqualified_acquisition_ns"), 0)
        self.assertGreater(self.count("admission.unqualified_resolution_ns"), 0)
        self.assertGreater(self.count("admission.unqualified_materialization_ns"), 0)
        self.assertEqual(self.count("admission.calibration_attempt"), 0)
        self.assertEqual((self.root / "p2.cap").read_text(), "initial m2 ")

    def test_retained_metadata_certificate_rechecks_shell_binding(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        for _ in range(4):
            self.generate(extra=options)
        self.assertGreater(self.count("accepted_packets"), 0)
        self.assertGreater(self.count("safety.metadata_certificate_hits"), 0)
        self.assertGreater(self.count("safety.metadata_retained_hits"), 0)
        self.assertGreater(self.count("safety.metadata_component_reuses"), 0)
        self.write("SHELL := /bin/sh\n.SHELLFLAGS := -ec\n" + text)
        for i in range(3):
            (self.root / f"p{i}.cap").unlink(missing_ok=True)
        self.generate(extra=options)
        self.assertEqual((self.root / "p2.cap").read_text(), "initial m2 ")
        self.generate("off")
        self.assertEqual((self.root / "p2.cap").read_text(), "initial m2 ")

    def test_owned_explicit_component_safety_rechecks_global(self):
        text = (".SUFFIXES:\nVALUE = first\n.PHONY: all\nall: bundle.cap\n"
                "bundle.cap: one two\n\t@printf '%s' '$(VALUE)' > bundle.cap\n"
                "one: source1\n\t@printf '%s' '$(VALUE)' > one\n"
                "two: source2\n\t@printf '%s' '$(VALUE)' > two\n"
                "source1:\nsource2:\n")
        self.write(text)
        for name in ("source1", "source2"):
            (self.root / name).write_text("input")
        for name in ("bundle.cap", "one", "two"):
            (self.root / name).write_text("first")
        options = ("--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                   "--no-builtin-rules")
        self.generate(extra=options)
        self.assertGreater(self.count("safety.component_certificates_staged"), 0,
                           self.counters)
        self.assertGreater(self.count("safety.component_class_capture_reuses"), 0,
                           self.counters)
        self.assertGreater(self.count("safety.draft_released_before_save"), 0,
                           self.counters)
        cold_counters = dict(self.counters)
        self.generate(extra=options)
        self.assertGreater(self.count("safety.component_certificate_hits"), 0,
                           (cold_counters, self.counters))
        self.assertGreater(self.count("safety.component_demand_reductions"), 0)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        self.assertGreater(self.count("arena.owned_record_hits"), 0)
        self.assertGreater(self.count("consumer_entries"), 0)
        self.assertEqual(self.count("consumer_producers"), 5)
        self.assertEqual(self.count("deoptimizations"), 0)
        self.assertEqual(self.count("arena.root_key_serializations"), 0)
        self.assertEqual(self.count("safety.component_producer_guard_checks"), 0)
        self.assertEqual((self.root / "bundle.cap").read_text(), "first")
        print(json.dumps({"component_safety_cold": cold_counters,
                          "component_safety_warm": self.counters},
                         sort_keys=True), flush=True)
        self.write(text + "source%: ; @:\n")
        self.generate(extra=options)
        self.assertEqual(self.count("safety.component_demand_reductions"), 0)
        self.assertEqual((self.root / "bundle.cap").read_text(), "first")
        self.generate("off", extra=("--no-builtin-rules",))
        self.assertEqual((self.root / "bundle.cap").read_text(), "first")
        def prime_fresh():
            temp = tempfile.TemporaryDirectory(prefix="omktr-component-proof-")
            self.addCleanup(temp.cleanup)
            self.root = Path(temp.name)
            self.write(text)
            for name in ("source1", "source2"):
                (self.root / name).write_text("input")
            for name in ("bundle.cap", "one", "two"):
                (self.root / name).write_text("first")
            self.generate(extra=options)
            self.generate(extra=options)
            self.assertGreater(self.count("safety.component_certificate_hits"), 0,
                               self.counters)
            self.assertEqual(self.count("consumer_producers"), 5)
        for observer in (".VARIABLES", ".KATI_SYMBOLS"):
            for order in ("bundle.cap watch", "watch bundle.cap"):
                prime_fresh()
                self.write(text.replace("all: bundle.cap", "all: " + order) +
                           ".PHONY: watch FORCE\nwatch: FORCE\n" +
                           f"\t@printf '%s' '$({observer})' > watch\n")
                self.generate(extra=options)
                self.assertGreater(self.count("arena.authoritative_adoptions"), 0,
                                   self.counters)
                self.assertGreater(self.count("safety.component_live_demand_vetoes"),
                                   0, self.counters)
                self.assertEqual(self.count("safety.component_demand_reductions"), 0)
                self.assertEqual(self.count("consumer_entries"), 0)
                expected = (self.root / "watch").read_bytes()
                self.generate("off", extra=("--no-builtin-rules",))
                self.assertEqual((self.root / "watch").read_bytes(), expected)
                self.run_command([BINARY, "--internal-graph-capsules=off", "--no-builtin-rules", "all"])
                self.assertEqual((self.root / "watch").read_bytes(), expected)
        # Restore and prove the same settled component before changing VALUE.
        prime_fresh()
        self.write(text.replace("VALUE = first", "VALUE = second"))
        self.generate(extra=options)
        self.assertGreater(self.count("arena.owned_record_hits"), 0, self.counters)
        self.assertEqual(self.count("safety.component_demand_reductions"), 0)
        self.assertEqual((self.root / "bundle.cap").read_text(), "second")
        prime_fresh()
        self.write(text.replace("VALUE = first", "VALUE = second"))
        self.generate("off", extra=("--no-builtin-rules",))
        self.assertEqual((self.root / "bundle.cap").read_text(), "second")
        for name in ("bundle.cap", "one", "two"):
            (self.root / name).unlink(missing_ok=True)
        self.run_command([BINARY, "--internal-graph-capsules=off", "--no-builtin-rules", "all"])
        self.assertEqual((self.root / "bundle.cap").read_text(), "second")
        prime_fresh()
        self.write(text.replace("VALUE = first", "export VALUE = exported"))
        self.generate(extra=options)
        # Export metadata can invalidate the snapshot before owner admission.
        print(json.dumps({"component_export_changed": self.counters},
                         sort_keys=True), flush=True)
        self.assertEqual(self.count("safety.component_demand_reductions"), 0)
        self.assertEqual((self.root / "bundle.cap").read_text(), "exported")
        prime_fresh()
        self.write(text.replace("VALUE = first", "export VALUE = exported"))
        self.generate("off", extra=("--no-builtin-rules",))
        self.assertEqual((self.root / "bundle.cap").read_text(), "exported")
        for name in ("bundle.cap", "one", "two"):
            (self.root / name).unlink()
        self.run_command([BINARY, "--internal-graph-capsules=off", "--no-builtin-rules", "all"])
        self.assertEqual((self.root / "bundle.cap").read_text(), "exported")
        prime_fresh()
        self.write(".EXPORT_ALL_VARIABLES:\nEFFECT = $(file >>effects,seen)\n" + text)
        (self.root / "effects").unlink(missing_ok=True)
        self.generate(extra=options)
        self.assertEqual(self.count("safety.component_demand_reductions"), 0)
        enabled_effects = (self.root / "effects").read_bytes()
        self.assertTrue(enabled_effects)
        prime_fresh()
        self.write(".EXPORT_ALL_VARIABLES:\nEFFECT = $(file >>effects,seen)\n" + text)
        self.generate("off", extra=("--no-builtin-rules",))
        self.assertEqual((self.root / "effects").read_bytes(), enabled_effects)
        self.assertEqual((self.root / "bundle.cap").read_text(), "first")

    def test_owned_component_missing_binding_becomes_defined(self):
        text = (".SUFFIXES:\n.PHONY: all\nall: bundle.cap\n"
                "bundle.cap: source\n"
                "\t@printf '%s' '$(COMPONENT_MISSING)' > bundle.cap\n"
                "source:\n")
        self.write(text)
        (self.root / "source").write_text("input")
        (self.root / "bundle.cap").write_text("")
        environment = dict(os.environ)
        environment.pop("COMPONENT_MISSING", None)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                   "--no-builtin-rules")
        self.generate(extra=options, env=environment)
        self.assertGreater(self.count("safety.component_certificates_staged"), 0,
                           self.counters)
        self.generate(extra=options, env=environment)
        self.assertGreater(self.count("safety.component_certificate_hits"), 0,
                           self.counters)
        self.assertGreater(self.count("safety.undefined_binding_id_hits"), 0,
                           self.counters)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        self.assertEqual(self.count("consumer_producers"), 2)
        self.assertEqual((self.root / "bundle.cap").read_text(), "")
        print(json.dumps({"component_undefined_warm": self.counters},
                         sort_keys=True), flush=True)
        self.write("COMPONENT_MISSING = defined\n" + text)
        self.generate(extra=options, env=environment)
        # This can refuse at the current tuple before component admission.
        self.assertGreater(self.count("store.loaded_records"), 0, self.counters)
        self.assertGreater(self.count("safety.retained_projection_misses"), 0,
                           self.counters)
        print(json.dumps({"component_undefined_changed": self.counters},
                         sort_keys=True), flush=True)
        self.assertEqual(self.count("safety.component_demand_reductions"), 0)
        self.assertEqual((self.root / "bundle.cap").read_text(), "defined")
        temp = tempfile.TemporaryDirectory(prefix="omktr-missing-control-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.write(text)
        (self.root / "source").write_text("input")
        (self.root / "bundle.cap").write_text("")
        self.generate(extra=options, env=environment)
        self.generate(extra=options, env=environment)
        self.assertGreater(self.count("safety.component_certificate_hits"), 0)
        self.write("COMPONENT_MISSING = defined\n" + text)
        self.generate("off", extra=("--no-builtin-rules",), env=environment)
        self.assertEqual((self.root / "bundle.cap").read_text(), "defined")
        (self.root / "bundle.cap").unlink()
        self.run_command([BINARY, "--internal-graph-capsules=off", "--no-builtin-rules", "all"],
                         env=environment)
        self.assertEqual((self.root / "bundle.cap").read_text(), "defined")

    def test_arena_inherited_exact_pattern_scope_merge(self):
        text = (".PHONY: all\nall: export PARENT = inherited\n"
                "all: out.cap\n%.cap: PATTERN = pattern\n"
                "out.cap: EXACT = exact\nout.cap: source\n"
                "\t@printf '%s %s %s' '$(PARENT)' '$(PATTERN)' '$(EXACT)' > $@\n")
        self.write(text)
        (self.root / "source").write_text("input")
        for _ in range(3):
            self.generate(extra=("--internal-capsule-engine=arena",))
            self.assertEqual((self.root / "out.cap").read_text(),
                             "inherited pattern exact")
        self.assertGreater(self.count("arena.scoped_authoritative_adoptions"), 0)
        self.assertEqual(self.count("arena.root_key_serializations"), 0)
        self.assertGreater(self.count("consumer_entries"), 0)
        self.assertGreater(self.count("consumed_target.out.cap"), 0)
        self.assertEqual(self.count("deoptimizations"), 0)
        self.assertNotIn("capsule.ordinary_reconstructions", self.counters)
        self.write(text.replace("PARENT = inherited", "PARENT = changed"))
        self.generate(extra=("--internal-capsule-engine=arena",))
        self.assertEqual((self.root / "out.cap").read_text(), "changed pattern exact")
        self.generate("off")
        self.assertEqual((self.root / "out.cap").read_text(), "changed pattern exact")
        (self.root / "out.cap").unlink()
        self.run_command([BINARY, "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena", "all"])
        self.assertEqual((self.root / "out.cap").read_text(), "changed pattern exact")
        (self.root / "out.cap").unlink()
        self.run_command([BINARY, "--internal-graph-capsules=off", "all"])
        self.assertEqual((self.root / "out.cap").read_text(), "changed pattern exact")

    def test_arena_offset_safety_survives_new_process(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-snapshot=offset")
        self.generate(extra=options)
        self.assertGreater(self.count("safety.certificate_builds"), 0)
        self.write(text)
        self.generate(extra=options)
        self.generate(extra=options)
        self.assertGreater(self.count("safety.loaded_generations"), 0)
        self.assertGreater(self.count("arena.loaded_namespaces"), 0)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        self.assertGreater(self.count("safety.retained_hits"), 0)
        self.assertEqual((self.root / "p2.cap").read_text(), "initial m2 ")
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        stats = self.root / "offset-resident-stats.jsonl"
        arguments = [*self.ninja_args(), *options]
        with CapsuleWorker(BINARY, self.root) as worker:
            result = worker.request([*arguments, f"--stats-json={stats}", "all"])
            self.assertEqual(result["returncode"], 0, result["stderr"])
            counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
            self.assertGreater(counters.get("capsule.store.resident_records", 0), 0)
            self.assertGreater(counters.get("capsule.safety.retained_hits", 0), 0)

            # The read-only worker published only its graph. Publish a cold
            # Store while its original seed remains pinned.
            self.generate(extra=options, execute=False)
            self.assertTrue((self.root / ".kati_capsules").is_file())
            cold_stats = self.root / "offset-cold-stats.jsonl"
            self.write(text.replace("VALUE = initial", "VALUE = cold"))
            result = worker.request([*arguments, f"--stats-json={cold_stats}",
                                     "DEMAND_CONTEXT=changed", "all"])
            self.assertEqual(result["returncode"], 0, result["stderr"])
            counters = json.loads(cold_stats.read_text().splitlines()[-1])["counters"]
            old = counters.get("capsule.admission.raw_old_payload_bytes", 0)
            reserved = counters.get("capsule.admission.raw_payload_reserved_peak", 0)
            self.assertGreater(old, 0)
            self.assertLessEqual(old, 64 * 1024 * 1024)
            self.assertGreater(reserved, old)
            self.assertLessEqual(reserved, 128 * 1024 * 1024)
            self.assertEqual(counters.get("capsule.store.resident_records", 0), 0)
        self.run_command(["ninja", "-j1"])
        self.assertEqual((self.root / "p2.cap").read_text(), "cold m2 ")

    def test_equal_scoped_roots_use_checked_typed_scope(self):
        text = ("GLOBAL = outer\n.PHONY: all\nall: a.cap b.cap\n"
                "a.cap b.cap: VALUE = $(GLOBAL)\n"
                "a.cap: source-a\n\t@printf '%s' '$(VALUE)' > a.cap\n"
                "b.cap: source-b\n\t@printf '%s' '$(VALUE)' > b.cap\n")
        self.write(text)
        for name in ("source-a", "source-b"):
            (self.root / name).write_text("input")
        options = ("--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena")
        for _ in range(3):
            self.generate(extra=options)
        self.assertGreater(self.count("arena.scoped_authoritative_adoptions"), 0,
                           self.counters)
        self.assertGreater(self.count("arena.root_scope_typed_checks"), 0,
                           self.counters)
        self.assertGreater(self.count("arena.final_scope_typed_checks"), 0,
                           self.counters)
        self.assertGreater(self.counters.get("reuse.descriptor.typed_scope_hits", 0),
                           0, self.counters)
        self.assertGreater(self.count("consumer_entries"), 0)
        self.assertEqual((self.root / "a.cap").read_text(), "outer")
        self.assertEqual((self.root / "b.cap").read_text(), "outer")
        for binding, expected in (("GLOBAL = changed", "changed"),
                                  ("", "")):
            self.write(text.replace("GLOBAL = outer", binding))
            for name in ("a.cap", "b.cap"):
                (self.root / name).unlink(missing_ok=True)
            self.generate(extra=options)
            self.assertEqual((self.root / "a.cap").read_text(), expected)
            self.assertEqual((self.root / "b.cap").read_text(), expected)
            for name in ("a.cap", "b.cap"):
                (self.root / name).unlink()
            self.generate("off")
            self.assertEqual((self.root / "a.cap").read_text(), expected)
            self.assertEqual((self.root / "b.cap").read_text(), expected)

    def test_arena_scope_append_uses_ordinary_fallback(self):
        text = ("VALUE = initial\n.PHONY: all\nall: out.cap\n"
                "out.cap: VALUE += appended\nout.cap: source\n"
                "\t@printf '%s' '$(VALUE)' > $@\n")
        self.write(text)
        (self.root / "source").write_text("input")
        for _ in range(3):
            self.generate(extra=("--internal-capsule-engine=arena",))
        self.assertEqual(self.count("arena.scoped_authoritative_adoptions"), 0)
        self.assertEqual((self.root / "out.cap").read_text(), "initial appended")
        self.write(text.replace("VALUE = initial", "VALUE = changed"))
        self.generate(extra=("--internal-capsule-engine=arena",))
        self.assertEqual((self.root / "out.cap").read_text(), "changed appended")
        self.generate("off")
        self.assertEqual((self.root / "out.cap").read_text(), "changed appended")

    def test_validation_edge_keeps_ordinary_scope(self):
        self.write(".SUFFIXES:\n.PHONY: all\n"
                   "all: export OMKTR_ANCESTOR_PROBE = ancestor\n"
                   "all: parent.cap\n"
                   "parent.cap: export OMKTR_VALIDATION_PROBE_NAME = scoped\n"
                   "parent.cap: .KATI_VALIDATIONS := check.cap\n"
                   "parent.cap: source\n\t@printf parent > $@\n"
                   "check.cap: check-source\n"
                   "\t@printf '%s|%s|%s|%s' '$(OMKTR_ANCESTOR_PROBE)' "
                   "\"$${OMKTR_ANCESTOR_PROBE-absent}\" "
                   "'$(OMKTR_VALIDATION_PROBE_NAME)' "
                   "\"$${OMKTR_VALIDATION_PROBE_NAME-absent}\" > $@\n")
        (self.root / "source").write_text("input")
        (self.root / "check-source").write_text("input")
        env = dict(os.environ)
        env.pop("OMKTR_VALIDATION_PROBE_NAME", None)
        env.pop("OMKTR_ANCESTOR_PROBE", None)
        options = ("--internal-capsule-engine=arena", "--use-ninja-validations")
        self.generate("off", extra=("--use-ninja-validations",), env=env)
        expected = (self.root / "check.cap").read_text()
        self.assertEqual(expected, "ancestor|absent|scoped|absent")
        for _ in range(3):
            for name in ("parent.cap", "check.cap"):
                (self.root / name).unlink(missing_ok=True)
            self.generate(extra=options, env=env)
            self.assertEqual((self.root / "check.cap").read_text(), expected)
    def test_arena_retained_safety_rechecks_scoped_recursive_binding(self):
        options = ("--internal-capsule-engine=arena",)
        template = (self.fixture(3) + "OUTER = $(INNER)\n"
                    "p0.cap: {binding}\n"
                    "p0.cap: ; @printf '%s' '$(OUTER)' > $@\n")
        self.write(template.format(binding="INNER = first"))
        self.generate(extra=options)
        self.generate(extra=options)
        self.assertGreater(self.count("safety.retained_hits"), 0)
        self.assertEqual((self.root / "p0.cap").read_text(), "first")
        self.write(template.format(binding="INNER = second"))
        self.generate(extra=options)
        self.assertGreater(self.count("safety.loaded_generations"), 0)
        self.assertGreater(self.count("safety.retained_projection_misses"), 0)
        self.assertGreater(self.count("safety.certificate_builds"), 0)
        self.assertEqual((self.root / "p0.cap").read_text(), "second")

    def test_arena_retained_safety_binding_transitions(self):
        options = ("--internal-capsule-engine=arena",)
        template = (self.fixture(3) + "OUTER = $(INNER)\n"
                    "{global_binding}\n{scope_binding}\n"
                    "p0.cap: ; @printf '%s' '$(OUTER)' > $@\n")
        cases = [
            ("INNER = global", "p0.cap: INNER = local", "", "global"),
            ("", "", "p0.cap: INNER = defined", "defined"),
            ("", "p0.cap: INNER = value", "p0.cap: INNER := value", "value"),
            ("", "p0.cap: INNER = value", "p0.cap: export INNER = value", "value"),
            ("", "p0.cap: INNER = value", "p0.cap: override INNER = value", "value"),
            ("", "p0.cap: INNER = value", "p0.cap: unexport INNER = value", "value"),
            ("", "p0.cap: export INNER = value",
             "p0.cap: export INNER = value\np0.cap: unexport INNER = value", "value"),
        ]
        for global_binding, before, after, expected in cases:
            with self.subTest(before=before, after=after):
                self.write(template.format(global_binding=global_binding,
                                           scope_binding=before))
                self.generate(extra=options)
                self.generate(extra=options)
                self.assertGreater(self.count("safety.retained_hits"), 0)
                self.write(template.format(global_binding=global_binding,
                                           scope_binding=after))
                self.generate(extra=options)
                self.assertGreater(self.count("safety.retained_projection_misses"), 0)
                self.assertGreater(self.count("safety.certificate_builds"), 0)
                self.assertEqual((self.root / "p0.cap").read_text(), expected)

    def test_arena_oversized_certificate_preserves_other_records(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        for _ in range(3):
            self.generate(extra=options)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        self.write(text + "all: giant.cap\ngiant.cap: m0\n" + "\t@:\n" * 8193)
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("safety.uncacheable_keys"), 0)
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("safety.loaded_generations"), 0)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        self.assertGreater(self.count("safety.uncacheable_keys"), 0)

    def test_arena_scoped_export_and_unexport_reach_recipe(self):
        text = (self.fixture(3) + "SCOPE_BINDING\n"
                "p0.cap: ; @printf '%s|%s' '$(INNER)' "
                '"$${INNER-absent}" > $@\n')
        options = ("--internal-capsule-engine=arena",)
        before = "p0.cap: INNER = value"
        self.write(text.replace("SCOPE_BINDING", before))
        for _ in range(3):
            self.generate(extra=options)
        self.assertEqual((self.root / "p0.cap").read_text(), "value|absent")
        for binding, expected in (
            ("p0.cap: export INNER = value", "value|value"),
            ("p0.cap: export INNER = value\np0.cap: unexport INNER = value",
             "value|absent"),
        ):
            self.write(text.replace("SCOPE_BINDING", binding))
            self.generate(extra=options)
            self.assertGreater(self.count("safety.retained_projection_misses"), 0)
            self.assertEqual((self.root / "p0.cap").read_text(), expected)

    def test_arena_owned_record_survives_separate_component_edit(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        for _ in range(3):
            self.generate(extra=options)
        self.assertEqual(self.count("arena.authoritative_adoptions"), 3)
        self.assertEqual(self.count("arena.root_key_serializations"), 0)
        self.assertEqual(self.count("arena.root_key_bytes"), 0)
        self.write(text.replace("'$(VALUE) $+ $|'", "'edited $+ $|'", 1))
        self.generate(extra=options)
        self.assertGreaterEqual(self.count("arena.authoritative_adoptions"), 2)
        self.assertEqual(self.count("arena.root_key_serializations"), 1)
        self.assertEqual((self.root / "p0.cap").read_text(), "edited m0 ")
        self.assertEqual((self.root / "p2.cap").read_text(), "initial m2 ")
        self.generate("off")
        self.assertEqual((self.root / "p0.cap").read_text(), "edited m0 ")

    def test_arena_changed_scope_and_parent_preserve_inheritance(self):
        text = self.fixture(2).replace("'$(VALUE) $+ $|'",
                                       "'$(VALUE) $(LATER) $+ $|'")
        options = ("--internal-capsule-engine=arena",)
        self.write(text)
        for _ in range(3):
            self.generate(extra=options)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        self.write(text + "all: late\nlate: m0 p0.cap\n"
                          "late: LATER = inherited\np1.cap: VALUE = shadow\n")
        self.generate(extra=options)
        expected = ((self.root / "p0.cap").read_text(),
                    (self.root / "p1.cap").read_text())
        self.assertIn("inherited", expected[0])
        self.assertIn("shadow", expected[1])
        self.generate("off")
        self.assertEqual(((self.root / "p0.cap").read_text(),
                          (self.root / "p1.cap").read_text()), expected)

    def test_arena_unrelated_global_edit_keeps_checked_records(self):
        text = self.fixture(3) + "UNUSED = before\n"
        options = ("--internal-capsule-engine=arena",)
        self.write(text)
        for _ in range(3):
            self.generate(extra=options)
        self.assertEqual(self.count("arena.authoritative_adoptions"), 3)
        self.write(text.replace("UNUSED = before", "UNUSED = after"))
        self.generate(extra=options)
        self.assertEqual(self.count("arena.authoritative_adoptions"), 3)
        self.assertEqual(self.count("arena.root_key_serializations"), 0)
        self.write(text.replace("VALUE = initial", "VALUE = changed"))
        self.generate(extra=options)
        self.assertGreater(self.count("safety.retained_projection_misses"), 0)
        self.assertEqual(self.count("arena.authoritative_adoptions"), 0)
        self.assertEqual((self.root / "p2.cap").read_text(), "changed m2 ")
        self.generate("off")
        self.assertEqual((self.root / "p2.cap").read_text(), "changed m2 ")

    def test_arena_retained_safety_tracks_global_origin(self):
        text = self.fixture(3).replace("'$(VALUE) $+ $|'",
                                       "'$(origin VALUE):$(VALUE)'", 1)
        options = ("--internal-capsule-engine=arena",)
        self.write(text)
        for _ in range(3):
            self.generate(extra=options)
        self.assertEqual((self.root / "p0.cap").read_text(), "file:initial")
        self.write(text.replace("VALUE = initial", "override VALUE = initial"))
        self.generate(extra=options)
        self.assertGreater(self.count("safety.loaded_generations"), 0)
        self.assertGreater(self.count("safety.retained_projection_misses"), 0)
        self.assertEqual((self.root / "p0.cap").read_text(), "override:initial")
        self.generate("off")
        self.assertEqual((self.root / "p0.cap").read_text(), "override:initial")

    def test_arena_retained_records_obey_live_enumeration_guard(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        for _ in range(3):
            self.generate(extra=options)
        self.assertGreater(self.count("arena.authoritative_adoptions"), 0)
        for observer in (".VARIABLES", ".KATI_SYMBOLS"):
            for order in ("p0.cap p1.cap p2.cap observe",
                          "observe p2.cap p1.cap p0.cap"):
                self.write(text.replace("all: p0.cap p1.cap p2.cap",
                                        "all: " + order) +
                           ".PHONY: FORCE\nobserve: FORCE\n" +
                           f"\t@printf '%s' '$({observer})' > observe\n")
                self.generate(extra=options)
                self.assertGreater(self.count("safety.loaded_generations"), 0)
                self.assertEqual(self.count("consumer_entries"), 0)
                expected = (self.root / "observe").read_bytes()
                self.generate("off")
                self.assertEqual((self.root / "observe").read_bytes(), expected)
                self.write(text)
                for _ in range(3):
                    self.generate(extra=options)

    def test_arena_retained_records_preserve_zero_input_export_effect(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        for _ in range(3):
            self.generate(extra=options)
        self.write(text + "all: effect-target\n"
                   "effect-target: export BAD = $(file >>effects,executed)\n"
                   "effect-target:\n\t@:\n")
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 0)
        self.assertEqual((self.root / "effects").read_text(), "executed\n")
        (self.root / "effects").unlink()
        self.generate("off")
        self.assertEqual((self.root / "effects").read_text(), "executed\n")

    def test_arena_retained_records_keep_shell_status_and_eval_effects(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        for _ in range(3):
            self.generate(extra=options)
        changed = ("EVAL_STATUS := $(shell exit 3)\n" + text.replace(
            "'$(VALUE) $+ $|'", "'$(.SHELLSTATUS)'", 1) +
            ".PHONY: effect-target\nall: effect-target\neffect-target: s0\n"
            "\t@$(eval ITEMS := $(file >>effects,ran)second)"
            "printf '%s' '$(ITEMS)' > effect-target\n")
        self.write(changed)
        self.generate(extra=options)
        expected = ((self.root / "p0.cap").read_text(),
                    (self.root / "effect-target").read_text())
        self.assertEqual(expected, ("3", "second"))
        self.assertEqual((self.root / "effects").read_text(), "ran\n")
        (self.root / "effects").unlink()
        self.generate("off")
        self.assertEqual(((self.root / "p0.cap").read_text(),
                          (self.root / "effect-target").read_text()), expected)
        self.assertEqual((self.root / "effects").read_text(), "ran\n")

    def test_arena_recipe_target_update_keeps_effects_once(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        for _ in range(3):
            self.generate(extra=options)
        text += (".PHONY: update-target changed-target\n"
                 "all: update-target changed-target\nupdate-target:\n"
                 "\t@$(eval changed-target: MARK := $(file >>effects,ran)target)"
                 "printf updated > update-target\n"
                 "changed-target:\n\t@printf '%s' '$(MARK)' > changed-target\n")
        self.write(text)
        self.generate(extra=options)
        self.assertEqual((self.root / "effects").read_text(), "ran\n")
        expected = (self.root / "changed-target").read_text()
        self.assertEqual(expected, "target")
        (self.root / "effects").unlink()
        self.generate("off")
        self.assertEqual((self.root / "effects").read_text(), "ran\n")
        self.assertEqual((self.root / "changed-target").read_text(), expected)

    def test_change_sequence_and_twenty_delta_publications(self):
        text = self.fixture()
        self.seed()
        unchanged = (self.root / "p11.cap").stat().st_mtime_ns
        for i in range(20):
            changed = text.replace("'$(VALUE) $+ $|'", f"'edit{i} $+ $|'", 1)
            self.write(changed)
            self.generate()
            self.assertGreaterEqual(self.count("accepted_packets"), 10)
            self.assertEqual((self.root / "p0.cap").read_text(), f"edit{i} m0 ")
            self.assertEqual((self.root / "p11.cap").stat().st_mtime_ns, unchanged)
        (self.root / "extra").write_text("extra")
        self.write(changed.replace("p0.cap: m0", "p0.cap: extra m0 extra | s0"))
        self.generate()
        self.assertEqual((self.root / "p0.cap").read_text(), "edit19 extra m0 extra s0")
        self.write(text + "all: new\nnew: s0\n\tcp $< $@\n")
        self.generate()
        self.assertTrue((self.root / "new").exists())
        self.write(text.replace("VALUE = initial", "VALUE = changed"))
        self.generate()
        self.assertEqual((self.root / "p11.cap").read_text(), "changed m11 ")
        self.write(text)
        self.generate()
        self.assertEqual((self.root / "p11.cap").read_text(), "initial m11 ")

    def test_later_parent_inheritance_and_virtual_action_boundary(self):
        text = self.fixture(2)
        text += "all: late\nlate: m0 p0.cap\nlate: LATER = late-value\n"
        text = text.replace("'$(VALUE) $+ $|'", "'$(VALUE) $(LATER) $+ $|'")
        self.write(text)
        self.generate(); self.generate(); self.generate()
        expected = (self.root / "p0.cap").read_text()
        self.generate("off")
        self.assertEqual((self.root / "p0.cap").read_text(), expected)
        self.assertIn("late-value", expected)

    def test_new_late_parent_deoptimizes_existing_borrowed_scopes(self):
        text = self.fixture(2).replace("'$(VALUE) $+ $|'", "'$(ROOT) $(LATER) $+ $|'")
        text += "p0.cap: ROOT = first\n"
        self.write(text); self.seed()
        self.write(text + "all: late\nlate: m0 p0.cap\nlate: LATER = inherited\n")
        self.generate()
        self.assertGreater(self.count("deoptimizations"), 0)
        expected = (self.root / "p0.cap").read_text()
        self.assertEqual(expected, "first inherited m0 ")
        self.generate("off")
        self.assertEqual((self.root / "p0.cap").read_text(), expected)

    def deferred_fixture(self):
        (self.root / "a.c").write_text("one")
        (self.root / "b.c").write_text("two")
        self.write("ACTION = cat $< > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o b.o\n%.o: %.c\n\t@$(call COMPILE,ACTION)\n")
        self.seed()

    def test_mutable_read_proof_loss_deoptimizes_at_consumer(self):
        self.deferred_fixture()
        proofs = list(self.root.glob(".kati_runtime-reads-*"))
        self.assertTrue(proofs)
        proofs[0].unlink()
        self.generate()
        self.assertGreater(self.count("deoptimizations"), 0)
        self.assertGreater(self.counters.get("recipe.runtime_construction_calls", 0), 0)
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.assertEqual((self.root / "b.o").read_text(), "two")

    def test_changed_success_receipt_cannot_authorize_cached_program(self):
        self.deferred_fixture()
        receipts = list(self.root.rglob("*.success"))
        self.assertTrue(receipts)
        receipts[0].write_bytes(b"not a successful owner")
        self.generate(execute=False)
        self.assertGreater(self.count("deoptimizations"), 0)
        self.assertGreater(self.count("receipt.external_reads"), 0)
        result = self.run_command(["ninja", "-j4"], check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid successful workspace recipe state", result.stdout)
        self.generate("off", execute=False)
        baseline = self.run_command(["ninja", "-j4"], check=False)
        self.assertEqual(baseline.returncode, result.returncode)
        self.assertIn("invalid successful workspace recipe state", baseline.stdout)
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.assertEqual((self.root / "b.o").read_text(), "two")

    def test_receipt_path_replacement_refuses_deferred_reuse(self):
        self.deferred_fixture()
        receipts = list(self.root.rglob("*.success"))
        self.assertTrue(receipts)
        receipt = receipts[0]
        original = receipt.read_bytes()
        replacement = self.root / "same-receipt"
        replacement.write_bytes(original)
        receipt.unlink()
        receipt.symlink_to(replacement)
        self.assertEqual(receipt.read_bytes(), original)
        self.generate(execute=False)
        self.assertGreater(self.count("receipt.external_reads"), 0)
        self.assertGreater(self.count("deoptimizations"), 0)
        receipt.unlink()
        receipt.write_bytes(original)
        self.run_command(["ninja", "-j1"])
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.assertEqual((self.root / "b.o").read_text(), "two")

    def test_mutable_proofs_are_checked_once_per_consumer(self):
        self.deferred_fixture()
        self.generate()
        self.assertEqual(self.count("consumer_entries"), 2)
        self.assertEqual(self.counters.get("recipe_preparation.proof_file_opens", 0), 2)
        self.assertGreater(self.count("read_family_hits"), 0)
        self.assertGreater(self.count("unique_fact_validations"), 0)
        prefix = ("capsule.fact_checks.packet.", "capsule.fact_checks.legacy.")
        attempts = sum(value for name, value in self.counters.items()
                       if name.startswith(prefix) and name.endswith(".attempted"))
        completed = sum(value for name, value in self.counters.items()
                        if name.startswith(prefix) and name.endswith(".completed"))
        self.assertEqual(attempts, self.count("unique_fact_validations"))
        self.assertGreater(completed, 0)
        print(json.dumps({"legacy_consumer_fact_checks": {
            name: value for name, value in self.counters.items()
            if name.startswith(prefix)
        }}, sort_keys=True))

    def test_canonical_cold_plan_and_changed_context(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("one")
        (self.root / "b.c").write_text("two")
        text = "ACTION = cat $< > $@\nCOMPILE = $($(1))\nUNUSED = old\n.PHONY: all\nall: a.o b.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\nb.o: b.c\n\t@$(call COMPILE,ACTION)\n"
        self.write(text)
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("captured_packets"), 0)
        self.assertFalse(list(self.root.glob(".kati_runtime-reads-*")))
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 2)
        self.assertEqual(self.counters.get("recipe_preparation.proof_file_opens", 0), 0)
        before = (self.root / "b.o").stat().st_mtime_ns
        self.write(text + "a.o: extra\n")
        (self.root / "extra").write_text("new")
        self.generate(extra=options)
        self.assertGreater(self.count("equal_recomputed_results"), 0)
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.assertEqual((self.root / "b.o").stat().st_mtime_ns, before)
        self.write(text.replace("UNUSED = old", "UNUSED = new"))
        self.generate(extra=options)
        self.assertGreater(self.count("consumer_entries"), 0)
        self.assertEqual((self.root / "b.o").read_text(), "two")
        self.assertEqual((self.root / "b.o").stat().st_mtime_ns, before)
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 2)
        # Switching identity strategies must not consume a canonical plan as a
        # prior-success trace plan, even in the same output directory.
        self.generate(extra=("--internal-capsule-recipe-identity=observed",))
        self.assertEqual(self.count("consumer_entries"), 0)

    def test_projected_context_depfiles_selectors_undefined_and_exports(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("source")
        text = "SELECT = VALUE\nVALUE = one\nACTION = printf '%s' '$($(SELECT)):$(MISSING)' > $@\nCOMPILE = $($(1))\n-include generated.d\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n"
        self.write(text)
        self.generate(extra=options)
        before = (self.root / "a.o").stat().st_mtime_ns
        (self.root / "generated.d").write_text("# depfile appeared\n")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").stat().st_mtime_ns, before)
        self.generate(extra=options)
        self.assertGreater(self.count("consumer_entries"), 0)
        self.write(text + "MISSING = now-defined\n")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "one:now-defined")
        self.write(text + "SELECT = OTHER\nOTHER = two\n")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "two:")
        self.write(text.replace("$($(SELECT)):$(MISSING)", "$(MAKEFILE_LIST)"))
        self.generate(extra=options)
        self.assertIn("generated.d", (self.root / "a.o").read_text())
        (self.root / "generated.d").unlink()
        self.generate(extra=options)
        self.assertNotIn("generated.d", (self.root / "a.o").read_text())
        self.write(text.replace("'$($(SELECT)):$(MISSING)'", '"$$MAKEFILE_LIST"') + "export MAKEFILE_LIST\n")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text().strip(), "Makefile")
        (self.root / "generated.d").write_text("# depfile appeared again\n")
        self.generate(extra=options)
        self.assertIn("generated.d", (self.root / "a.o").read_text())

    def test_projected_definition_location_is_not_recipe_identity(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("source")
        text = "VALUE = same\nACTION = printf '%s' '$(VALUE)' > $@\nCOMPILE = $($(1))\n-include generated.d\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n"
        self.write(text)
        self.generate(extra=options)
        before = (self.root / "a.o").stat().st_mtime_ns
        # A depfile/restart can relocate an otherwise identical effective
        # definition. Full graph binding validation must still see that edit;
        # its diagnostic location must not force execution of the same recipe.
        self.write(text.replace("VALUE = same\n", "\n"))
        (self.root / "generated.d").write_text("VALUE = same\n")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").stat().st_mtime_ns, before)
        (self.root / "generated.d").write_text("VALUE = changed\n")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "changed")
        self.assertGreater((self.root / "a.o").stat().st_mtime_ns, before)

    def test_family_shared_leaf_spans_keep_duplicates_and_changed_header(self):
        for name in ("one", "two", "shared"):
            (self.root / name).write_text(name)
        text = ".PHONY: all\nall: a.cap b.cap\na.cap: am shared shared\n\t@cat $+ > $@\nam: one\n\t@cp $< $@\nb.cap: bm shared shared\n\t@cat $+ > $@\nbm: two\n\t@cp $< $@\n"
        self.write(text)
        self.seed()
        self.assertGreater(self.count("family_edge_vectors_avoided"), 0)
        self.assertGreater(self.count("family_boundary_slots_avoided"), 0)
        self.assertGreater(self.count("batch_root_decisions"), 0)
        self.assertGreater(self.count("batch_boundary_validations"), 0)
        self.assertEqual((self.root / "a.cap").read_text(), "onesharedshared")
        self.assertEqual((self.root / "b.cap").read_text(), "twosharedshared")
        (self.root / "shared").write_text("changed")
        self.generate()
        self.assertEqual((self.root / "a.cap").read_text(), "onechangedchanged")
        self.assertEqual((self.root / "b.cap").read_text(), "twochangedchanged")
        self.generate("off")
        self.assertEqual((self.root / "a.cap").read_text(), "onechangedchanged")

    def test_family_leaf_spans_with_live_action_overlay(self):
        for name in ("one", "two", "shared", "gate-source"):
            (self.root / name).write_text(name)
        self.write(".PHONY: all\nall: a.cap b.cap\na.cap: am shared gate\n\t@cat $+ > $@\nam: one\n\t@cp $< $@\nb.cap: bm shared gate\n\t@cat $+ > $@\nbm: two\n\t@cp $< $@\ngate: gate-source\n\t@cp $< $@\n")
        self.seed()
        self.assertGreater(self.count("family_edge_occurrences_avoided"), 0)
        self.assertGreater(self.count("family_boundary_queries_avoided"), 0)
        (self.root / "gate-source").write_text("changed-gate")
        self.generate()
        self.assertEqual((self.root / "a.cap").read_text(), "onesharedchanged-gate")
        self.assertEqual((self.root / "b.cap").read_text(), "twosharedchanged-gate")
        self.generate("off")
        self.assertEqual((self.root / "a.cap").read_text(), "onesharedchanged-gate")

    def test_arena_strip_only_target_binding_keeps_equal_recipe_identity(self):
        options = ("--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full")
        for name in ("a.c", "b.c"):
            (self.root / name).write_text(name)
        text = ("READ = global\nFLAGS =\n"
                "ACTION = printf '%s' '$(FLAGS)' > $@; printf '%s\\n' $@ >> actions\n"
                "COMPILE = $($(1))\n.PHONY: all\nall: a.o b.o\n"
                "a.o: READ = scoped\na.o: FLAGS += -DREAD=$(strip $(READ))\n"
                "a.o: a.c\n\t@$(call COMPILE,ACTION)\n"
                "b.o: b.c\n\t@$(call COMPILE,ACTION)\n")
        self.write(text)
        for _ in range(3):
            self.generate(extra=options)
        before_a = (self.root / "a.o").stat().st_mtime_ns
        before_b = (self.root / "b.o").stat().st_mtime_ns
        before_actions = (self.root / "actions").read_text()
        self.assertEqual((self.root / "a.o").read_text().strip(), "-DREAD=scoped")
        self.write(text.replace("READ = scoped", "READ =   scoped   "))
        self.generate(extra=options)
        self.assertGreater(self.counters.get("recipe.stripped_literal_identity", 0), 0)
        self.assertEqual((self.root / "a.o").stat().st_mtime_ns, before_a)
        self.assertEqual((self.root / "b.o").stat().st_mtime_ns, before_b)
        self.assertEqual((self.root / "actions").read_text(), before_actions)
        self.write(text.replace("READ = scoped", "READ = changed"))
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text().strip(), "-DREAD=changed")
        self.assertGreater((self.root / "a.o").stat().st_mtime_ns, before_a)
        self.assertEqual((self.root / "b.o").stat().st_mtime_ns, before_b)
        self.assertEqual((self.root / "actions").read_text(), before_actions + "a.o\n")

    def test_arena_strip_projection_refuses_raw_origin_and_export(self):
        for mode, reads in {
            "raw": "'$(FLAGS)' '$(value READ)'",
            "raw-first": "'$(value READ)' '$(FLAGS)'",
            "origin": "'$(FLAGS)' '$(origin READ)'",
            "flavor": "'$(FLAGS)' '$(flavor READ)'",
            "export": "'$(FLAGS)' ''",
        }.items():
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(prefix="omktr-strip-negative-") as name:
                root = Path(name)
                (root / "a.c").write_text("source")
                export = "export " if mode == "export" else ""
                def fixture(value):
                    return (".SUFFIXES:\nREAD = global\n"
                            f"a.o: {export}READ = {value}\n"
                            "a.o: FLAGS += -DREAD=$(strip $(READ))\n"
                            f"ACTION = printf '%s|%s' {reads} > $@; echo run >> actions\n"
                            "COMPILE = $($(1))\na.o: a.c\n\t@$(call COMPILE,ACTION)\n")
                args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                        "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full", "a.o"]
                (root / "Makefile").write_text(fixture("scoped"))
                for _ in range(2):
                    subprocess.run(args, cwd=root, check=True, capture_output=True, timeout=120)
                    run = subprocess.run(["ninja", "-j1", "a.o"], cwd=root,
                                         capture_output=True, text=True, timeout=120)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                before = (root / "actions").read_text()
                (root / "Makefile").write_text(fixture("scoped   "))
                subprocess.run(args, cwd=root, check=True, capture_output=True, timeout=120)
                run = subprocess.run(["ninja", "-j1", "a.o"], cwd=root,
                                     capture_output=True, text=True, timeout=120)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertEqual((root / "actions").read_text(), before + "run\n")

    def test_arena_strip_projection_keeps_nested_concatenation_exact(self):
        options = ("--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full")
        (self.root / "a.c").write_text("source")
        text = (".SUFFIXES:\nINNER = global\n"
                "a.o: INNER = first\na.o: READ = $(INNER)x\n"
                "ACTION = printf '%s' '$(strip $(READ))' > $@\n"
                "COMPILE = $($(1))\n.PHONY: all\nall: a.o\n"
                "a.o: a.c\n\t@$(call COMPILE,ACTION)\n")
        self.write(text)
        for _ in range(2):
            self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "firstx")
        self.write(text.replace("INNER = first", "INNER = first "))
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "first x")

    def test_canonical_binding_memo_rechecks_shadowed_and_undefined_bindings(self):
        options = ("--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full")
        outputs = ("left.o", "global.o", "right.o", "other.o")
        (self.root / "source").write_text("source")
        text = (".SUFFIXES:\nSHADOW = global\nSTABLE := shared\n"
                "ACTION = printf '%s' '$(SHADOW)|$(STABLE)|$(MISSING)' > $@\n"
                "COMPILE = $($(1))\n.PHONY: all\n"
                "all: left.o global.o right.o other.o\n"
                "left.o: SHADOW := left\n"
                "right.o: SHADOW = $(INNER)\nright.o: INNER = right\n\n"
                "left.o global.o right.o other.o: source\n"
                "\t@$(call COMPILE,ACTION)\n")
        self.write(text)
        self.generate(extra=options)
        self.assertGreater(self.count("safety.commandless_nodes"), 0)
        self.assertGreater(self.count("preparation.binding_memo_hits"), 0)
        self.assertGreater(self.count("preparation.binding_descriptor_bytes"), 0)
        expected = dict(zip(outputs, ("left|shared|", "global|shared|",
                                      "right|shared|", "global|shared|")))
        before = {}
        for output, result in expected.items():
            self.assertEqual((self.root / output).read_text(), result)
            before[output] = (self.root / output).stat().st_mtime_ns

        self.write(text.replace("right.o: INNER = right\n\n",
                                "right.o: INNER = changed\n"
                                "right.o: MISSING := defined\n"))
        self.generate(extra=options)
        expected["right.o"] = "changed|shared|defined"
        for output, result in expected.items():
            self.assertEqual((self.root / output).read_text(), result)
            after = (self.root / output).stat().st_mtime_ns
            if output == "right.o":
                self.assertGreater(after, before[output])
            else:
                self.assertEqual(after, before[output])

    def test_projected_target_shadow_and_corrupt_definition_publication(self):
        options = ("--internal-capsule-recipe-identity=full",)
        for name in ("a.c", "b.c"):
            (self.root / name).write_text(name)
        text = "VALUE = global-old\nACTION = printf '%s' '$(VALUE)' > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o b.o\na.o: VALUE = first\nb.o: VALUE = second\na.o: a.c\n\t@$(call COMPILE,ACTION)\nb.o: b.c\n\t@$(call COMPILE,ACTION)\n"
        self.write(text)
        for _ in range(3):
            self.generate(extra=options)
        before = (self.root / "b.o").stat().st_mtime_ns
        self.write(text.replace("VALUE = global-old", "VALUE = global-new"))
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 2)
        self.assertEqual((self.root / "b.o").stat().st_mtime_ns, before)
        objects = list(self.root.glob(".kati-runtime-definitions-*"))
        self.assertTrue(objects)
        for path in objects:
            path.chmod(0o600)
            path.write_bytes(b"corrupt projection family")
        self.generate(extra=options)
        self.assertGreater(self.count("deoptimizations"), 0)
        self.assertEqual((self.root / "a.o").read_text(), "first")
        self.assertEqual((self.root / "b.o").read_text(), "second")

    def test_canonical_automatic_lists_change_with_old_prerequisites(self):
        options = ("--internal-capsule-recipe-identity=full",)
        for name in ("a.c", "b.c", "gate", "other"):
            (self.root / name).write_text(name)
            os.utime(self.root / name, (1, 1))
        text = "ACTION = printf '%s' '$<:$+|$|' > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c b.c a.c | gate\n\t@$(call COMPILE,ACTION)\n"
        self.write(text)
        self.generate(extra=options)
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "a.c:a.c b.c a.c|gate")
        self.write(text.replace("a.c b.c a.c | gate", "b.c a.c b.c | other gate"))
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "b.c:b.c a.c b.c|other gate")
        self.generate(extra=options)
        self.assertGreater(self.count("consumer_entries"), 0)

    def test_canonical_unknown_automatic_selector_refuses_before_effect(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("source")
        self.write("a.c = $(file >>effects,run)printf '%s' correct > $@\nACTION = $($<)\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n")
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("captured_packets"), 0)
        self.assertFalse((self.root / "effects").exists())
        self.run_command(["ninja", "-j4"])
        self.assertEqual((self.root / "a.o").read_text(), "correct")
        self.assertEqual((self.root / "effects").read_text(), "run\n")
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 0)

    def test_canonical_unobserved_old_input_preserves_command_identity(self):
        options = ("--internal-capsule-recipe-identity=full",)
        for name in ("a.c", "unused"):
            (self.root / name).write_text(name)
            os.utime(self.root / name, (1, 1))
        text = "ACTION = cat $< > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n"
        self.write(text)
        self.generate(extra=options)
        self.generate(extra=options)
        before = (self.root / "a.o").stat().st_mtime_ns
        self.write(text.replace("a.o: a.c", "a.o: a.c unused"))
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").stat().st_mtime_ns, before)
        self.assertEqual((self.root / "a.o").read_text(), "a.c")

    def test_canonical_checks_implicit_command_line_exports(self):
        options = ("--internal-capsule-recipe-identity=full",
                   "EXPORTED=$(shell cat config)")
        (self.root / "a.c").write_text("source")
        (self.root / "config").write_text("one")
        self.write("ACTION = printf '%s' \"$$EXPORTED\" > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n")
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("captured_packets"), 0)
        self.run_command(["ninja", "-j4"])
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.generate(extra=options)
        (self.root / "config").write_text("two")
        # Export effects belong to required execution. A changed declared
        # prerequisite supplies that demand, as on the ordinary control path.
        (self.root / "a.c").write_text("required producer rebuild")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "two")

    def test_canonical_structural_condition_keeps_runtime_effects_lazy(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("source")
        text = "CHECK = $(if $(filter FORCE, $^),,$(warning missing FORCE))\nACTION = $(CHECK)cat $< > $@\nCOMPILE = $($(1))\n.PHONY: all FORCE\nall: a.o\na.o: a.c FORCE\n\t@$(call COMPILE,ACTION)\n"
        self.write(text)
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("captured_packets"), 1)
        self.run_command(["ninja", "-j4"])
        self.generate(extra=options)
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 1)
        self.assertEqual(self.counters.get("recipe_preparation.proof_file_opens", 0), 0)
        self.assertEqual((self.root / "a.o").read_text(), "source")
        # Removing the phony input revokes the structural proof. The required
        # warning remains deferred to execution rather than run during lookup.
        self.write(text.replace("a.o: a.c FORCE", "a.o: a.c"))
        result = self.generate(extra=options, execute=False)
        self.assertNotIn("missing FORCE", result.stdout)
        self.assertEqual(self.count("consumer_entries"), 0)
        result = self.run_command(["ninja", "-j4"])
        self.assertIn("missing FORCE", result.stdout)

    def test_canonical_phony_condition_respects_foreach_shadowing(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("source")
        self.write("CHECK = $(foreach ^,not-FORCE,$(if $(filter FORCE, $^),,$(warning local branch)))\nACTION = $(CHECK)cat $< > $@\nCOMPILE = $($(1))\n.PHONY: all FORCE\nall: a.o\na.o: a.c FORCE\n\t@$(call COMPILE,ACTION)\n")
        result = self.generate(extra=options, execute=False)
        self.assertEqual(self.count("captured_packets"), 0)
        self.assertNotIn("local branch", result.stdout)
        result = self.run_command(["ninja", "-j4"])
        self.assertIn("local branch", result.stdout)
        self.assertEqual((self.root / "a.o").read_text(), "source")

    def test_canonical_freshness_condition_never_specializes_current_mtime(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("source")
        self.write("ACTION = $(if $?,cat $< > $@,$(warning runtime branch)cat $< > $@)\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n")
        result = self.generate(extra=options, execute=False)
        self.assertEqual(self.count("captured_packets"), 0)
        self.assertNotIn("runtime branch", result.stdout)
        self.run_command(["ninja", "-j4"])
        self.assertEqual((self.root / "a.o").read_text(), "source")

    def test_runtime_transport_cannot_choose_a_proof_time_selector(self):
        (self.root / "a.c").write_text("source")
        self.write("ACTION = $($(MAKEFLAGS))printf correct > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n")
        result = self.generate(extra=("--internal-capsule-recipe-identity=full",), execute=False)
        self.assertEqual(self.count("captured_packets"), 0)
        self.assertNotIn("correct", result.stdout)
        self.run_command(["ninja", "-j4"])
        self.assertEqual((self.root / "a.o").read_text(), "correct")

    def test_canonical_plan_does_not_replace_execution_success_authority(self):
        self.deferred_fixture()
        options = ("--internal-capsule-recipe-identity=full",)
        self.generate(extra=options)
        self.generate(extra=options)
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 2)
        receipts = list(self.root.rglob("*.success"))
        self.assertTrue(receipts)
        for receipt in receipts:
            receipt.write_bytes(b"invalid successful execution")
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("consumer_entries"), 2)
        (self.root / "a.c").write_text("changed after frontend validation")
        result = self.run_command(["ninja", "-j4"], check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid successful workspace recipe state", result.stdout)
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.assertEqual((self.root / "b.o").read_text(), "two")

    def test_canonical_identity_refuses_effectful_expansion(self):
        options = ("--internal-capsule-recipe-identity=full",)
        (self.root / "a.c").write_text("one")
        self.write("ACTION = printf '%s' '$(shell cat a.c)' > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call COMPILE,ACTION)\n")
        self.generate(extra=options)
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 0)
        self.assertTrue(list(self.root.glob(".kati_runtime-reads-*")))
        (self.root / "a.c").write_text("two")
        self.generate(extra=options)
        self.assertEqual((self.root / "a.o").read_text(), "two")

    def test_resident_fresh_sessions_graph_changes_environment_and_receipts(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        text = self.fixture(5)
        self.seed()
        def request(worker, environment=None):
            self.sequence += 1
            stats = self.root / f"resident-{self.sequence}.jsonl"
            result = worker.request(["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                                     "--stats-json=" + str(stats), "all"],
                                    env=environment)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            counters = json.loads(stats.read_text())["counters"]
            self.run_command(["ninja", "-j4"])
            return counters
        with CapsuleWorker(BINARY, self.root) as worker:
            first = request(worker)
            self.assertEqual(first.get("capsule.consumer_entries"), 5)
            self.assertEqual(first.get("capsule.store.resident_records"), 5)
            self.write(text.replace("'$(VALUE) $+ $|'", "'edited $+ $|'", 1))
            changed = request(worker)
            self.assertGreaterEqual(changed.get("capsule.consumer_entries", 0), 4)
            self.assertEqual((self.root / "p0.cap").read_text(), "edited m0 ")
            env = os.environ.copy()
            env["IDEA01_FRESH_ENV"] = "changed"
            fresh = request(worker, env)
            self.assertEqual(fresh.get("capsule.consumer_entries", 0), 0)
            self.write(text)
            again = request(worker)
            self.assertEqual(again.get("capsule.consumer_entries"), 5)
            self.assertEqual((self.root / "p0.cap").read_text(), "initial m0 ")

    def test_shared_vpath_boundary_families_keep_scopes_and_aliases(self):
        (self.root / "src").mkdir()
        (self.root / "src" / "shared.h").write_text("header")
        text = "VPATH = src\n" + self.fixture(12)
        for i in range(12):
            text = text.replace(f"p{i}.cap: m{i}\n",
                                f"p{i}.cap: m{i} shared.h shared.h | shared.h\n")
        text += "p3.cap: LATER = distinct\n"
        self.write(text); self.seed(); self.generate()
        self.assertGreater(self.count("boundary_family_hits") +
                           self.count("family_boundary_queries_avoided"), 0)
        expected = {p.name: p.read_text() for p in self.root.glob("*.cap")}
        self.generate("off")
        self.assertEqual(expected, {p.name: p.read_text() for p in self.root.glob("*.cap")})
        (self.root / "shared.h").symlink_to("src/shared.h")
        self.generate(); self.generate(); self.generate()
        expected = {p.name: p.read_text() for p in self.root.glob("*.cap")}
        self.generate("off")
        self.assertEqual(expected, {p.name: p.read_text() for p in self.root.glob("*.cap")})

    def test_family_literal_noop_vpath_source_aliases(self):
        (self.root / "src").mkdir()
        (self.root / "src/shared.h").write_text("header")
        text = "VPATH = src\n" + self.fixture(8)
        for i in range(8):
            text = text.replace(f"p{i}.cap: m{i}\n",
                                f"p{i}.cap: m{i} shared.h shared.h\n")
        text += "shared.h:\n\t@:\n"
        self.write(text)
        self.seed()
        self.assertGreater(self.count("family_edge_occurrences_avoided"), 0)
        self.assertGreater(self.count("family_boundary_queries_avoided"), 0)
        expected = {p.name: p.read_text() for p in self.root.glob("*.cap")}
        self.generate("off")
        self.assertEqual(expected, {p.name: p.read_text() for p in self.root.glob("*.cap")})
        (self.root / "shared.h").write_text("local provider now wins")
        self.generate()
        expected = {p.name: p.read_text() for p in self.root.glob("*.cap")}
        self.generate("off")
        self.assertEqual(expected, {p.name: p.read_text() for p in self.root.glob("*.cap")})

    def test_zero_input_target_export_effect_refuses_before_preparation(self):
        self.write(self.fixture(3) + "all: effect-target\neffect-target: export BAD = $(file >>effects,executed)\neffect-target:\n\t@:\n")
        self.generate("off")
        baseline = (self.root / "effects").read_text()
        self.assertEqual(baseline, "executed\n")
        (self.root / "effects").unlink()
        self.generate(extra=("--internal-capsule-recipe-identity=full",))
        self.assertEqual(self.count("consumer_entries"), 0)
        self.assertEqual((self.root / "effects").read_text(), baseline)

    def test_resident_refresh_evolving_roots_and_failed_replacement(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        text = self.fixture(4)
        self.seed()
        stats = self.root / "refresh-stats.jsonl"
        args = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                "--stats-json=" + str(stats), "all"]
        with CapsuleWorker(BINARY, self.root) as worker:
            for i in (0, 1, 2, 0):
                lines = text.splitlines(keepends=True)
                marker = f"revision-{i}-{self.sequence}"
                lines[lines.index(f"p{i}.cap: m{i}\n") + 1] = (
                    f"\t@printf '%s' '{marker} $+' > $@\n")
                text = "".join(lines)
                self.write(text)
                result = worker.request(args)
                self.assertEqual(result["returncode"], 0, result["stderr"])
                self.run_command(["ninja", "-j4"])
                self.assertEqual((self.root / f"p{i}.cap").read_text(),
                                 f"{marker} m{i}")
                refresh = worker.refresh(args)
                self.assertGreater(refresh["wall_seconds"], 0)
                self.assertGreater(refresh["startup_seconds"], 0)
                result = worker.request(args)
                self.assertEqual(result["returncode"], 0, result["stderr"])
                counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
                self.assertEqual(counters.get("capsule.consumer_entries"), 4)
                self.run_command(["ninja", "-j4"])
                self.sequence += 1
            self.write("this is invalid Makefile syntax\n")
            with self.assertRaisesRegex(RuntimeError, "refresh generation failed"):
                worker.refresh(args)
            self.write(text)
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            self.assertEqual(json.loads(stats.read_text().splitlines()[-1])["counters"].get(
                "capsule.consumer_entries"), 4)

    def test_refresh_retains_seed_beyond_single_generation_capture_budget(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        text = self.fixture(600)
        self.seed()
        stats = self.root / "large-refresh.jsonl"
        # Job flags are part of seed compatibility. Change only the last root.
        args = [*self.ninja_args(), "--stats-json=" + str(stats), "all"]
        with CapsuleWorker(BINARY, self.root) as worker:
            self.write(text.replace("p599.cap: m599", "p599.cap: m599 marker"))
            (self.root / "marker").write_text("marker")
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
            self.assertEqual(counters.get("capsule.consumer_entries"), 599)
            self.run_command(["ninja", "-j" + os.environ.get("OMKTR_TEST_NINJA_JOBS", "4")])
            worker.refresh(args)
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
            self.assertEqual(counters.get("capsule.consumer_entries"), 600)
            self.assertEqual(counters.get("capsule.consumed_target.p599.cap"), 1)
            self.assertEqual((self.root / "p599.cap").read_text(),
                             "initial m599 marker ")

    def test_offset_snapshot_selective_roots_corruption_and_resident_refresh(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        options = ("--internal-capsule-recipe-identity=full", "--internal-capsule-snapshot=offset")
        text = self.fixture(12)
        for _ in range(3):
            self.generate(extra=options)
        self.assertGreater(self.count("consumer_entries"), 0)
        self.assertGreater(self.counters.get("capsule.offset.loaded_pages", 0), 0)
        lines = text.splitlines(keepends=True)
        lines[next(i for i, line in enumerate(lines) if line.startswith("all: "))] = "all: p3.cap\n"
        self.write("".join(lines))
        self.generate(extra=options)
        self.assertEqual(self.counters.get("capsule.offset.roots_expanded"), 1)
        self.write(text)
        for _ in range(3):
            self.generate(extra=options)
        with CapsuleWorker(BINARY, self.root) as worker:
            args = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", *options, "all"]
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            self.write(text.replace("VALUE = initial", "VALUE = changed"))
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            self.run_command(["ninja", "-j4"])
            worker.refresh(args)
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            self.assertEqual((self.root / "p11.cap").read_text(), "changed m11 ")
        pages = list(self.root.rglob(".kati_capsules.chunk-n-*-0"))
        self.assertTrue(pages)
        for page in pages:
            page.chmod(0o600)
            page.write_bytes(b"truncated native page")
        self.generate(extra=options)
        self.assertEqual(self.count("consumer_entries"), 0)
        self.assertEqual((self.root / "p11.cap").read_text(), "changed m11 ")

    def test_offset_refresh_smaller_existing_root_retains_warm_plan(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        options = ("--internal-capsule-recipe-identity=full", "--internal-capsule-snapshot=offset")
        text = self.fixture(1)
        (self.root / "extra").write_text("extra")
        self.write(text.replace("p0.cap: m0", "p0.cap: m0 extra"))
        for _ in range(3):
            self.generate(extra=options)
        stats = self.root / "smaller-root.jsonl"
        args = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", *options,
                "--stats-json=" + str(stats), "all"]
        with CapsuleWorker(BINARY, self.root) as worker:
            self.write(text)
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            self.run_command(["ninja", "-j4"])
            self.assertEqual((self.root / "p0.cap").read_text(), "initial m0 ")
            worker.refresh(args)
            result = worker.request(args)
            self.assertEqual(result["returncode"], 0, result["stderr"])
            counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
            self.assertEqual(counters.get("capsule.consumer_entries"), 1)

    def test_resident_observed_program_rechecks_mutable_proof(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        self.deferred_fixture()
        jobs = os.environ.get("OMKTR_TEST_NINJA_JOBS")
        serial = ["-j" + jobs] if jobs else []
        args = ["--emit-ninja=.", "--no-cache", *serial, "--internal-graph-capsules=reuse"]
        with CapsuleWorker(BINARY, self.root) as worker:
            warm_stats = self.root / "resident-proof-warm.jsonl"
            result = worker.request([*args, f"--stats-json={warm_stats}", "all"])
            self.assertEqual(result["returncode"], 0, result["stderr"])
            warm = json.loads(warm_stats.read_text())["counters"]
            self.assertGreater(warm.get("capsule.consumer_entries", 0), 0, warm)
            self.assertNotIn("capsule.ordinary_reconstructions", warm)
            self.assertEqual(warm.get("capsule.deoptimizations", 0), 0, warm)
            proofs = sorted(self.root.glob(".kati_runtime-reads-*"))
            self.assertEqual(len(proofs), 2, proofs)
            proof = proofs[0]
            self.assertTrue(proof.is_file() and not proof.is_symlink())
            self.assertGreater(proof.stat().st_size, 0)
            proof.unlink()
            stats = self.root / "resident-proof-loss.jsonl"
            result = worker.request([*args, f"--stats-json={stats}", "all"])
            self.assertEqual(result["returncode"], 0, result["stderr"])
            counters = json.loads(stats.read_text())["counters"]
            self.assertGreater(counters.get("capsule.deoptimizations", 0), 0,
                               counters)
            self.assertEqual(counters["capsule.ordinary_reconstructions"],
                             counters["capsule.deoptimizations"])
            print(json.dumps({"completed_reconstructions": {
                "warm_consumers": warm["capsule.consumer_entries"],
                "removed_proof": proof.name,
                **{key: counters[key] for key in ("capsule.deoptimizations",
                                                  "capsule.ordinary_reconstructions")}
            }}, sort_keys=True))
            self.run_command(["ninja", "-j" + (jobs or "4")])
            self.assertEqual((self.root / "a.o").read_text(), "one")
            self.assertEqual((self.root / "b.o").read_text(), "two")

    def test_resident_invocation_mismatch_refuses_before_reconstruction(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        self.deferred_fixture()
        self.assertGreater(self.count("consumer_entries"), 0)
        jobs = os.environ.get("OMKTR_TEST_NINJA_JOBS")
        different_jobs = [] if jobs else ["-j1"]
        stats = self.root / "resident-invocation-mismatch.jsonl"
        # Keep the worker's required Ninja mode first and change the seeded
        # invocation by omitting or spelling out the serial job count.
        with CapsuleWorker(BINARY, self.root) as worker:
            result = worker.request(["--emit-ninja=.", "--no-cache", *different_jobs,
                                     "--internal-graph-capsules=reuse",
                                     f"--stats-json={stats}", "all"])
            self.assertEqual(result["returncode"], 0, result["stderr"])
        counters = json.loads(stats.read_text())["counters"]
        self.assertEqual(counters.get("capsule.consumer_entries", 0), 0, counters)
        self.assertEqual(counters.get("capsule.deoptimizations", 0), 0, counters)
        self.assertNotIn("capsule.ordinary_reconstructions", counters)
        self.assertGreater(counters.get("dependency.authoritative_node_constructions", 0),
                           0, counters)
        print(json.dumps({"early_invocation_refusal": {
            key: counters.get(key, 0) for key in (
                "capsule.consumer_entries", "capsule.deoptimizations",
                "capsule.ordinary_reconstructions",
                "dependency.authoritative_node_constructions")
        }}, sort_keys=True))
        self.run_command(["ninja", "-j" + (jobs or "4")])
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.assertEqual((self.root / "b.o").read_text(), "two")

    def test_projected_source_queries_and_new_source_scope(self):
        text = self.fixture(5)
        self.seed(); self.generate()
        self.assertGreaterEqual(self.count("projected_source_queries"), 5)
        self.write(text + "s%: PRIVATE = source-only\n")
        self.generate()
        expected = {p.name: p.read_text() for p in self.root.glob("*.cap")}
        self.generate("off")
        self.assertEqual(expected, {p.name: p.read_text() for p in self.root.glob("*.cap")})
        self.write(text + ".LOW_RESOLUTION_TIME: s0\n")
        self.generate()
        expected = {p.name: p.read_text() for p in self.root.glob("*.cap")}
        self.generate("off")
        self.assertEqual(expected, {p.name: p.read_text() for p in self.root.glob("*.cap")})

    def test_resident_fresh_umask_and_descriptor_authority_refusal(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        prior = os.umask(0o022)
        try:
            text = self.fixture(3)
            self.seed()
            with CapsuleWorker(BINARY, self.root) as worker:
                self.write("$(shell : > permission-witness)\n" + text)
                args = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", "all"]
                result = worker.request(args)
                self.assertEqual(result["returncode"], 0, result["stderr"])
                witness = self.root / "permission-witness"
                self.assertEqual(witness.stat().st_mode & 0o777, 0o644)
                witness.unlink()
                os.umask(0o077)
                result = worker.request(args)
                self.assertEqual(result["returncode"], 0, result["stderr"])
                self.assertEqual(witness.stat().st_mode & 0o777, 0o600)
                witness.unlink()
                env = os.environ.copy()
                env["KATI_RUNTIME_CONTEXT_FD"] = "3"
                with self.assertRaises(RuntimeError):
                    worker.request(args, env=env)
                self.assertFalse(witness.exists())
        finally:
            os.umask(prior)

    def test_resident_workspace_replacement_refuses_before_effects(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from capsule_worker import CapsuleWorker
        outer = self.root
        self.root = outer / "workspace"
        self.root.mkdir()
        self.fixture(3); self.seed()
        with CapsuleWorker(BINARY, self.root) as worker:
            moved = outer / "old-workspace"
            self.root.rename(moved)
            self.root.mkdir()
            self.write("$(shell printf changed > forbidden-effect)\nall:\n\t@:\n")
            with self.assertRaises(RuntimeError):
                worker.request(["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", "all"])
            with self.assertRaisesRegex(RuntimeError, "workspace/executable changed"):
                worker.refresh(["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", "all"])
            self.assertFalse((self.root / "forbidden-effect").exists())
            self.assertFalse((moved / "forbidden-effect").exists())

    def test_full_identity_recursive_transport_reaches_cold_child(self):
        self.full_identity_recursive_transport()

    def test_offset_recursive_transport_reaches_cold_child(self):
        self.full_identity_recursive_transport(("--internal-capsule-snapshot=offset",))

    def full_identity_recursive_transport(self, extra=()):
        child = self.root / "sub"
        child.mkdir()
        (child / "a.c").write_text("input")
        (child / "Makefile").write_text("ACTION = cp $< $@\nINDIRECT = $($(1))\n.PHONY: all\nall: a.o\na.o: a.c\n\t@$(call INDIRECT,ACTION)\n")
        self.write(".PHONY: all\nall:\n\t@$(MAKE) --emit-ninja=. -C sub --stats-json=child.jsonl all\n")
        self.generate(extra=("--internal-capsule-recipe-identity=full", *extra))
        counters = json.loads((child / "child.jsonl").read_text())["counters"]
        self.assertGreater(counters.get("capsule.captured_packets", 0), 0)
        if extra:
            self.assertGreater(counters.get("capsule.offset.published_bytes", 0), 0)
        self.assertFalse(list(child.glob(".kati_runtime-reads-*")))
        self.run_command(["ninja", "-C", "sub", "-j4"])
        self.assertEqual((child / "a.o").read_text(), "input")

    def test_new_implicit_candidate_and_absent_candidate_file(self):
        (self.root / "a.c").write_text("c")
        text = ".PHONY: all\nall: a.o\n%.o: %.x\n\t@printf x > $@\n%.o: %.c\n\t@printf c > $@\n"
        self.write(text)
        self.generate(); self.generate(); self.generate()
        self.assertEqual((self.root / "a.o").read_text(), "c")
        (self.root / "a.x").write_text("x")
        self.generate()
        self.assertEqual((self.root / "a.o").read_text(), "x")
        self.write(".PHONY: all\nall: a.o\n%.o: %.c\n\t@printf new > $@\n%.o: %.x\n\t@printf x > $@\n")
        self.generate()
        self.assertEqual((self.root / "a.o").read_text(), "new")

    def test_vpath_symlink_and_source_alias_becoming_rule(self):
        (self.root / "src").mkdir()
        (self.root / "src/a.c").write_text("one")
        (self.root / "src/b.c").write_text("two")
        (self.root / "link").symlink_to("src", target_is_directory=True)
        text = "VPATH = link\n.PHONY: all\nall: a.o b.o\n%.o: %.c\n\t@cp $< $@\n"
        self.write(text); self.generate(); self.generate(); self.generate()
        self.assertEqual((self.root / "a.o").read_text(), "one")
        self.write(text + "a.c:\n\t@printf local > $@\n")
        self.generate()
        expected = (self.root / "a.o").read_text()
        self.generate("off")
        self.assertEqual((self.root / "a.o").read_text(), expected)

    def test_corrupt_advice_falls_back(self):
        self.fixture(); self.seed()
        root = self.root / ".kati_capsules"
        path = root.resolve()
        data = bytearray(path.read_bytes()); data[-1] ^= 1
        path.write_bytes(data)
        self.generate()
        self.assertEqual(self.count("accepted_packets"), 0)
        self.assertEqual((self.root / "p11.cap").read_text(), "initial m11 ")

    def test_unsupported_wait_and_secondary_expansion(self):
        text = self.fixture(2)
        self.write(text.replace("all: p0.cap p1.cap", "all: p0.cap .WAIT p1.cap"))
        self.generate()
        self.assertEqual(self.count("accepted_packets"), 0)
        self.write(".SECONDEXPANSION:\n" + text.replace("p0.cap: m0", "p0.cap: $$(addprefix m,0)"))
        self.generate()
        self.assertEqual(self.count("accepted_packets"), 0)

    def test_hidden_symbol_observer_and_opaque_selector_refuse_preparation(self):
        (self.root / "input").write_text("input")
        (self.root / "mode").write_text("no")
        text = "PREFIX = .KATI_\nSUFFIX = SYMBOLS\nNAME = $(PREFIX)$(SUFFIX)\nBODY = $(if $(filter yes,$(shell cat mode)),$($(NAME)),quiet)\nCMD = $(call BODY)\n.PHONY: all FORCE\nall: a.cap b.cap\na.cap: input FORCE\n\t@printf '%s' '$(CMD)' > $@\nb.cap: other\n\t@cp $< $@\n"
        (self.root / "other").write_text("other")
        self.write(text)
        self.generate(); self.generate()
        self.assertGreater(self.count("preparation_opaque_name_refusals"), 0)
        self.assertEqual((self.root / "a.cap").read_text(), "quiet")
        self.write(text + "all: fresh-symbol-token\nfresh-symbol-token:\n\t@:\n")
        (self.root / "mode").write_text("yes")
        self.generate()
        observed = (self.root / "a.cap").read_text()
        self.assertIn(".KATI_SYMBOLS", observed)
        self.generate("off")
        self.assertEqual((self.root / "a.cap").read_text(), observed)

    def test_structural_safety_certificates_follow_effective_bindings(self):
        text = self.fixture(12)
        self.generate(execute=False)
        self.assertGreater(self.count("safety.certificate_hits"), 0)
        self.assertGreater(self.count("safety.certificate_builds"), 0)
        # Scope/global, undefined, and export changes cannot inherit a summary
        # merely because the same recipe expression was inspected earlier.
        for suffix in ("p1.cap: VALUE = shadow\n",
                       "p1.cap: export VALUE = exported\n",
                       "p1.cap: VALUE = $(UNDEFINED_SAFETY_INPUT)\n"):
            self.write(text + suffix)
            self.generate()
            expected = (self.root / "p1.cap").read_bytes()
            self.generate("off")
            self.assertEqual((self.root / "p1.cap").read_bytes(), expected)

    def test_live_enumeration_observer_keeps_invocation_wide_refusal(self):
        text = self.fixture(3)
        self.seed()
        for observer in (".VARIABLES", ".KATI_SYMBOLS"):
            for order in ("p0.cap p1.cap p2.cap observe",
                          "observe p2.cap p1.cap p0.cap"):
                changed = text.replace("all: p0.cap p1.cap p2.cap", "all: " + order)
                changed += (".PHONY: FORCE\nobserve: FORCE\n"
                            f"\t@printf '%s' '$({observer})' > observe\n")
                self.write(changed)
                self.generate()
                expected = (self.root / "observe").read_bytes()
                self.assertEqual(self.count("consumer_entries"), 0)
                self.generate("off")
                self.assertEqual((self.root / "observe").read_bytes(), expected)

    def test_parameterized_compiler_macro_can_be_admitted(self):
        (self.root / "source.c").write_text("source")
        text = "ACTION = printf compiled > $@\nCOMPILE = $($(1))\n.PHONY: all\nall: result.o\nresult.o: source.c\n\t@$(call COMPILE,ACTION)\n"
        self.write(text); self.seed()
        self.assertGreater(self.count("consumer_entries"), 0)
        self.assertEqual((self.root / "result.o").read_text(), "compiled")

    def test_bounded_kbuild_names_and_foreach(self):
        (self.root / "source.c").write_text("source")
        text = "stem = $(basename $(patsubst obj/%,%,$@))\nACTION_result = printf compiled > $@\nBODY = $(foreach sig,HUP INT,$(if $(sig),:;)) $(ACTION_$(stem))\n.PHONY: all\nall: obj/result.o\nobj/result.o: source.c\n\t@mkdir -p obj; $(BODY)\n"
        self.write(text); self.seed()
        self.assertGreater(self.count("consumer_entries"), 0)
        self.assertEqual((self.root / "obj/result.o").read_text(), "compiled")
        # Even an assembled observer inside a bounded local loop is refused.
        self.write(text.replace("$(ACTION_$(stem))", "printf '%s' '$(foreach name,.VARIABLES,$($(name)))' > $@"))
        self.generate(check=False)
        self.assertEqual(self.count("consumer_entries"), 0)

    def test_shell_status_presence_does_not_admit_its_readers(self):
        text = self.fixture(3)
        text = "EVAL_STATUS := $(shell exit 3)\n" + text
        text = text.replace("'$(VALUE) $+ $|'", "'$(.SHELLSTATUS)'", 1)
        self.write(text); self.generate(); self.generate(); self.generate()
        self.assertGreaterEqual(self.count("consumer_entries"), 2)
        self.assertLess(self.count("consumer_entries"), 3)
        expected = (self.root / "p0.cap").read_text()
        self.generate("off")
        self.assertEqual((self.root / "p0.cap").read_text(), expected)

    def test_changed_selection_with_equal_result_and_reachable_removal(self):
        (self.root / "a.c").write_text("a")
        (self.root / "b.c").write_text("b")
        text = ".PHONY: all\nall: a.o b.o\n%.o: %.c\n\t@cp $< $@\n"
        self.write(text); self.seed()
        self.write(text + "%.o: %.missing\n\t@printf wrong > $@\n")
        self.generate()
        self.assertGreater(self.count("equal_recomputed_results"), 0)
        self.assertEqual((self.root / "a.o").read_text(), "a")
        self.write(text.replace("all: a.o b.o", "all: a.o") +
                   "unused: absent\n\t@printf unused > $@\n")
        self.generate()
        targets = self.run_command(["ninja", "-t", "targets", "all"]).stdout
        self.assertNotIn("b.o:", targets)
        self.assertNotIn("unused:", targets)
        self.assertGreater(self.count("store.deleted_roots"), 0)

    def test_directory_alias_inventory_change(self):
        (self.root / "dir").mkdir()
        text = self.fixture(3)
        text = text.replace("p0.cap: m0", "p0.cap: m0 | dir/")
        self.write(text); self.seed()
        self.write(text + "all: dir\ndir:\n\t@mkdir -p $@\n")
        self.generate()
        expected = (self.root / "p0.cap").read_text()
        self.generate("off")
        self.assertEqual((self.root / "p0.cap").read_text(), expected)

    def test_explain_uses_complete_ordinary_graph(self):
        self.fixture(2); self.seed()
        (self.root / "s0").write_text("changed")
        self.generate(extra=("--why",))
        self.assertEqual(self.count("accepted_packets"), 0)

    def test_live_boundary_peer_pruning_precedes_validation(self):
        text = self.fixture(3)
        (self.root / "header.h").write_text("header")
        text += "%.h %.side:\n\t@:\n"
        for i in range(3):
            text = text.replace(f"p{i}.cap: m{i}", f"p{i}.cap: m{i} header.h")
        self.write(text); self.seed()
        self.assertGreaterEqual(self.count("accepted_packets"), 3)
        self.assertEqual(self.count("deoptimizations"), 0)
        self.write(text.replace("'$(VALUE) $+ $|'", "'edited $+ $|'", 1))
        self.generate()
        self.assertGreaterEqual(self.count("consumer_entries"), 2)
        self.assertEqual(self.count("deoptimizations"), 0)
        self.assertEqual((self.root / "p0.cap").read_text(), "edited m0 header.h ")

    def test_source_pattern_scope_preserves_ordinary_no_rule_semantics(self):
        (self.root / "s.src").write_text("source")
        text = ".PHONY: all\nall: a.cap\n%.src: PRIVATE = unused\na.cap: VALUE = root\na.cap: s.src\n\t@printf '%s' '$(VALUE) $(PRIVATE) $<' > $@\n"
        self.write(text); self.seed()
        self.assertGreater(self.count("projected_source_queries"), 0)
        expected = (self.root / "a.cap").read_text()
        self.generate("off")
        self.assertEqual((self.root / "a.cap").read_text(), expected)
        self.assertEqual(expected, "root  s.src")

    def test_duplicate_private_occurrences_keep_one_producer(self):
        text = self.fixture(4).replace("p0.cap: m0", "p0.cap: m0 m0")
        text = text.replace("m0: s0", "m0: s0 s0 | s0")
        self.write(text); self.seed()
        self.assertGreaterEqual(self.count("accepted_packets"), 4)
        self.assertEqual((self.root / "p0.cap").read_text(), "initial m0 m0 ")
        self.write(text.replace("VALUE = initial", "VALUE = later"))
        self.generate(); self.generate()
        self.assertEqual((self.root / "p0.cap").read_text(), "later m0 m0 ")

    def test_declared_source_leaves_and_new_shared_consumer(self):
        text = self.fixture(4) + "".join(f"s{i}:\n" for i in range(4))
        self.write(text); self.seed()
        self.assertGreaterEqual(self.count("accepted_packets"), 4)
        self.assertGreaterEqual(self.count("interior_without_population"), 8)
        # A new earlier consumer must not create a second source producer.
        self.write(text.replace("all: p0.cap", "all: early p0.cap") +
                   "early: s0\n\t@cp $< $@\n")
        self.generate()
        self.assertEqual((self.root / "early").read_text(), "source0")
        self.assertEqual((self.root / "p0.cap").read_text(), "initial m0 ")

    def test_generated_include_restart_and_recursion_exports(self):
        (self.root / "seed.mk").write_text("INC = included\n")
        (self.root / "input").write_text("input")
        (self.root / "child.mk").write_text("all: child-output\nchild-output:\n\t@printf '%s' \"$$EXPORTED\" > $@\n")
        text = "include generated.mk\n.PHONY: all recurse\nall: output.cap recurse\noutput.cap: input\n\t@printf '%s' '$(INC)' > $@\ngenerated.mk: seed.mk\n\t@cp $< $@\nexport EXPORTED = exported\nrecurse:\n\t@$(MAKE) -f child.mk\n"
        self.write(text)
        self.generate(); self.generate(); self.generate()
        self.assertEqual((self.root / "output.cap").read_text(), "included")
        self.assertEqual((self.root / "child-output").read_text(), "exported")
        (self.root / "seed.mk").write_text("INC = restarted\n")
        self.generate()
        self.assertEqual((self.root / "output.cap").read_text(), "restarted")

    @unittest.skipUnless(os.name == "posix", "generation leases")
    def test_running_capsule_generation_survives_three_publications(self):
        (self.root / "input").write_text("input")
        (self.root / "ready").touch()
        text = "VALUE = old\n.PHONY: all gate\nall: output.cap\noutput.cap: input gate\n\t@printf '%s' '$(VALUE)' > $@\ngate:\n\t@printf started > started; while [ ! -f ready ]; do sleep .01; done\n"
        self.write(text); self.seed()
        current = next((self.root / ".omktr-generations").glob("*/current"))
        old = current.parent / os.readlink(current)
        (self.root / "ready").unlink(); (self.root / "started").unlink()
        process = subprocess.Popen(["sh", "./ninja.sh", "-j4"], cwd=self.root,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   start_new_session=True)
        try:
            deadline = time.monotonic() + 20
            while not (self.root / "started").exists():
                self.assertIsNone(process.poll())
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            for i in range(3):
                self.write(text.replace("VALUE = old", f"VALUE = new{i}"))
                self.run_command([BINARY, "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", "all"])
            self.assertTrue(old.is_dir(), "active capsule generation was collected")
            (self.root / "ready").touch()
            output = process.communicate(timeout=20)[0]
            self.assertEqual(process.returncode, 0, output)
            self.assertEqual((self.root / "output.cap").read_text(), "old")
            self.generate()
            self.assertEqual((self.root / "output.cap").read_text(), "new2")
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.communicate(timeout=10)

    @unittest.skipUnless(os.name == "posix", "process-group interruption")
    def test_interrupted_generation_keeps_previous_bundle(self):
        self.interrupted_generation()

    @unittest.skipUnless(os.name == "posix", "process-group interruption")
    def test_interrupted_offset_generation_keeps_previous_bundle(self):
        self.interrupted_generation(("--internal-capsule-snapshot=offset",
                                     "--internal-capsule-recipe-identity=full"))

    def interrupted_generation(self, extra=()):
        text = self.fixture(3)
        for _ in range(3):
            self.generate(extra=extra)
        current = next((self.root / ".omktr-generations").glob("*/current"))
        prior = os.readlink(current)
        directories = set(current.parent.glob("g-*"))
        # Leave a long publication phase, without an artificial runtime fault.
        self.write(text + "all: " + " ".join(f"added{i}" for i in range(2000)) +
                   "\n" + "".join(f"added{i}: s0\n\t@printf new > $@\n" for i in range(2000)))
        process = subprocess.Popen([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", *extra, "all"],
                                   cwd=self.root, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, start_new_session=True)
        try:
            deadline = time.monotonic() + 60
            while set(current.parent.glob("g-*")) == directories:
                self.assertIsNone(process.poll(), "publisher exited before interruption")
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.001)
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate(timeout=10)
            self.assertEqual(os.readlink(current), prior)
            self.run_command(["ninja", "-f", "build.ninja", "-t", "targets"])
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.communicate(timeout=10)
        self.write(text)
        self.generate(extra=extra)
        self.assertEqual((self.root / "p0.cap").read_text(), "initial m0 ")

    def test_defaults_disable_and_inherited_transport(self):
        self.fixture(3); self.seed()
        for profile in ["default", "features", "off"]:
            self.generate(mode=None, extra=graph_flags(profile))
            self.assertEqual(self.count("accepted_packets"), 0)
        self.generate(extra=("--internal-disable-graph-optimization=graph_capsules",))
        self.assertEqual(self.count("accepted_packets"), 0)
        self.generate(mode="shadow")
        self.assertEqual(self.count("accepted_packets"), 0)
        self.assertGreater(self.count("captured_packets"), 0)
        env = os.environ.copy()
        env["KATI_GRAPH_SETTINGS"] = "v1:default:capsule=reuse"
        self.generate(mode=None, env=env)
        self.generate(mode=None, env=env)
        self.generate(mode=None, env=env)
        self.assertGreater(self.count("consumer_entries"), 0)
        env["KATI_GRAPH_SETTINGS"] += ":unknown-setting"
        self.generate(mode=None, env=env)
        self.assertEqual(self.count("accepted_packets"), 0)

    def test_direct_ignores_capsules_and_mutual_exclusion(self):
        self.fixture(2)
        self.run_command([BINARY, "--internal-graph-capsules=reuse", "-j4", "all"])
        self.assertTrue((self.root / "p0.cap").exists())
        result = self.generate(extra=("--internal-resolved-subgraphs=reuse",), check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("require resolved/preparation/emission reuse off", result.stdout)

if __name__ == "__main__":
    unittest.main()

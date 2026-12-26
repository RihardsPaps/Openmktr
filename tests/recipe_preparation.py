#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Exact deferred preparation reuse with real graph changes and live proofs."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from graph_features import ALL_FEATURES

BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class RecipePreparation(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="omktr-preparation-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.witness = 0

    def run_tool(self, *args, env=None, check=True):
        result = subprocess.run([str(BINARY), *args], cwd=self.root, env=env,
                                text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=120)
        if check:
            self.assertEqual(result.returncode, 0, result.stdout)
        return result.stdout

    def build(self, mode="reuse", extra=()):
        # Add a reachable phony node: actual graph topology changes without
        # changing an unrelated global binding or moving existing recipe lines.
        self.witness += 1
        target = f"__witness_{self.witness}"
        with (self.root / "Makefile").open("a") as stream:
            stream.write(f"\n.PHONY: {target}\nall: {target}\n{target}:\n")
        return self.run_tool("--ninja", *ALL_FEATURES,
                             f"--internal-recipe-preparation={mode}", "--kati-stats",
                             "--stats-json=statistics.jsonl", "-j4", *extra)

    def count(self, output, name):
        found = re.search(r"recipe_preparation\." + re.escape(name) + r": (\d+)", output)
        return int(found[1]) if found else 0

    def fixture(self, count=20, selection="TEXT"):
        for i in range(count):
            (self.root / f"item{i}.in").write_text(f"input{i}")
        (self.root / "Makefile").write_text(
            f"SELECT := {selection}\nTEXT = $(shell cat $<)\n"
            ".PHONY: all\nall: " + " ".join(f"item{i}.out" for i in range(count)) + "\n"
            "%.out: %.in\n\t@printf '%s' '$($(SELECT))' > $@\n")

    def warm(self, mode="reuse"):
        self.build(mode)
        self.build(mode)
        return self.build(mode)

    def test_bypasses_real_constructors_for_unchanged_implicit_nodes(self):
        self.fixture(1000)
        output = self.warm()
        self.assertGreaterEqual(self.count(output, "bypasses"), 999, output)
        self.assertEqual(self.count(output, "constructor_entries"), 1, output)
        self.assertEqual(self.count(output, "queries"), 1000, output)
        before = (self.root / "item999.out").stat().st_mtime_ns
        with (self.root / "Makefile").open("a") as stream:
            stream.write("item0.out: item0.in\n\t@printf changed > $@\n")
        output = self.build()
        self.assertGreaterEqual(self.count(output, "bypasses"), 998, output)
        self.assertEqual((self.root / "item0.out").read_text(), "changed")
        self.assertEqual((self.root / "item999.out").stat().st_mtime_ns, before)
        records = [json.loads(line) for line in (self.root / "statistics.jsonl").read_text().splitlines()]
        measured = [record for record in records if "recipe_preparation.queries" in record["counters"]]
        self.assertTrue(measured)
        self.assertIn("recipe_preparation.total", measured[-1]["phases"])
        self.assertIn("recipe_preparation.cache_save", measured[-1]["phases"])
        self.assertGreater(measured[-1]["counters"]["recipe_preparation.context_bytes_bound"], 0)

    def test_changed_unread_global_context_reaches_future_dirty_recipe(self):
        (self.root / "input").write_text("input")
        (self.root / "selector").write_text("ONE")
        (self.root / "Makefile").write_text(
            "ONE := one\nTWO := old\nSELECT = $(shell cat selector)\n"
            ".PHONY: all\nall: seed result\nseed result: input\n"
            "\t@printf '%s' '$($(SELECT))' > $@\n")
        self.warm()
        self.assertEqual((self.root / "result").read_text(), "one")
        before = (self.root / "result").stat().st_mtime_ns
        with (self.root / "Makefile").open("a") as stream:
            stream.write("TWO := new\n")
        output = self.build()
        self.assertEqual(self.count(output, "bypasses"), 0, output)
        self.assertEqual((self.root / "result").stat().st_mtime_ns, before)
        (self.root / "selector").write_text("TWO")
        (self.root / "result").unlink()
        self.build()
        self.assertEqual((self.root / "result").read_text(), "new")

    def test_target_updates_exports_and_automatic_prerequisites(self):
        self.fixture(4)
        with (self.root / "Makefile").open("a") as stream:
            stream.write("item2.out: export LOCAL := before\n"
                         "item2.out: item2.in\n"
                         "\t@printf '%s' '$($(SELECT)):$(LOCAL):$+' > $@\n")
        self.warm()
        with (self.root / "Makefile").open("a") as stream:
            stream.write("item2.out: export LOCAL := after\nitem2.out: item3.in item2.in\n")
        self.build()
        result = (self.root / "item2.out").read_text()
        self.assertIn(":after:", result)
        self.assertIn("item3.in", result)

    def test_unknown_undefined_dynamic_variable_is_refused(self):
        self.fixture(3, selection=".SHELLSTATUS")
        output = self.warm()
        self.assertEqual(self.count(output, "bypasses"), 0, output)
        self.assertGreater(self.count(output, "refused_unsupported_variable"), 0, output)
        with (self.root / "Makefile").open("a") as stream:
            stream.write("$(shell false)\n")
        output = self.build()
        self.assertEqual(self.count(output, "bypasses"), 0, output)

    def test_true_undefined_sentinel_remains_eligible(self):
        self.fixture(3, selection="NOT_DEFINED")
        output = self.warm()
        self.assertGreaterEqual(self.count(output, "bypasses"), 2, output)
        self.assertEqual((self.root / "item2.out").read_text(), "")

    def test_unchanged_record_set_skips_cache_encoding_hashing_and_write(self):
        self.fixture(20)
        self.warm()
        cache = self.root / ".openmktr/ninja/.kati_recipe_preparation"
        before = cache.stat()
        original = cache.read_bytes()
        output = self.build()
        after = cache.stat()
        self.assertGreater(self.count(output, "bypasses"), 0, output)
        self.assertEqual(self.count(output, "cache_no_write"), 1, output)
        for name in ("cache_written_bytes", "cache_save_checksum_bytes",
                     "cache_record_encoded_bytes", "cache_encode_appended_bytes",
                     "cache_field_copy_bytes"):
            self.assertEqual(self.count(output, name), 0, (name, output))
        self.assertEqual((after.st_ino, after.st_mtime_ns, after.st_size),
                         (before.st_ino, before.st_mtime_ns, before.st_size))
        self.assertEqual(cache.read_bytes(), original)
        self.assertGreater(self.count(output, "cache_load_checksum_bytes"), 0, output)
        self.assertEqual(self.count(output, "cache_reused_payload_bytes"),
                         self.count(output, "cache_loaded_bytes"), output)

    def test_selection_and_recipe_preparation_reuse_compose(self):
        self.fixture(20)
        source = self.root / "source"
        source.mkdir()
        for i in range(20):
            (self.root / f"item{i}.in").rename(source / f"item{i}.in")
        makefile = self.root / "Makefile"
        makefile.write_text(".SUFFIXES:\nVPATH = source\n" + makefile.read_text())
        extra = ("--internal-selection-queries=reuse",)
        # Every build appends a reachable phony graph witness with identical
        # feature/statistics arguments; no invocation changes the cache identity.
        for _ in range(3):
            self.build(extra=extra)
        before = {f"item{i}.out": (self.root / f"item{i}.out").stat().st_mtime_ns
                  for i in range(20)}
        output = self.build(extra=extra)
        self.assertGreater(self.count(output, "bypasses"), 0, output)
        self.assertIn(f"__witness_{self.witness}",
                      (self.root / ".openmktr/ninja/build.ninja").read_text())
        records = [json.loads(line) for line in
                   (self.root / "statistics.jsonl").read_text().splitlines()]
        measured = [r["counters"] for r in records
                    if "recipe_preparation.queries" in r.get("counters", {})]
        self.assertTrue(measured)
        for name in ("selection_hits", "selection_pick_hits",
                     "selection_negative_hits", "recipe_preparation.bypasses"):
            self.assertGreater(measured[-1].get(name, 0), 0, measured[-1])
        for i in range(20):
            path = self.root / f"item{i}.out"
            self.assertEqual(path.read_text(), f"input{i}")
            self.assertEqual(path.stat().st_mtime_ns, before[path.name])
            self.assertEqual((source / f"item{i}.in").read_text(), f"input{i}")

    def test_proof_and_publication_loss_fall_back(self):
        self.fixture(5)
        self.warm()
        for proof in (self.root / ".openmktr/ninja").glob(".kati_runtime-reads-*"):
            proof.unlink()
        output = self.build()
        self.assertEqual(self.count(output, "bypasses"), 0, output)
        self.assertGreater(self.count(output, "validation_miss"), 0, output)
        self.build()
        for manifest in (self.root / ".openmktr/ninja").glob(".kati-runtime-inputs-*"):
            manifest.unlink()
        output = self.build()
        self.assertGreater(self.count(output, "validation_miss"), 0, output)
        self.assertEqual((self.root / "item4.out").read_text(), "input4")

    def collision_slot_change(self, replacement):
        self.fixture(3)
        self.warm()
        def fields(data):
            result = []
            while data:
                self.assertGreaterEqual(len(data), 8)
                size = int.from_bytes(data[:8], "little")
                self.assertGreaterEqual(len(data), size + 8)
                result.append(data[8:8 + size])
                data = data[8 + size:]
            return result

        cache = self.root / ".openmktr/ninja/.kati_recipe_preparation"
        records = fields(fields(cache.read_bytes())[2])[3:]
        publications = []
        for record in records:
            events = fields(fields(record)[9])
            publications.extend(events[i:i + 4] for i in range(0, len(events), 4)
                                if events[i] == b"o" and
                                b".kati-runtime-inputs-" in events[i + 1])
        self.assertTrue(publications)
        # Force the ordinary publisher to select a later collision slot. A
        # stale/corrupt occupied object is supported without a hash collision.
        base = self.root / publications[0][1].decode()
        self.assertEqual(publications[0][1], publications[0][3])
        selected = base.with_name(base.name + ".1")
        self.assertFalse(selected.exists())
        base.rename(selected)
        base.write_bytes(b"occupied collision slot")
        cache.unlink()
        self.build()
        output = self.build()
        self.assertGreater(self.count(output, "bypasses"), 0, output)
        before = [(self.root / f"item{i}.out").stat().st_mtime_ns for i in range(3)]
        if replacement:
            base.write_bytes(selected.read_bytes())
        else:
            base.unlink()
        # A hit must decline before replay: the ordinary publisher now chooses
        # base, although the cached selected object's bytes are still valid.
        output = self.build()
        self.assertGreater(self.count(output, "validation_miss"), 0, output)
        for i in range(3):
            self.assertEqual((self.root / f"item{i}.out").read_text(), f"input{i}")
            self.assertEqual((self.root / f"item{i}.out").stat().st_mtime_ns, before[i])

    def test_removed_earlier_publication_collision_slot_falls_back(self):
        self.collision_slot_change(False)

    def test_equal_earlier_publication_collision_slot_falls_back(self):
        self.collision_slot_change(True)

    def test_shadow_and_corrupt_index_and_save_failure(self):
        self.fixture(5)
        output = self.warm("shadow")
        self.assertGreaterEqual(self.count(output, "shadow_match"), 4, output)
        self.assertEqual(self.count(output, "shadow_mismatch"), 0, output)
        cache = self.root / ".openmktr/ninja/.kati_recipe_preparation"
        cache.write_bytes(cache.read_bytes()[:-11])
        output = self.build("shadow")
        self.assertEqual(self.count(output, "cache_loaded_records"), 0, output)
        cache.unlink()
        cache.mkdir()
        output = self.build("shadow")
        self.assertEqual(self.count(output, "save_failure"), 1, output)
        self.assertTrue(cache.is_dir())

    def test_explicit_transport_identity_disable_and_invalid_inheritance(self):
        (self.root / "child").mkdir()
        (self.root / "Makefile").write_text("all:\n\t@$(MAKE) --kati-stats -C child all\n")
        (self.root / "child/Makefile").write_text(
            "all:\n\t@printf '%s' \"$$KATI_GRAPH_SETTINGS\" > transport\n")
        replay = "--internal-enable-graph-optimization=statement_replay"
        transport = "v1:default:+statement_replay"
        for mode in (None, "off", "shadow", "reuse"):
            args = [] if mode is None else [f"--internal-recipe-preparation={mode}"]
            output = self.run_tool(replay, "--kati-stats", *args)
            expected = mode if mode in ("shadow", "reuse") else "off"
            observations = [line for line in output.splitlines() if "graph optimization settings:" in line]
            self.assertEqual(len(observations), 2, output)
            self.assertTrue(all(line.endswith("recipe_preparation=" + expected) for line in observations), output)
            self.assertEqual((self.root / "child/transport").read_text(),
                             transport + (":preparation=" + expected if expected != "off" else ""))
        output = self.run_tool(replay, "--internal-recipe-preparation=reuse",
                               "--internal-disable-graph-optimization=recipe_preparation", "--kati-stats")
        self.assertIn("recipe_preparation=off", output)
        env = dict(os.environ, KATI_GRAPH_SETTINGS=transport + ":preparation=reuse:invalid")
        output = self.run_tool(replay, "--kati-stats", env=env)
        self.assertIn("recipe_preparation=off", output)


if __name__ == "__main__":
    unittest.main()

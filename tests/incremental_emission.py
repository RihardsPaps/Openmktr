#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Checked emission reuse after real graph changes; no timing assertions."""
import os
from graph_features import ALL_FEATURES
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class IncrementalEmission(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="omktr-emission-")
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
        # Every call changes a parsed Makefile, rather than measuring a graph
        # validation no-op that never enters the emitter.
        self.witness += 1
        with (self.root / "Makefile").open("a") as stream:
            stream.write(f"\nEMISSION_WITNESS := {self.witness}\n")
        return self.run_tool("--ninja", *ALL_FEATURES,
                             f"--internal-incremental-emission={mode}", "--kati-stats",
                             "-j4", *extra)

    def count(self, output, name):
        found = re.search(r"incremental emission " + re.escape(name) + r": (\d+)", output)
        return int(found[1]) if found else 0

    def fixture(self, count=20, runtime=False):
        names = [f"item{i}" for i in range(count)]
        for name in names:
            (self.root / (name + ".in")).write_text(name)
        recipe = "$(shell cat $<)" if runtime else "$<"
        (self.root / "Makefile").write_text(
            "VALUE := first\n.PHONY: all\nall: " +
            " ".join(name + ".out" for name in names) + "\n"
            "%.out: %.in\n\t@printf '%s' '$(VALUE):" + recipe + "' > $@\n")
        return names

    def test_implicit_nodes_reuse_after_recipe_and_topology_changes(self):
        names = self.fixture(1000)
        # A backwards clock step during the first parallel build must not
        # make unchanged inputs newer than their outputs in this reuse test.
        for name in names:
            os.utime(self.root / (name + ".in"), (1, 1))
        self.build()
        self.build()  # Establish the current output kind and recipe owner.
        before = {name: (self.root / (name + ".out")).stat().st_mtime_ns for name in names}
        output = self.build()
        self.assertGreaterEqual(self.count(output, "hits"), 1000, output)
        self.assertLessEqual(self.count(output, "rendered"), 1, output)
        with (self.root / "Makefile").open("a") as stream:
            stream.write("item0.out: item0.in\n\t@printf changed > $@\n"
                         "all: extra.out\nextra.out: item1.in\n\t@printf extra > $@\n")
        output = self.build()
        self.assertGreaterEqual(self.count(output, "hits"), 999, output)
        self.assertEqual((self.root / "item0.out").read_text(), "changed")
        self.assertEqual((self.root / "extra.out").read_text(), "extra")
        for name in names[1:]:
            self.assertEqual((self.root / (name + ".out")).stat().st_mtime_ns, before[name])
        # Changed global command bytes invalidate every affected rendered node.
        with (self.root / "Makefile").open("a") as stream:
            stream.write("VALUE := second\n")
        output = self.build()
        self.assertGreaterEqual(self.count(output, "rendered"), 999, output)
        self.assertEqual((self.root / "item999.out").read_text(), "second:item999.in")

    def test_runtime_pinned_replay_and_missing_publication_fallback(self):
        self.fixture(runtime=True)
        self.build()
        self.build()
        output = self.build()
        self.assertGreaterEqual(self.count(output, "hits"), 20, output)
        (self.root / "item2.in").write_text("changed")
        output = self.build()
        self.assertEqual((self.root / "item2.out").read_text(), "first:changed")
        self.assertGreaterEqual(self.count(output, "hits"), 19, output)
        # A missing immutable state descriptor is repaired through the normal
        # emitter and normal publication batch, never trusted as a cache hit.
        descriptors = list((self.root / ".openmktr/ninja/.kati_recipes").glob("*.packed-*"))
        self.assertTrue(descriptors)
        descriptors[0].unlink()
        output = self.build()
        self.assertGreater(self.count(output, "validation_miss"), 0, output)
        self.assertEqual((self.root / "item2.out").read_text(), "first:changed")

    def test_shadow_roundtrip_and_corrupt_optional_index(self):
        self.fixture()
        self.build("shadow")
        self.build("shadow")
        output = self.build("shadow")
        self.assertGreaterEqual(self.count(output, "shadow_match"), 20, output)
        self.assertEqual(self.count(output, "shadow_mismatch"), 0, output)
        cache = self.root / ".openmktr/ninja/.kati_emission"
        cache.write_bytes(cache.read_bytes()[:-7])
        output = self.build("shadow")
        self.assertGreaterEqual(self.count(output, "rendered"), 20, output)
        self.assertEqual(self.count(output, "hits"), 0, output)

    def test_effects_exports_scope_and_order_only_inputs(self):
        (self.root / "input").write_text("input")
        (self.root / "Makefile").write_text(
            "export VALUE := global\n.PHONY: all order\nall: left right\n"
            "order:\n\t@printf x >> order.effects\n"
            "left: export VALUE = left\nright: export VALUE = right\n"
            "left right: input | order\n"
            "\t@printf '%s' '$(shell printf x >> recipe.effects; printf yes):$(VALUE)' > $@\n")
        self.build()
        self.build()
        output = self.build()
        self.assertEqual((self.root / "left").read_text(), "yes:left")
        self.assertEqual((self.root / "right").read_text(), "yes:right")
        self.assertEqual((self.root / "recipe.effects").read_text(), "xx")
        self.assertEqual((self.root / "order.effects").read_text(), "xxx")
        self.assertGreater(self.count(output, "hits"), 0, output)

    def test_explicit_modes_transport_identity_and_disable(self):
        (self.root / "child").mkdir()
        (self.root / "Makefile").write_text("all:\n\t@$(MAKE) --kati-stats -C child all\n")
        (self.root / "child/Makefile").write_text(
            "all:\n\t@printf '%s' \"$$KATI_GRAPH_SETTINGS\" > transport\n")
        for mode in (None, "off", "shadow", "reuse"):
            args = [] if mode is None else [f"--internal-incremental-emission={mode}"]
            output = self.run_tool(*ALL_FEATURES, "--kati-stats", *args)
            expected = mode if mode in ("shadow", "reuse") else "off"
            settings = [line for line in output.splitlines() if "graph optimization settings:" in line]
            self.assertEqual(len(settings), 2, output)
            self.assertTrue(all(line.endswith("emission=" + expected + " recipe_preparation=off") for line in settings), output)
            transport = (self.root / "child/transport").read_text()
            self.assertEqual(transport, "v1:default:+recursive:+statement_replay:+pinned_recipes" +
                             (":emission=" + expected if expected != "off" else ""))
        output = self.run_tool(*ALL_FEATURES, "--internal-incremental-emission=reuse",
                               "--internal-disable-graph-optimization=incremental_emission", "--kati-stats")
        self.assertIn("emission=off", output)
        env = dict(os.environ, KATI_GRAPH_SETTINGS="v1:default:+recursive:+statement_replay:+pinned_recipes:emission=reuse:invalid")
        output = self.run_tool(*ALL_FEATURES, "--kati-stats", env=env)
        self.assertIn("emission=off", output)
        self.run_tool("--internal-incremental-emission=invalid", check=False)

    def test_cache_save_failure_is_optional(self):
        self.fixture(3)
        (self.root / ".openmktr/ninja").mkdir(parents=True)
        (self.root / ".openmktr/ninja/.kati_emission").mkdir()
        output = self.build()
        self.assertEqual(self.count(output, "save_failure"), 1, output)
        self.assertEqual((self.root / "item0.out").read_text(), "first:item0.in")

    def test_absent_and_explicit_empty_default_pool_have_distinct_keys(self):
        # Fix MAKE so propagated command-line spelling does not incidentally
        # invalidate the environment snapshot and conceal the missing key bit.
        (self.root / "Makefile").write_text(
            "MAKE := fixed-make\n.PHONY: all\nall:\n\t@:\n")
        def generate(*extra):
            self.witness += 1
            with (self.root / "Makefile").open("a") as stream:
                stream.write(f"\nWITNESS := {self.witness}\n")
            self.run_tool("--emit-ninja=.", *ALL_FEATURES,
                          "--internal-incremental-emission=reuse", *extra)
            return (self.root / "build.ninja").read_text()
        generate()
        self.assertIn("build all: phony", generate())
        cached = generate("--default-pool=")
        (self.root / ".kati_emission").unlink()
        fresh = generate("--default-pool=")
        self.assertEqual(cached, fresh)
        self.assertNotIn("build all: phony", fresh)

    def test_live_metadata_effects_fall_back_in_node_order(self):
        self.fixture(2)
        with (self.root / "Makefile").open("a") as stream:
            stream.write("item0.out: .KATI_TAGS = $(shell printf x >> metadata.effects)tag\n")
        self.build()
        self.build()
        output = self.build()
        self.assertEqual((self.root / "metadata.effects").read_text(), "xxx")
        self.assertGreater(self.count(output, "refused_live_metadata"), 0, output)
        self.assertGreater(self.count(output, "hits"), 0, output)

    def test_prerequisite_order_multiplicity_and_removed_targets(self):
        (self.root / "a").write_text("a")
        (self.root / "b").write_text("b")
        def make(inputs, extra):
            (self.root / "Makefile").write_text(
                f".PHONY: all\nall: result {extra}\nresult: {inputs}\n"
                "\t@printf '%s' '$+' > $@\n"
                "other: a\n\t@printf other > $@\n")
        make("a b a", "other")
        self.build()
        self.build()
        self.build()
        self.assertEqual((self.root / "result").read_text(), "a b a")
        make("b a b", "")
        self.build()
        self.assertEqual((self.root / "result").read_text(), "b a b")
        graph = (self.root / ".openmktr/ninja/build.ninja").read_text()
        self.assertNotIn("build other:", graph)


if __name__ == "__main__":
    unittest.main()

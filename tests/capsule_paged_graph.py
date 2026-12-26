#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Regression tests for capsule graph adoption and materialization."""
import unittest

import graph_capsules as fixtures


class MaterializedRoot(unittest.TestCase):
    setUp = fixtures.Capsules.setUp
    run_command = fixtures.Capsules.run_command
    write = fixtures.Capsules.write
    ninja_args = fixtures.Capsules.ninja_args
    generate = fixtures.Capsules.generate
    count = fixtures.Capsules.count
    fixture = fixtures.Capsules.fixture

    def test_real_structural_pages_publish_and_reopen(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        self.generate(extra=options)
        self.assertGreater(self.count("paged.staged_nodes"), 0)
        self.generate(extra=options)
        self.assertGreater(self.count("paged.loaded_nodes"), 0)
        self.write(text.replace("'$(VALUE) $+ $|'", "'edited $+ $|'", 1))
        self.generate(extra=options)
        self.assertGreater(self.count("paged.loaded_nodes"), 0)
        # Until ownership overlays include retained islands, never replace a
        # complete structural graph with a partial live-only snapshot.
        if self.count("accepted_packets"):
            self.assertEqual(self.count("paged.staged_nodes"), 0)
        self.assertEqual((self.root / "p0.cap").read_text(), "edited m0 ")
        self.assertEqual((self.root / "p2.cap").read_text(), "initial m2 ")

    def test_structural_pages_reopen_with_offset_store(self):
        self.fixture(3)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-snapshot=offset")
        self.generate(extra=options)
        self.assertGreater(self.count("paged.staged_nodes"), 0)
        self.generate(extra=options)
        self.assertGreater(self.count("paged.loaded_nodes"), 0)

    def test_vpath_resolution_stays_live_for_all_reuse_engines(self):
        for options, mode in ((("--internal-capsule-engine=arena",), "reuse"),
                              (("--internal-capsule-engine=legacy",), "reuse"),
                              (("--internal-resolved-subgraphs=reuse",), None)):
            with self.subTest(options=options):
                self.setUp()
                (self.root / "src").mkdir()
                (self.root / "src/input").write_text("source")
                self.write("VPATH = src\n.PHONY: all\nall: out.cap\n"
                           "out.cap: input\n\t@cp $< $@\n")
                for _ in range(3):
                    self.generate(mode=mode, extra=options)
                self.assertGreater(self.counters.get("resolved.vpath_live_queries", 0), 0)
                self.assertEqual(self.count("accepted_packets"), 0)
                self.assertEqual((self.root / "out.cap").read_text(), "source")

    def test_edge_pages_preserve_order_across_leaf_boundary(self):
        names = [f"s{i}" for i in range(1100)]
        for name in names:
            (self.root / name).write_text(name)
        ordered = names + [names[1023], names[0]]
        self.write(".PHONY: all\nall: many.cap\nmany.cap: " +
                   " ".join(ordered) + "\n\t@printf '%s' '$+' > $@\n")
        options = ("--internal-capsule-engine=arena",)
        for _ in range(3):
            self.generate(extra=options)
        self.assertGreaterEqual(self.count("family_paged_edges_consumed"), 1100)
        self.assertEqual((self.root / "many.cap").read_text().split(), ordered)
        self.generate(mode="off")
        self.assertEqual((self.root / "many.cap").read_text().split(), ordered)

    def test_private_child_edit_materializes_root(self):
        for engine in ("arena", "legacy"):
            with self.subTest(engine=engine):
                # Isolate each engine's persistent store in a fresh directory.
                self.setUp()
                original = self.fixture(3)
                options = (f"--internal-capsule-engine={engine}",)
                for _ in range(3):
                    self.generate(extra=options)
                self.assertGreater(self.count("accepted_packets"), 0)
                self.write(original.replace("@cp $< $@", "@printf changed > $@", 1))
                self.generate(extra=options)
                self.assertGreater(self.count("invalidated_private_key"), 0)
                if engine == "arena":
                    self.assertEqual(self.count("arena.authoritative_adoptions"), 2)
                self.assertEqual((self.root / "m0").read_text(), "changed")
                observed = (self.root / "p0.cap").read_text()
                self.generate(mode="off")
                self.assertEqual((self.root / "p0.cap").read_text(), observed)


if __name__ == "__main__":
    unittest.main()

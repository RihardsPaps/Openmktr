#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Pure selection certificates preserve live graph/scope and negative facts."""
import json
import os
from pathlib import Path
import subprocess
import shutil
import tempfile
import unittest
from unittest.mock import patch

from graph_features import ALL_FEATURES


BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class SelectionQueries(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="omktr-selection-queries-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def cases(self, makefile):
        for mode in ("direct", "build"):
            for experiment in ("off", "shadow", "reuse"):
                with self.subTest(mode=mode, experiment=experiment):
                    root = self.root / (mode + "-" + experiment)
                    root.mkdir()
                    (root / "Makefile").write_text(makefile)
                    yield root, lambda *extra: self.invoke(root, mode, experiment, extra)

    def invoke(self, root, mode, experiment, extra=()):
        stats = root / "stats.jsonl"
        stats.unlink(missing_ok=True)
        env = dict(os.environ)
        for name in ("MAKEFLAGS", "MFLAGS", "KATI_GRAPH_SETTINGS"):
            env.pop(name, None)
        command = [str(BINARY)] + (["--ninja"] if mode == "build" else [])
        command += [*ALL_FEATURES, "--internal-selection-queries=" + experiment,
                    "--stats-json=stats.jsonl", "-j4", *extra, "all"]
        result = subprocess.run(command, cwd=root, env=env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout)
        counters = {}
        if stats.exists():
            for line in stats.read_text().splitlines():
                for name, value in json.loads(line).get("counters", {}).items():
                    counters[name] = counters.get(name, 0) + value
        if experiment == "shadow":
            self.assertEqual(counters.get("selection_shadow_mismatches", 0), 0, result.stdout)
        return counters, result.stdout

    @staticmethod
    def graph_edit(root, text="\n.PHONY: unrelated-witness\nunrelated-witness: ;\n"):
        with (root / "Makefile").open("a") as stream:
            stream.write(text)

    def test_unrelated_explicit_addition_reuses_negative_and_positive_queries(self):
        source = (".SUFFIXES:\nVPATH = source\n.PHONY: all\nall: one.o two.o\n"
                  "%.o: %.c\n\t@cp $< $@\n")
        for root, invoke in self.cases(source):
            (root / "source").mkdir()
            for name in ("one", "two"):
                (root / ("source/" + name + ".c")).write_text(name)
            invoke()
            before = (root / "one.o").stat().st_mtime_ns
            self.graph_edit(root)
            invoke()
            # A new build-mode output directory is created after the first
            # dependency pass, so the first cache publication may be a cold
            # failure. Retain a real persisted transition before testing hits.
            self.graph_edit(root, "\n.PHONY: persisted-witness\npersisted-witness: ;\n")
            counters, _ = invoke()
            self.assertEqual((root / "one.o").read_text(), "one")
            self.assertEqual((root / "two.o").read_text(), "two")
            self.assertEqual((root / "one.o").stat().st_mtime_ns, before)
            if root.name.endswith("reuse"):
                self.assertGreater(counters.get("selection_negative_hits", 0), 0)
                self.assertGreater(counters.get("selection_pick_hits", 0), 0)
            elif root.name.endswith("off"):
                self.assertEqual(counters.get("selection_hits", 0), 0)

    def test_reused_negative_link_probe_survives_ninja_regeneration(self):
        (self.root / "Makefile").write_text(
            ".PHONY: all\nall: result\nresult: app\n\t@cp $< $@\n"
            "LINK.f = cp $< $@; :\n")
        (self.root / "app").write_text("before")
        for i in range(3):
            self.graph_edit(self.root, f"\n.PHONY: unrelated{i}\n")
            counters, _ = self.invoke(self.root, "build", "reuse")
            self.assertEqual((self.root / "result").read_text(), "before")
        self.assertGreater(counters.get("selection_negative_hits", 0), 0)
        (self.root / "app.f").write_text("after")
        self.invoke(self.root, "build", "reuse")
        self.assertEqual((self.root / "result").read_text(), "after")

    def test_previously_rejected_earlier_provider_becomes_available(self):
        source = (".SUFFIXES:\nVPATH = first second\n.PHONY: all\nall: item.o\n"
                  "%.o: %.fast\n\t@cp $< $@\n%.o: %.c\n\t@cp $< $@\n")
        for root, invoke in self.cases(source):
            (root / "first").mkdir()
            (root / "second").mkdir()
            (root / "second/item.c").write_text("ordinary")
            invoke()
            self.assertEqual((root / "item.o").read_text(), "ordinary")
            (root / "first/item.fast").write_text("earlier")
            self.graph_edit(root)
            invoke()
            self.assertEqual((root / "item.o").read_text(), "earlier")

    def test_new_explicit_rule_invalidates_consulted_negative_membership(self):
        source = (".SUFFIXES:\n.PHONY: all\nall: item.o\n"
                  "%.o: %.fast\n\t@cp $< $@\n%.o: %.c\n\t@cp $< $@\n")
        for root, invoke in self.cases(source):
            (root / "item.c").write_text("ordinary")
            invoke()
            self.graph_edit(root, "\nitem.fast:\n\t@printf generated > $@\n")
            invoke()
            self.assertEqual((root / "item.o").read_text(), "generated")

    def test_vpath_order_symlink_retarget_and_dangling_provider(self):
        source = (".SUFFIXES:\nVPATH = first second\n.PHONY: all\nall: item.o\n"
                  "%.o: %.c\n\t@cp $< $@\n")
        for root, invoke in self.cases(source):
            (root / "first").mkdir()
            (root / "second").mkdir()
            (root / "first/item.c").write_text("first")
            (root / "second/item.c").write_text("second")
            (root / "item.c").symlink_to("second/item.c")
            invoke()
            self.assertEqual((root / "item.o").read_text(), "second")
            (root / "item.c").unlink()
            (root / "item.c").symlink_to("first/item.c")
            (root / "item.o").unlink()
            self.graph_edit(root)
            invoke()
            self.assertEqual((root / "item.o").read_text(), "first")
            # Provider disappearance invalidates the old proof. An equivalent
            # explicit producer must remain a logical producer in the graph.
            (root / "first/item.c").unlink()
            (root / "item.o").unlink()
            self.graph_edit(root, "\nfirst/item.c:\n\t@printf restored > $@\n")
            invoke()
            self.assertEqual((root / "item.o").read_text(), "restored")

    def test_first_visit_scope_changes_and_multi_output_materialization_stay_live(self):
        source = (".SUFFIXES:\n.PHONY: all a b\nall: a b\na: X = first\nb: X = second\n"
                  "a b: shared.one shared.two\n%.one %.two: %.input\n"
                  "\t@printf '%s' '$(X)' > $*.one; cp $*.one $*.two\n")
        for root, invoke in self.cases(source):
            (root / "shared.input").write_text("input")
            invoke()
            self.assertEqual((root / "shared.one").read_text(), "first")
            text = (root / "Makefile").read_text().replace("all: a b", "all: b a")
            (root / "Makefile").write_text(text)
            for name in ("shared.one", "shared.two"):
                (root / name).unlink()
            invoke()
            self.assertEqual((root / "shared.one").read_text(), "second")
            self.assertEqual((root / "shared.two").read_text(), "second")

    def test_secondary_effects_are_executed_once_on_authoritative_path(self):
        source = (".SUFFIXES:\n.SECONDEXPANSION:\n.PHONY: all\nall: item.o\n"
                  "%.o: $$(shell printf effect >> effects) %.c\n\t@cp $< $@\n")
        results = {}
        for root, invoke in self.cases(source):
            (root / "item.c").write_text("input")
            invoke()
            self.graph_edit(root)
            invoke()
            self.assertEqual((root / "item.o").read_text(), "input")
            mode, experiment = root.name.split("-", 1)
            results.setdefault(mode, {})[experiment] = (root / "effects").read_text()
        for values in results.values():
            self.assertEqual(values["off"], values["reuse"])
            self.assertEqual(values["off"], values["shadow"])

    def test_vpath_mutation_does_not_poison_the_initial_persistent_context(self):
        # Define the pure patterns before secondary expansion is enabled.
        # The intervening explicit rule changes VPATH without filesystem I/O.
        source = (".SUFFIXES:\nVPATH = first\n%.o: %.special\n\t@cp $< $@\n"
                  "%.o: %.c\n\t@cp $< $@\n.SECONDEXPANSION:\n.PHONY: all change\n"
                  "all: before.o change after.o\nchange: $$(eval vpath % second)\n")
        for root, invoke in self.cases(source):
            (root / "first").mkdir()
            (root / "second").mkdir()
            for name in ("before", "after"):
                (root / ("first/" + name + ".c")).write_text("first-c-" + name)
            (root / "second/after.special").write_text("second-special")
            invoke()
            self.assertEqual((root / "after.o").read_text(), "second-special")
            (root / "Makefile").write_text(source.replace(
                "all: before.o change after.o", "all: after.o before.o change"))
            (root / "after.o").unlink()
            invoke()
            self.assertEqual((root / "after.o").read_text(), "first-c-after")
            # Exercise the newly recorded initial-context result once more.
            self.graph_edit(root)
            invoke()
            self.assertEqual((root / "after.o").read_text(), "first-c-after")

    def test_symbol_order_is_preserved_after_reused_selection(self):
        source = (".SUFFIXES:\n.PHONY: all symbols\nall: item.o symbols\n"
                  "%.o: %.c\n\t@cp $< $@\nsymbols:\n"
                  "\t@printf '%s' '$(.KATI_SYMBOLS)' > symbols\n")
        values = {}
        # Both the absolute CWD and a per-process jobserver path can change
        # interned string bucket order even between two off-mode runs. Share
        # the same four slots across the comparisons and check the full list.
        fifo = self.root / "jobs"
        os.mkfifo(fifo)
        descriptor = os.open(fifo, os.O_RDWR)
        self.addCleanup(os.close, descriptor)
        os.write(descriptor, b"++++")
        jobserver = patch.dict(os.environ, KATI_JOBSERVER_FIFO=str(fifo))
        jobserver.start()
        self.addCleanup(jobserver.stop)
        for mode in ("direct", "build"):
            root = self.root / mode
            for experiment in ("off", "shadow", "reuse"):
                with self.subTest(mode=mode, experiment=experiment):
                    root.mkdir()
                    (root / "Makefile").write_text(source)
                    (root / "item.c").write_text("input")
                    self.invoke(root, mode, experiment)
                    self.graph_edit(root)
                    self.invoke(root, mode, experiment)
                    values.setdefault(mode, {})[experiment] = (root / "symbols").read_text()
                    shutil.rmtree(root)
        for modes in values.values():
            self.assertEqual(modes["off"], modes["reuse"])
            self.assertEqual(modes["off"], modes["shadow"])

    def test_wait_group_changes_active_rule_replacement_catalog(self):
        source = (".SUFFIXES:\n%.o: .WAIT\n%.o:\n\t@printf built > $@\n"
                  ".PHONY: all\nall: item.o\n")
        for root, invoke in self.cases(source):
            (root / "item.o").write_text("seed")
            invoke()
            self.graph_edit(root)
            invoke()
            self.assertEqual((root / "item.o").read_text(), "seed")
            (root / "Makefile").write_text((root / "Makefile").read_text().replace(
                "%.o: .WAIT", "%.o:"))
            (root / "item.o").unlink()
            invoke()
            self.assertEqual((root / "item.o").read_text(), "built")

    def test_corrupt_cache_and_explicit_disable_fall_back(self):
        source = ".SUFFIXES:\n.PHONY: all\nall: item.o\n%.o: %.c\n\t@cp $< $@\n"
        for root, invoke in self.cases(source):
            (root / "item.c").write_text("input")
            invoke()
            for cache in root.rglob(".kati_selection*"):
                cache.write_bytes(b"truncated-certificate")
            self.graph_edit(root)
            invoke()
            self.assertEqual((root / "item.o").read_text(), "input")
            self.graph_edit(root, "\n.PHONY: another\nanother: ;\n")
            counters, _ = invoke("--internal-disable-graph-optimization=selection_queries")
            self.assertEqual(counters.get("selection_hits", 0), 0)

    def test_selection_and_preparation_modes_survive_recursive_transport(self):
        for selection in ("shadow", "reuse"):
            for preparation in ("shadow", "reuse"):
                with self.subTest(selection=selection, preparation=preparation):
                    root = self.root / (selection + "-" + preparation)
                    (root / "child").mkdir(parents=True)
                    (root / "Makefile").write_text(
                        ".PHONY: all\nall:\n\t+@$(MAKE) -C child all\n")
                    (root / "child/Makefile").write_text(
                        ".PHONY: all\nall:\n\t@printf '%s' \"$$KATI_GRAPH_SETTINGS\" > settings\n")
                    self.invoke(root, "build", selection,
                                ("--internal-recipe-preparation=" + preparation,))
                    settings = (root / "child/settings").read_text()
                    self.assertIn(":selection=" + selection, settings)
                    self.assertIn(":preparation=" + preparation, settings)

    def test_recursive_transport_and_invalid_option(self):
        for experiment in ("shadow", "reuse"):
            root = self.root / experiment
            root.mkdir()
            (root / "child").mkdir()
            (root / "Makefile").write_text(".PHONY: all\nall:\n\t+@$(MAKE) -C child all\n")
            (root / "child/Makefile").write_text(
                ".PHONY: all\nall:\n\t@printf '%s' \"$$KATI_GRAPH_SETTINGS\" > settings\n")
            self.invoke(root, "build", experiment)
            self.assertIn("selection=" + experiment, (root / "child/settings").read_text())
        result = subprocess.run([str(BINARY), "--internal-selection-queries=invalid"],
                                cwd=self.root, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Invalid selection query mode", result.stdout)


if __name__ == "__main__":
    unittest.main()

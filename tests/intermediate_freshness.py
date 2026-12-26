#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Implicit intermediates, secondary expansion and inherited scopes."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


BINARY = Path(os.environ.get(
    "OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr"
)).resolve()


class IntermediateFreshness(unittest.TestCase):
    def build(self, root, jobs, fail=False, ninja=False, adopt=False):
        env = dict(os.environ)
        for name in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL"):
            env.pop(name, None)
        result = subprocess.run(
            [str(BINARY)] + (["--ninja"] if ninja else []) + (["--adopt-current"] if adopt else []) +
            ["-r", "-k", f"-j{jobs}", "all"], cwd=root, env=env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15)
        self.assertEqual(result.returncode != 0, fail, result.stdout)

    def prepare(self, root, order_command):
        (root / "out").mkdir()
        (root / "Makefile").write_text(
            "all: out/a_brk.c\n\t@echo all >> log\n"
            "out/%_brk.c: out/%.brk\n\t@echo parent >> log; cp $< $@\n"
            "out/%.brk: %.txt | out/.dir\n\t@echo intermediate >> log; cp $< $@\n"
            "%/.dir:\n\t@echo order >> log; " + order_command + "\n")
        (root / "a.txt").write_text("source")
        (root / "out/a_brk.c").write_text("current")
        os.utime(root / "a.txt", (1000000000, 1000000000))
        os.utime(root / "out/a_brk.c", (1000000100, 1000000100))

    def test_explicit_target_with_implicit_recipe_survives(self):
        for ninja in (False, True):
            with self.subTest(ninja=ninja), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                (root / "Makefile").write_text(
                    "all: a.final b.final\n%.final: %.mid\n\t@cp $< $@\n"
                    "%.mid: %.in\n\t@cp $< $@\na.mid: | ready\nready:\n\t@touch $@\n")
                for name in ("a.in", "b.in"):
                    (root / name).write_text(name)
                self.build(root, 4, ninja=ninja)
                self.assertEqual((root / "a.mid").read_text(), "a.in")
                self.assertFalse((root / "b.mid").exists())
                for name in ("a", "b"):
                    self.assertEqual((root / (name + ".final")).read_text(), name + ".in")

    def test_only_order_work_runs_until_source_changes(self):
        for jobs in (1, 8):
            with self.subTest(jobs=jobs), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                self.prepare(root, "test -d $(@D)")
                self.build(root, jobs)
                self.assertEqual((root / "log").read_text(), "order\nall\n")
                self.assertEqual((root / "out/a_brk.c").read_text(), "current")
                os.utime(root / "a.txt", (1000000200, 1000000200))
                self.build(root, jobs)
                self.assertEqual((root / "log").read_text(),
                                 "order\nall\norder\nintermediate\nparent\nall\n")
                self.assertEqual((root / "out/a_brk.c").read_text(), "source")
                self.assertFalse((root / "out/a.brk").exists())

    def test_ninja_adopts_current_parent_before_first_receipt(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self.prepare(root, "test -d $(@D)")
            self.build(root, 8, ninja=True, adopt=True)
            self.assertEqual((root / "log").read_text(), "order\nall\n")
            self.assertEqual((root / "out/a_brk.c").read_text(), "current")
            makefile = root / "Makefile"
            makefile.write_text(makefile.read_text().replace(
                "echo parent >> log; cp $< $@", "echo changed > $@"))
            self.build(root, 8, ninja=True, adopt=True)
            self.assertEqual((root / "out/a_brk.c").read_text(), "changed\n")
            self.assertIn("intermediate\n", (root / "log").read_text())

    def test_regeneration_keeps_unbuilt_dynamic_intermediate_current(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self.prepare(root, "test -d $(@D)")
            makefile = root / "Makefile"
            recipe = ("selected = action\naction = cp $< $@\n" +
                      makefile.read_text().replace(
                          "echo intermediate >> log; cp $< $@",
                          "echo intermediate >> log; $(call $(selected))"))
            for suffix in ("", "# regenerate\n"):
                makefile.write_text(recipe + suffix)
                self.build(root, 8, ninja=True, adopt=True)
                self.assertEqual((root / "out/a_brk.c").read_text(), "current")
            makefile.write_text(recipe.replace("action = cp $< $@",
                                               "action = echo changed > $@"))
            self.build(root, 8, ninja=True, adopt=True)
            self.assertEqual((root / "out/a_brk.c").read_text(), "changed\n")

    def test_literal_and_deferred_rules_share_inherited_scope(self):
        for ninja in (False, True):
            with self.subTest(ninja=ninja), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                (root / "shared.h").touch()
                (root / "extra.h").touch()
                (root / "Makefile").write_text(
                    ".SECONDEXPANSION:\n"
                    "all: INPUT = extra.h\n"
                    "all: via\n"
                    "via: shared.h out\n"
                    "shared.h:\n"
                    "out: shared.h shared.h\n"
                    "out: $$(INPUT)\n"
                    "\t@printf '%s\\n' '$^' '$+' '$(INPUT)' > $@\n")
                self.build(root, 8, ninja=ninja)
                # The recipe-bearing list comes first even when deferred.
                self.assertEqual((root / "out").read_text(),
                                 "extra.h shared.h\nextra.h shared.h shared.h\nextra.h\n")

    def test_order_failure_reaches_parent(self):
        for jobs in (1, 8):
            with self.subTest(jobs=jobs), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                self.prepare(root, "false")
                self.build(root, jobs, fail=True)
                self.assertEqual((root / "log").read_text(), "order\n")

    def test_shared_input_merges_only_missing_bindings_and_late_exports(self):
        # Equal-sized scopes can cover different names. Exercise both the
        # compact name index and the ordinary path when its capacity is hit.
        for size in (20, 300):
            for ninja in (False, True):
                with self.subTest(size=size, ninja=ninja), \
                        tempfile.TemporaryDirectory() as temp:
                    root = Path(temp)
                    parents = ("first", "second", "third", "last")
                    rules = ["all: " + " ".join(parents)]
                    for parent in parents:
                        rules.extend(f"{parent}: KEY{i} = {parent}"
                                     for i in range(size))
                        rules.append(f"{parent}: {parent}_only = {parent}")
                        rules.append(f"{parent}: shared")
                    rules += ["last: export KEY2 = final", "shared:",
                              "\t@echo $(KEY1) $(first_only) $(second_only) "
                              "$(third_only) $(last_only) $$KEY2 > $@"]
                    (root / "Makefile").write_text("\n".join(rules) + "\n")
                    self.build(root, 8, ninja=ninja)
                    self.assertEqual((root / "shared").read_text(),
                                     "first first second third last first\n")

    def test_first_pass_pattern_still_forms_implicit_chain(self):
        for jobs in (1, 8):
            with self.subTest(jobs=jobs), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                self.prepare(root, "test -d $(@D)")
                rules = (root / "Makefile").read_text()
                (root / "Makefile").write_text(
                    ".SECONDEXPANSION:\nEXTRA = other\n" +
                    rules.replace("out/%.brk\n", "out/%.brk $$(EXTRA)\n"))
                (root / "other").touch()
                os.utime(root / "other", (1000000000, 1000000000))
                self.build(root, jobs)
                self.assertEqual((root / "log").read_text(), "order\nall\n")
                os.utime(root / "other", (1000000200, 1000000200))
                self.build(root, jobs)
                self.assertEqual((root / "out/a_brk.c").read_text(), "source")
                self.assertFalse((root / "out/a.brk").exists())

    def test_shared_literal_prefix_keeps_fallback_and_branch_rules(self):
        for ninja in (False, True):
            with self.subTest(ninja=ninja), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                (root / "Makefile").write_text(
                    "all: tree/common/a.out tree/common/left/a.out "
                    "tree/common/right/a.out tree/common/leftover/a.out\n"
                    "tree/common/%.out: seed\n\t@echo common > $@\n"
                    "tree/common/left/%.out: seed\n\t@echo left > $@\n"
                    "tree/common/right/%.out: seed\n\t@echo right > $@\n")
                (root / "seed").touch()
                for name in ("left", "right", "leftover"):
                    (root / "tree/common" / name).mkdir(parents=True)
                self.build(root, 8, ninja=ninja)
                for name in ("", "left", "right", "leftover"):
                    target = root / "tree/common" / name / "a.out"
                    expected = name if name in ("left", "right") else "common"
                    self.assertEqual(target.read_text(), expected + "\n")


if __name__ == "__main__":
    unittest.main()

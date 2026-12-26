#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""BFD documentation stamp and VPATH freshness regressions."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()


class BfdFreshness(unittest.TestCase):
    def build(self, directory, ninja):
        # BFD ships timestamp-current documentation and release files.
        command = [str(BINARY)] + (["--ninja", "--adopt-current"] if ninja else []) + ["-j4", "all"]
        env = dict(os.environ)
        for name in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL"):
            env.pop(name, None)
        result = subprocess.run(command, cwd=directory, env=env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_precious_pattern_long_paths(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            directory = "long_path_" * 14
            (root / directory).mkdir()
            (root / "Makefile").write_text(
                f".PRECIOUS: {directory}/%.out\n"
                f"all: {directory}/a.out {directory}/b.out\n"
                f"{directory}/%.out: %.in\n\t@cp $< $@\n")
            for stem in ("a", "b"):
                (root / f"{stem}.in").write_text(stem)
            self.build(root, True)
            for stem in ("a", "b"):
                self.assertEqual((root / directory / f"{stem}.out").read_text(), stem)

    def test_precious_matches_selected_implicit_rule(self):
        # GNU Make protects the selected rule's target pattern. A different
        # pattern that happens to match the same file name has no effect.
        for ninja in (False, True):
            for pattern in ("doc/%.stamp", "%.stamp"):
                with self.subTest(ninja=ninja, pattern=pattern), \
                        tempfile.TemporaryDirectory() as temp:
                    root = Path(temp)
                    (root / "doc").mkdir()
                    (root / "example.c").write_text("input\n")
                    (root / "released").touch()
                    makefile = root / "Makefile"
                    makefile.write_text(
                        f".PRECIOUS: {pattern}\n"
                        "all: doc/example.texi released\n"
                        "released: ; @false\n"
                        "doc/%.texi: doc/%.stamp\n\t@cp $< $@\n"
                        "doc/%.stamp: %.c\n\t@cp $< $@\n")
                    self.build(root, ninja)
                    self.assertEqual((root / "doc/example.texi").read_text(), "input\n")
                    self.assertEqual((root / "doc/example.stamp").exists(),
                                     pattern == "doc/%.stamp")
                    # On regeneration the stamp can already be installed.
                    # Losing an intermediate freshness check must not
                    # invalidate unrelated recipes such as Makefile.in.
                    if pattern == "%.stamp":
                        (root / "doc/example.stamp").touch()
                    makefile.write_text(makefile.read_text() + "# regenerate\n")
                    self.build(root, ninja)
                    if pattern != "doc/%.stamp":
                        continue
                    # A precious pattern still denotes an intermediate. If it
                    # goes missing, a current consumer does not need it back.
                    (root / "doc/example.stamp").unlink()
                    os.utime(root / "example.c", (1000000000, 1000000000))
                    self.build(root, ninja)
                    self.assertFalse((root / "doc/example.stamp").exists())

    def test_vpath_noop_keeps_source_link_and_parent_current(self):
        for ninja in (False, True):
            for recursive in (False, True):
                with self.subTest(ninja=ninja, recursive=recursive), \
                        tempfile.TemporaryDirectory() as temp:
                    root = Path(temp)
                    (root / "doc").mkdir()
                    (root / "src/doc").mkdir(parents=True)
                    link = root / "doc/example.texi"
                    source = root / "src/doc/example.texi"
                    stamp = root / "doc/example.stamp"
                    for index, path in enumerate((source, root / "src/example.c",
                                                  stamp, root / "all")):
                        path.write_text("original\n")
                        timestamp = 1000000000 + index * 100
                        os.utime(path, (timestamp, timestamp))
                    # The stamp recipe can also create the link after rule
                    # selection, as BFD's documentation generator does.
                    if recursive:
                        os.utime(stamp, (999999900, 999999900))
                    else:
                        link.symlink_to("../src/doc/example.texi")
                    if recursive:
                        (root / "Makefile").write_text(
                            ".PHONY: all\nall:\n\t+@$(MAKE) -f Child all\n")
                    (root / ("Child" if recursive else "Makefile")).write_text(
                        "VPATH = src\n"
                        ".PRECIOUS: doc/%.stamp\n"
                        "all: doc/example.texi\n\t@echo rebuilt >> $@\n"
                        "doc/%.texi: doc/%.stamp ; @true\n"
                        "doc/%.stamp: %.c\n"
                        "\t@ln -s ../src/doc/example.texi doc/example.texi\n"
                        "\t@touch $@\n")
                    for _ in range(2):
                        self.build(root, ninja)
                        self.assertTrue(link.is_symlink())
                        self.assertTrue(link.samefile(source))
                        self.assertEqual((root / "all").read_text(), "original\n")


if __name__ == "__main__":
    unittest.main()

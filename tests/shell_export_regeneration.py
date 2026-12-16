#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Shell export boundaries and ordered regeneration effects, without an oracle."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from graph_features import graph_flags


BINARY = Path(os.environ.get(
    "OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()
MODES = ("direct", "build-off", "build-default", "build-features",
         "launcher", "raw")


class ShellExportRegeneration(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def invoke(self, root, mode, extra_environment=None):
        common = [str(BINARY), "-f", "Makefile", "all"]
        if mode.startswith("build-"):
            commands = [[str(BINARY), "build", *graph_flags(mode.removeprefix("build-")),
                         "-f", "Makefile", "all"]]
        elif mode == "direct":
            commands = [common]
        else:
            commands = [common[:1] + ["--ninja", "--regen"] + common[1:],
                        ["sh", "ninja.sh"] if mode == "launcher" else ["ninja"]]
        environment = dict(os.environ)
        environment.pop("LABEL", None)
        environment.update(extra_environment or {})
        for command in commands:
            result = subprocess.run(command, cwd=root, env=environment,
                                    text=True, capture_output=True, timeout=20)
            self.assertEqual(result.returncode, 0,
                             str(command) + "\n" + result.stdout + result.stderr)

    def contexts(self):
        for mode in MODES:
            root = self.root / mode
            root.mkdir()
            yield root, mode

    def test_ordered_goals_survive_clean_and_dirty_regeneration(self):
        makefile = self.root / "Makefile"
        command = [str(BINARY), "--ninja", "--regen", "./second", "first"]
        for marker in ("one", "two"):
            makefile.write_text(
                ".PHONY: first second\nfirst:\n\t@:\nsecond:\n"
                f"\t@printf '%s' '{marker} $(MAKECMDGOALS)' > result\n")
            subprocess.run(command, cwd=self.root, check=True)
            graph = (self.root / "build.ninja").resolve(strict=True)
            subprocess.run(command, cwd=self.root, check=True)
            self.assertEqual((self.root / "build.ninja").resolve(strict=True), graph)
            subprocess.run(["sh", "./ninja.sh"], cwd=self.root, check=True)
            self.assertEqual((self.root / "result").read_text(),
                             f"{marker} second first")

    def test_path_presence_is_part_of_the_stamp(self):
        (self.root / "Makefile").write_text("all:\n\t@:\n")
        command = [str(BINARY), "--ninja", "--regen", "-f", "Makefile", "all"]
        previous = None
        for path in (None, "", None, "/usr/bin"):
            environment = {} if path is None else {"PATH": path}
            for repeat in range(2):
                result = subprocess.run(command, cwd=self.root, env=environment,
                                        text=True, capture_output=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stderr)
                current = (self.root / "build.ninja").resolve(strict=True)
                if repeat:
                    self.assertEqual(current, previous)
                else:
                    self.assertNotEqual(current, previous)
                previous = current

    def test_exported_value_is_preserved_by_validation(self):
        for root, mode in self.contexts():
            (root / "Makefile").write_text(
                "export LABEL := hello\n"
                "X := $(shell printf '%s' \"$$LABEL\")\n"
                "unexport LABEL\nall: out\nout:\n\t@printf '%s' '$(X)' > $@\n")
            for repeat in range(3):
                self.invoke(root, mode)
                self.assertEqual((root / "out").read_text(), "hello")
                if repeat == 0:
                    timestamp = (root / "out").stat().st_mtime_ns
                else:
                    self.assertEqual((root / "out").stat().st_mtime_ns, timestamp)

    def test_nested_shell_export_is_revalidated_once(self):
        for root, mode in self.contexts():
            (root / "label").write_text("first")
            (root / "Makefile").write_text(
                "export LABEL = $(shell printf 'export\\n' >> effects; cat label)\n"
                "X := $(shell printf '%s' \"$$LABEL\")\n"
                "unexport LABEL\n.PHONY: all\nall:\n\t@printf '%s' '$(X)' > out\n")
            for repeat, value in enumerate(("first", "second", "second"), 1):
                (root / "label").write_text(value)
                self.invoke(root, mode)
                self.assertEqual((root / "out").read_text(), value)
                self.assertEqual((root / "effects").read_text().splitlines(),
                                 ["export"] * repeat)

    def test_explicit_unset_is_preserved_by_validation(self):
        for root, mode in self.contexts():
            (root / "Makefile").write_text(
                "unexport LABEL\n"
                "X := $(shell printf '%s' \"$${LABEL-absent}\")\n"
                "all: out\nout:\n\t@printf '%s' '$(X)' > $@\n")
            for repeat in range(3):
                self.invoke(root, mode, {"LABEL": "caller"})
                self.assertEqual((root / "out").read_text(), "absent")

    def test_file_append_in_export_is_not_replayed_twice(self):
        for root, mode in self.contexts():
            (root / "state").write_text("first")
            (root / "Makefile").write_text(
                "export LABEL = $(file >>effects,export)hello\n"
                "X := $(shell printf '%s:' \"$$LABEL\"; cat state)\n"
                "unexport LABEL\n.PHONY: all\nall:\n\t@printf '%s' '$(X)' > out\n")
            for repeat, value in enumerate(("first", "second", "second"), 1):
                (root / "state").write_text(value)
                self.invoke(root, mode)
                self.assertEqual((root / "out").read_text(), "hello:" + value)
                self.assertEqual((root / "effects").read_text().splitlines(),
                                 ["export"] * repeat)

    def test_wildcard_change_precedes_shell_effects(self):
        for root, mode in self.contexts():
            (root / "Makefile").write_text(
                "export LABEL = $(if $(wildcard selected),new,old)\n"
                "X := $(shell printf '%s\\n' \"$$LABEL\" >> effects; "
                "printf '%s' \"$$LABEL\")\n"
                "unexport LABEL\n.PHONY: all\nall:\n\t@printf '%s' '$(X)' > out\n")
            self.invoke(root, mode)
            self.assertEqual((root / "out").read_text(), "old")
            (root / "selected").touch()
            self.invoke(root, mode)
            self.assertEqual((root / "out").read_text(), "new")
            self.assertEqual((root / "effects").read_text().splitlines(), ["old", "new"])

    def test_native_find_still_expands_exports(self):
        for root, mode in self.contexts():
            (root / "input.source").touch()
            (root / "Makefile").write_text(
                "export LABEL = $(file >>effects,export)hello\n"
                "X := $(shell find . -name '*.source')\n"
                "unexport LABEL\nall: out\nout:\n\t@printf '%s' '$(X)' > $@\n")
            for repeat in range(1, 4):
                self.invoke(root, mode)
                self.assertEqual((root / "out").read_text(), "./input.source")
                self.assertEqual((root / "effects").read_text().splitlines(),
                                 ["export"] * repeat)

    def test_wildcard_after_shell_effect_uses_current_result(self):
        for root, mode in self.contexts():
            for assignment in ("=", ":="):
                directory = root / ("recursive" if assignment == "=" else "simple")
                directory.mkdir()
                (directory / "Makefile").write_text(
                    "X := $(shell if test -f trigger; then touch selected; fi)\n"
                    "export LABEL " + assignment +
                    " $(if $(wildcard selected),new,old)\n"
                    "Y := $(shell printf '%s\\n' \"$$LABEL\" >> effects; "
                    "printf '%s' \"$$LABEL\")\n"
                    "unexport LABEL\n.PHONY: all\nall:\n"
                    "\t@printf '%s' '$(Y)' > out\n")
                self.invoke(directory, mode)
                (directory / "trigger").touch()
                self.invoke(directory, mode)
                self.assertEqual((directory / "out").read_text(), "new")
                self.assertEqual((directory / "effects").read_text().splitlines(),
                                 ["old", "new"])

    def test_unrecorded_file_write_discards_validated_shell_prefix(self):
        for root, mode in self.contexts():
            (root / "Makefile").write_text(
                "$(KATI_file_no_rerun >state,new)\n"
                "X := $(shell printf x >> effects; cat state)\n"
                ".PHONY: all\nall:\n\t@printf '%s' '$(X)' > out\n")
            self.invoke(root, mode)
            (root / "state").write_text("old\n")
            self.invoke(root, mode)
            self.assertEqual((root / "out").read_text(), "new")
            self.assertEqual((root / "effects").read_text(), "xx")

    def test_validated_queries_keep_their_original_prefix_state(self):
        for root, mode in self.contexts():
            for name, expression in (
                    ("file", "$(file <state)"),
                    ("glob", "$(wildcard selected)"),
                    ("find", "$(shell find selected -name selected)"),
                    ("realpath", "$(realpath selected)")):
                directory = root / name
                directory.mkdir()
                (directory / "state").write_text("one")
                (directory / "selected").touch()
                (directory / "switch").write_text("first")
                (directory / "Makefile").write_text(
                    "A := " + expression + "\n"
                    "X := $(shell if test -f trigger; then "
                    "printf two > state; rm -f selected; fi)\n"
                    "Z := $(shell cat switch)\n"
                    ".PHONY: all\nall:\n\t@printf '%s' '$(A)|$(Z)' > out\n")
                expected = ("one" if name == "file" else
                            str(directory / "selected") if name == "realpath" else
                            "selected")
                self.invoke(directory, mode)
                self.assertEqual((directory / "out").read_text(), expected + "|first")
                (directory / "trigger").touch()
                (directory / "switch").write_text("second")
                self.invoke(directory, mode)
                self.assertEqual((directory / "out").read_text(), expected + "|second")
                self.assertEqual((directory / "state").read_text(), "two")
                self.assertFalse((directory / "selected").exists())
                self.invoke(directory, mode)
                self.assertEqual((directory / "out").read_text(),
                                 ("two" if name == "file" else "") + "|second")

    def test_file_read_after_shell_checks_identity_even_with_old_mtime(self):
        for root, mode in self.contexts():
            (root / "state").write_text("old")
            (root / "reference").write_text("timestamp")
            stamp = (root / "reference").stat()
            os.utime(root / "state", ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            (root / "Makefile").write_text(
                "X := $(shell if test -f trigger; then printf new > state; "
                "touch -r reference state; fi)\n"
                "export LABEL := $(file <state)\n"
                "Y := $(shell printf '%s\\n' \"$$LABEL\" >> effects)\n"
                "unexport LABEL\n.PHONY: all\nall:\n\t@:\n")
            self.invoke(root, mode)
            (root / "trigger").touch()
            self.invoke(root, mode)
            self.assertEqual((root / "effects").read_text().splitlines(), ["old", "new"])

    def test_exported_realpath_revalidates_creation(self):
        for root, mode in self.contexts():
            (root / "Makefile").write_text(
                "export LABEL = $(realpath selected)\n"
                "X := $(shell printf '%s' \"$$LABEL\")\n"
                "unexport LABEL\n.PHONY: all\nall:\n\t@printf '%s' '$(X)' > out\n")
            self.invoke(root, mode)
            self.assertEqual((root / "out").read_text(), "")
            (root / "selected").touch()
            self.invoke(root, mode)
            self.assertEqual((root / "out").read_text(), str(root / "selected"))

    def test_identical_commands_keep_distinct_export_environments(self):
        for root, mode in self.contexts():
            (root / "state").write_text("first")
            (root / "Makefile").write_text(
                "export LABEL := one\n"
                "X := $(shell printf '%s:' \"$$LABEL\"; cat state)\n"
                "export LABEL := two\n"
                "Y := $(shell printf '%s:' \"$$LABEL\"; cat state)\n"
                "unexport LABEL\n.PHONY: all\nall:\n"
                "\t@printf '%s' '$(X)|$(Y)' > out\n")
            for value in ("first", "second", "second"):
                (root / "state").write_text(value)
                self.invoke(root, mode)
                self.assertEqual((root / "out").read_text(),
                                 "one:" + value + "|two:" + value)


if __name__ == "__main__":
    unittest.main()

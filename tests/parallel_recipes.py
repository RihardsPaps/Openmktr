#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Check direct jobserver startup and deferred Ninja recipe concurrency."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from graph_features import graph_flags


BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class ParallelRecipes(unittest.TestCase):
    def test_direct_jobserver_waits_for_a_process(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            temp = root / "temp"
            temp.mkdir()
            env = {k: v for k, v in os.environ.items() if not k.startswith("KATI_")}
            env["TMPDIR"] = str(temp)
            (root / "current").touch()
            (root / "Makefile").write_text(
                "all: current\ncurrent:\n\t@exit 1\n"
                "run:\n"
                "\t@echo '$(shell test -p \"$$KATI_JOBSERVER_FIFO\" && "
                "echo \"$$KATI_JOBSERVER_FIFO\")' > during-expansion\n"
                "\t@test -p \"$$KATI_JOBSERVER_FIFO\" && "
                "echo \"$$KATI_JOBSERVER_FIFO\" > during-recipe\n")
            os.utime(temp, (1, 1))
            for goal in ("all", "run"):
                # Explicit parallel job counts publish GNU jobserver credentials
                # during evaluation. Automatic jobs can defer creation on a no-op.
                args = [BINARY, goal] if goal == "all" else [BINARY, "-j4", goal]
                result = subprocess.run(args, cwd=root, env=env,
                                        capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stderr)
                if goal == "all":
                    # Even removing a transient FIFO would modify this directory.
                    self.assertEqual(temp.stat().st_mtime_ns, 1_000_000_000)
            fifo = (root / "during-expansion").read_text().strip()
            self.assertTrue(fifo)
            self.assertEqual((root / "during-recipe").read_text().strip(), fifo)
            self.assertFalse(Path(fifo).exists())

    def build(self, profile, recipe, compiler):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "seed").touch()
            (root / "mode").write_text("RUN")
            (root / "clang++-18").write_text("#!/bin/sh\n" + compiler)
            (root / "clang++-18").chmod(0o755)
            (root / "child.mk").write_text(
                ".PHONY: all\nall:\n\t@mkdir active && sleep .1 && rmdir active && echo ok >> visits\n")
            (root / "Makefile").write_text(
                f"export CHILD := {BINARY}\nMODE = $(file <mode)\nRUN = {recipe}\n"
                ".PHONY: all a b\nall: a b\na b: seed\n\t@$($(MODE))\n")
            result = subprocess.run(
                [BINARY, "--ninja", "-j2", *graph_flags(profile), "all"],
                cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertEqual((root / "visits").read_text(), "ok\nok\n")

    def test_compile_with_shell_paths_overlaps(self):
        # Each compiler must see the other start before it can complete.
        compiler = """for output do :; done
touch "$output"
i=0
until test -e obj/a && test -e obj/b; do
    i=$((i + 1))
    test "$i" -lt 100 || exit 1
    sleep .02
done
echo ok >> visits
"""
        for profile in ("default", "features"):
            with self.subTest(profile=profile):
                self.build(profile, r'S=. && W=$$S/obj && mkdir -p $$W && cd $$S && '
                           r'CCACHE_CPP2=1 ./clang++-18 -DNAME="\"foo\"" -c $$S/input -o $$W/$@',
                           compiler)

    def test_indirect_child_stays_serial(self):
        for profile in ("default", "features"):
            for recipe in ("env $$CHILD -f child.mk all",
                           "./clang++-18 -c input && $$CHILD -f child.mk all",
                           "./clang++-18 -c input -DVALUE=$$($$CHILD -f child.mk all)"):
                with self.subTest(profile=profile, recipe=recipe):
                    self.build(profile, recipe, "exit 0\n")


class PackedInputs(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        inputs = [f"src{i}" for i in range(12)]
        for name in inputs + ["a", "b"]:
            (self.root / name).touch()
            stamp = 100 if name in inputs else 200
            os.utime(self.root / name, (stamp, stamp))
        (self.root / "Makefile").write_text(
            ".PHONY: all\nall: a b\na b: " + " ".join(inputs) +
            "\n\t@echo $@ >> visits && touch $@\n")
        self.run_command(BINARY, "--emit-ninja=.", "--no-cache", "--adopt-current", "-j2", "all")
        self.descriptors = list((self.root / ".kati-inputs").glob("inputs.packed-*"))
        self.assertEqual(len(self.descriptors), 2)
        self.assertEqual(len({os.readlink(d).split(":")[1] for d in self.descriptors}), 1)

    def run_command(self, *args):
        result = subprocess.run(args, cwd=self.root, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_prebuilt_then_newer_input(self):
        self.run_command("ninja", "-j2")
        self.assertFalse((self.root / "visits").exists())
        os.utime(self.root / "src11", (300, 300))
        self.run_command("ninja", "-j2")
        self.assertCountEqual((self.root / "visits").read_text().splitlines(), ["a", "b"])

    def test_missing_descriptor_only_invalidates_its_output(self):
        self.descriptors[0].unlink()
        self.run_command("ninja", "-j2")
        self.assertEqual(len((self.root / "visits").read_text().splitlines()), 1)

    def test_corrupt_record_and_regeneration(self):
        descriptor = self.descriptors[0]
        _, name, offset, size = os.readlink(descriptor).split(":")
        pack = descriptor.parent / name
        pack.chmod(0o600)
        with pack.open("r+b") as stream:
            # Substitute a different existing prerequisite. Only the digest
            # check can distinguish this from the original current input.
            stream.seek(int(offset) + int(size) - 1)
            stream.write(b"0")
        self.run_command("ninja", "-j2")
        self.assertEqual(len((self.root / "visits").read_text().splitlines()), 1)
        self.run_command(BINARY, "--emit-ninja=.", "--no-cache", "--adopt-current", "-j2", "all")
        self.assertIn(descriptor.name + ".1", (self.root / "build.ninja").read_text())
        self.run_command("ninja", "-j2")
        self.assertEqual(len((self.root / "visits").read_text().splitlines()), 1)


if __name__ == "__main__":
    unittest.main()

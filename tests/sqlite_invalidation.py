#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Check Ninja invalidation for SQLite-style computed link flags."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


BINARY = Path(os.environ.get(
    "OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr"
)).resolve()


class ComputedFlags(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        (self.root / "source").write_text("input")

    def build(self, session):
        result = subprocess.run(
            [str(BINARY), "--ninja", "all"], cwd=self.root,
            env=dict(os.environ, WSL_INTEROP=session),
            capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return (self.root / ".openmktr/ninja/build.ninja").resolve(strict=True)

    def test_link_command_tracks_selected_flags(self):
        (self.root / "Makefile").write_text(
            "include config.mk\n"
            "flags.1 = $(BASE)\nflags.0 = other\n"
            "static := 0\nextra.0 =\nextra.1 = static\n"
            "all: cli\ncli: source\n"
            "\t@echo $(flags.$(MODE)) $(extra.$(static)) > $@; echo link >> log\n")
        config = self.root / "config.mk"
        config.write_text("MODE = 1\nBASE = default\n")
        graph = self.build("first")
        commands = graph.read_bytes()
        self.assertEqual(self.build("first"), graph)
        self.assertEqual(self.build("second").read_bytes(), commands)
        self.assertEqual((self.root / "log").read_text(), "link\n")
        cli = self.root / "cli"
        self.assertEqual(cli.read_text(), "default\n")
        config.write_text("MODE = 1\nBASE = changed\n")
        self.build("second")
        self.assertEqual(cli.read_text(), "changed\n")
        config.write_text("MODE = 0\nBASE = changed\n")
        self.build("second")
        self.assertEqual(cli.read_text(), "other\n")

    def test_explicit_environment_read(self):
        for read in ("$(WSL_INTEROP)", "$$WSL_INTEROP"):
            with self.subTest(read=read):
                (self.root / "Makefile").write_text(
                    "MODE = 1\nflags.1 = " + read + "\n"
                    "all: cli\ncli: source\n"
                    "\t@echo $(flags.$(MODE)) > $@\n")
                for session in ("first", "second"):
                    self.build(session)
                    self.assertEqual((self.root / "cli").read_text(), session + "\n")

    def test_monitor_without_daemon_uses_small_stamp_probe(self):
        # Statistics force generator isolation. Observe the supervisor's forks
        # directly instead of testing elapsed times or matching child output.
        observer = self.root / "observer.so"
        subprocess.run(
            ["clang", "-shared", "-fPIC", "-fuse-ld=lld", "-x", "c", "-",
             "-ldl", "-o", observer], input=r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
pid_t fork(void) {
    pid_t (*next)(void) = dlsym(RTLD_NEXT, "fork");
    fprintf(stderr, "fork by %ld\n", (long)getpid());
    return next();
}
""", text=True, check=True)
        makefile = self.root / "Makefile"
        makefile.write_text("cli: source\n\t@echo first > $@\n")

        def build(expected, forked):
            with subprocess.Popen(
                [BINARY, "--ninja", "--internal-enable-graph-optimization=monitor", "cli"],
                cwd=self.root, env=dict(os.environ, LD_PRELOAD=str(observer)),
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            ) as child:
                output, _ = child.communicate(timeout=20)
                self.assertEqual(child.returncode, 0, output)
                self.assertEqual(f"fork by {child.pid}" in output.splitlines(),
                                 forked, output)
            self.assertEqual((self.root / "cli").read_text().strip(), expected)

        build("first", True)
        build("first", False)
        makefile.write_text("cli: source\n\t@echo updated > $@\n")
        build("updated", True)
        build("updated", False)

    def test_generation_session_revalidates_once_before_launch(self):
        # A forked generator needs its own parsed flags and the original
        # working directory. A failed refresh must never run the old graph.
        makefile = self.root / "Makefile"
        makefile.write_text(
            "MODE := $(shell echo checked >> checks; cat source)\n"
            "flags.input = first\nflags.changed = second\n"
            "all: cli\ncli: source\n"
            "\t@echo $(flags.$(MODE)) $(OPTIONS) > $@\n")
        args = [str(BINARY), "--ninja", "-C", self.root.name, "-j4",
                "OPTIONS+=once", "all"]

        def run():
            return subprocess.run(args, cwd=self.root.parent, capture_output=True,
                                  text=True, timeout=20)

        cli = self.root / "cli"
        for index, expected in enumerate(("first", "first", "second"), 1):
            if expected == "second":
                (self.root / "source").write_text("changed")
            result = run()
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(cli.read_text(), expected + " once\n")
            self.assertEqual((self.root / "checks").read_text(), "checked\n" * index)
        cli.unlink()
        makefile.write_text("$(error invalid configuration)\n")
        result = run()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid configuration", result.stderr)
        self.assertFalse(cli.exists())

    def test_simple_stamp_checks_arguments_environment_and_missing_output(self):
        (self.root / "Makefile").write_text(
            "all: cli\ncli: source\n"
            "\t@printf '%s' '$(MODE) $(WSL_INTEROP)' > $@\n")
        cli = self.root / "cli"

        def check(mode, session):
            result = subprocess.run(
                [str(BINARY), "--ninja", "-C", self.root.name, "-j4",
                 "MODE=" + mode, "all"], cwd=self.root.parent,
                env=dict(os.environ, WSL_INTEROP=session, KATI_JOBS="2"),
                capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(cli.read_text(), mode + " " + session)
            return (self.root / ".openmktr/ninja/build.ninja").resolve(strict=True)

        original = check("a b", "one")
        self.assertEqual(check("a b", "one"), original)
        cli.unlink()
        self.assertEqual(check("a b", "one"), original)
        check("a b", "two")
        check("c", "two")

    def test_supervised_freshness_adopts_then_checks_identity_and_inputs(self):
        for count in (2, 11):
            with self.subTest(count=count), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                inputs = [root / f"in{i}" for i in range(count)]
                for path in inputs:
                    path.touch()
                    os.utime(path, (100, 100))
                output = root / "out"
                output.write_text("adopted")
                os.utime(output, (200, 200))
                makefile = root / "Makefile"

                def check(value, expected):
                    makefile.write_text(
                        "out: " + " ".join(p.name for p in inputs) +
                        "\n\t@printf '%s' '" + value + "' > out\n")
                    result = subprocess.run(
                        [str(BINARY), "--ninja", "--adopt-current", "-j4", "out"], cwd=root,
                        capture_output=True, text=True, timeout=20)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual(output.read_text(), expected)

                check("one", "adopted")
                check("two", "two")
                output.write_text("retained")
                os.utime(output, (200, 200))
                check("two", "retained")
                os.utime(inputs[-1], ns=(200000000001, 200000000001))
                check("two", "two")

    def test_generated_input_is_read_after_its_producer(self):
        for definitions, expected in (
                ("MODE = $(shell cat generated)\nflags.1 = ready\n", "ready"),
                ("MODE = 1\nflags.1 = $(shell cat generated)\n", "1")):
            with self.subTest(definitions=definitions):
                (self.root / "Makefile").write_text(
                    definitions + "all: cli\ncli: generated\n"
                    "\t@echo $(flags.$(MODE)) > $@\n"
                    "generated: source\n\t@echo 1 > $@\n")
                self.build("first")
                self.assertEqual((self.root / "cli").read_text(), expected + "\n")
                (self.root / "cli").unlink()
                (self.root / "generated").unlink()


if __name__ == "__main__":
    unittest.main()

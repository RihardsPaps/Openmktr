#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Incremental builds across changes in inputs, execution modes and phases."""

from itertools import product
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
OMKTR = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()
MODES = ((), ("--ninja",), ("--emit-ninja=graph",))
PROGRAM = '#include <stdio.h>\nint main(void){printf("%d\\n", VALUE);}\n'
OBJ = 'app: main.o\n\t@clang main.o -o app\nmain.o: main.c\n\t@clang -c main.c -o main.o\n'


class IncrementalBuilds(unittest.TestCase):
    maxDiff = 500

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="omktr-incremental-")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.tree("")

    def tree(self, source, code=None):
        self.root = Path(tempfile.mkdtemp(dir=self.base))
        (self.root / "Makefile").write_text(source)
        if code is not None:
            (self.root / "main.c").write_text(code)

    def invoke(self, *args, exe=OMKTR, env=None, ok=True):
        result = subprocess.run(
            [exe, *args], cwd=self.root, env={**os.environ, **(env or {})},
            text=True, capture_output=True, timeout=20,
        )
        if ok:
            self.assertEqual(result.returncode, 0, (args, result.stdout, result.stderr))
        else:
            self.assertNotEqual(result.returncode, 0, args)
        return result.stdout.strip()

    def build(self, mode, *args, env=None):
        self.invoke(*mode, *args, env=env)
        if mode == MODES[2]:
            self.invoke("graph/ninja.sh", "-j4", exe="sh", env=env)

    def test_shell_assignment_repeats(self):
        for inherited in (False, True):
            with self.subTest(inherited=inherited):
                self.tree("out: input\n\t@cp input out\n")
                for value in ("one", "two"):
                    (self.root / "latest").write_text(value)
                    if inherited:
                        self.invoke("out", env={"MAKEFLAGS": r" -- X!=cp\ latest\ input"})
                    else:
                        self.invoke("X!=cp latest input", "out")
                    self.assertEqual((self.root / "out").read_text(), value)

    def test_jobserver_path_with_spaces(self):
        self.tree("all:\n\t@$(MAKE) -f child sub\n")
        (self.root / "child").write_text("sub:\n\t@touch ran\n")
        tmp = self.root / "temp space"
        tmp.mkdir()
        for args in [("-j4",), ()]:
            with self.subTest(args=args):
                self.invoke(*args, "all", env={"TMPDIR": str(tmp)})
                self.assertTrue((self.root / "ran").exists(), "submake skipped its recipe")
                (self.root / "ran").unlink()

    def test_missing_intermediate_on_relink(self):
        for jobs, option in product(("-j1", "-j4"), ("LDFLAGS=-s", "--no-cache")):
            with self.subTest(jobs=jobs, option=option):
                self.tree(".INTERMEDIATE: main.o\n" + OBJ.replace("clang main.o", "clang $(LDFLAGS) main.o"),
                          "int main(void){return 0;}\n")
                self.invoke(jobs, "app")
                self.assertFalse((self.root / "main.o").exists())
                app = self.root / "app"
                built = app.stat().st_mtime_ns
                self.invoke(jobs, "app")
                self.assertEqual(app.stat().st_mtime_ns, built)
                self.invoke(jobs, option, "app")
                self.assertNotEqual(app.stat().st_mtime_ns, built)
                self.assertFalse((self.root / "main.o").exists())

    def test_switch_back_to_ninja(self):
        for mode in MODES[1:]:
            with self.subTest(mode=mode):
                self.tree("app: main.c\n\t@clang -DVALUE=$(VALUE) main.c -o app\n", PROGRAM)
                for selected, value in [(mode, "1"), ((), "2"), (mode, "1")]:
                    self.build(selected, "VALUE=" + value, "app")
                    self.assertEqual(self.invoke(exe="./app"), value)
                built = (self.root / "app").stat().st_mtime_ns
                self.build(mode, "VALUE=1", "app")
                self.assertEqual((self.root / "app").stat().st_mtime_ns, built)

    def test_new_depfile_does_not_relink(self):
        self.tree("app: main.o\n\t@clang main.o -o app\n"
                  "main.o: main.c\n\t@sh -c 'clang -MMD -MF main.d -c main.c -o main.o'\n"
                  "-include main.d\n", '#include "config.h"\n' + PROGRAM)
        header = self.root / "config.h"
        header.write_text("#define VALUE 1\n")
        self.build(MODES[2], "app")
        self.assertTrue((self.root / "main.d").is_file())
        built = (self.root / "app").stat().st_mtime_ns
        self.build(MODES[2], "app")
        self.assertEqual((self.root / "app").stat().st_mtime_ns, built)
        header.write_text("#define VALUE 2\n")
        self.build(MODES[2], "app")
        self.assertEqual(self.invoke(exe="./app"), "2")

    def test_portage_header_between_phases(self):
        prefix = self.base / "prefix"
        (prefix / "bin").mkdir(parents=True)
        (prefix / "bin/omktr").symlink_to(OMKTR)
        wrapper = prefix / "libexec/openmktr/omktr-portage"
        wrapper.parent.mkdir(parents=True)
        shutil.copy2(ROOT / "packaging/gentoo/omktr-portage", wrapper)
        wrapper.chmod(0o755)
        for flags in ("-c", "-c -MMD -MF main.d"):
            with self.subTest(flags=flags):
                self.tree(OBJ.replace("-c", flags) + "check: app\n\t@./app\n",
                          '#include "config.h"\n' + PROGRAM)
                self.check_portage(wrapper)

    def check_portage(self, wrapper):
        env = dict(OMKTR_PORTAGE_MODE="ninja", OMKTR_WORKSPACE_BUILD=str(self.root))
        header = self.root / "config.h"
        header.write_text("#define VALUE 1\n")
        self.invoke("app", exe=wrapper, env=dict(env, EBUILD_PHASE="compile"))
        self.assertEqual(self.invoke(exe="./app"), "1")
        built = (self.root / "main.o").stat().st_mtime_ns
        self.assertEqual(self.invoke("check", exe=wrapper, env=dict(env, EBUILD_PHASE="test")), "1")
        self.assertEqual((self.root / "main.o").stat().st_mtime_ns, built)
        header.write_text("#define VALUE 2\n")
        self.assertEqual(self.invoke("check", exe=wrapper, env=dict(env, EBUILD_PHASE="test")), "2")
        self.invoke("-B", "app", exe=wrapper, env=dict(env, EBUILD_PHASE="compile"))
        self.invoke("--cache-clear")
        (self.root / "main.o").write_bytes(b"replaced")
        self.assertEqual(self.invoke("check", exe=wrapper, env=dict(env, EBUILD_PHASE="install")), "2")

    def test_rejected_context_switch(self):
        for name in ("good", "bad"):
            (self.root / name).mkdir()
            (self.root / name / "Makefile").write_text("all:\n\t@echo okay\n")
        os.mkfifo(self.root / "bad/log")
        args = ("--workspace", "run", "--root", "cache", "--name", "sample")
        self.invoke(*args, "--context", "good", "--source", "good")
        self.invoke(*args, "--context", "bad", "--source", "bad", ok=False)
        index = next((self.root / "cache").glob("*/index.json"))
        with self.subTest(check="active context"):
            self.assertEqual(json.loads(index.read_text())["context"], "good")
        with self.subTest(check="next run"):
            self.invoke(*args)
        self.invoke(*args, "--context", "good")

    def test_multiple_wait_lists(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                # c must not wait for b. Combining the lists creates a cycle.
                self.tree("all:: a .WAIT b\nall:: c .WAIT d\na: c\n\t@sleep 0.3; touch a\n"
                          "b:\n\t@test -f a && touch b\nc:\n\t@touch c\nd:\n\t@test -f c && touch d\n")
                self.build(mode, "-j4", "all")

    def test_inherited_header_path(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.tree(OBJ, "#include <config.h>\n" + PROGRAM)
                for name in ("1", "2"):
                    (self.root / name).mkdir()
                    (self.root / name / "config.h").write_text("#define VALUE " + name + "\n")
                    self.build(mode, "app", env={"CPATH": name})
                    self.assertEqual(self.invoke(exe="./app"), name)

    def test_previously_unset_header_path(self):
        for mode in MODES[1:]:
            with self.subTest(mode=mode):
                self.tree(OBJ, "#if __has_include(<extra.h>)\n#include <extra.h>\n"
                          "#else\n#define VALUE 1\n#endif\n" + PROGRAM)
                (self.root / "include").mkdir()
                (self.root / "include/extra.h").write_text("#define VALUE 2\n")
                for value, env in (("1", {}), ("2", {"CPATH": "include"}), ("1", {})):
                    self.build(mode, "app", env=env)
                    self.assertEqual(self.invoke(exe="./app"), value)

    def test_inherited_library_path(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.tree("app: main.c\n\t@clang main.c -lvalue -o app\n",
                          "int value(void);\n#define VALUE value()\n" + PROGRAM)
                for name in ("1", "2"):
                    (self.root / name).mkdir()
                    (self.root / "value.c").write_text("int value(void){return " + name + ";}\n")
                    self.invoke("-c", "value.c", "-o", "value.o", exe="clang")
                    self.invoke("rcs", name + "/libvalue.a", "value.o", exe="llvm-ar")
                    self.build(mode, "app", env={"LIBRARY_PATH": name})
                    self.assertEqual(self.invoke(exe="./app"), name)

    def test_ignored_compiler_error_is_retried(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.tree("app: main.c\n\t-@clang $(OPT) main.c -o app\n",
                          "#ifndef VALUE\n#define VALUE 1\n#endif\n" + PROGRAM)
                self.build(mode, "app")
                self.assertEqual(self.invoke(exe="./app"), "1")
                self.build(mode, "OPT=-include later.h", "app")
                (self.root / "later.h").write_text("#define VALUE 2\n")
                self.build(mode, "OPT=-include later.h", "app")
                self.assertEqual(self.invoke(exe="./app"), "2")
                (self.root / "main.c").touch()
                self.build(mode, "OPT=-include later.h", "app")
                built = (self.root / "app").stat().st_mtime_ns
                self.build(mode, "OPT=-include later.h", "app")
                self.assertEqual((self.root / "app").stat().st_mtime_ns, built)

    def test_dry_run_without_writable_jobserver_directory(self):
        self.tree("all:\n\t@echo hello\n")
        output = self.invoke("-j4", "-n", "all", env={"TMPDIR": str(self.root / "missing")})
        self.assertIn("echo hello", output)


if __name__ == "__main__":
    unittest.main(verbosity=2)

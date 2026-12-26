#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Literal utility launches and shell fallback during evaluation and execution."""

import ctypes
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


BINARY = Path(os.environ.get(
    "OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr"
)).resolve()


class SimpleSpawn(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def build(self, source, *args, clean_env=False, **env):
        (self.root / "Makefile").write_text(source)
        stats = self.root / "stats"
        stats.unlink(missing_ok=True)
        environment = env if clean_env else {**os.environ, "PWD": str(self.root), **env}
        result = subprocess.run(
            [BINARY, *args, "-j4", f"--stats-json={stats}", "all"], cwd=self.root,
            env=environment, text=True, capture_output=True, timeout=20)
        self.stderr = result.stderr
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        counters = [json.loads(line)["counters"]
                    for line in stats.read_text().splitlines()]
        self.launches = sum(row.get("process_launch_attempts", 0) for row in counters)
        return sum(row.get("process_direct_utilities", 0) for row in counters)

    def test_literal_archiver_and_wildcard_fallback(self):
        archiver = self.root / "ar"
        archiver.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > args\n')
        archiver.chmod(0o755)
        (self.root / "main.o").touch()
        path = str(self.root) + os.pathsep + os.environ["PATH"]
        for arg, expected in [("main.o", 1), ("*.o", 0)]:
            count = self.build("all:\n\t@ar cr lib.a " + arg + "\n", PATH=path)
            self.assertEqual(count, expected)
            self.assertEqual((self.root / "args").read_text().splitlines(),
                             ["cr", "lib.a", "main.o"])

    def test_direct_compile_with_inferred_dependencies(self):
        header = self.root / "input.h"
        header.write_text("#define VALUE 1\n")
        (self.root / "main.c").write_text('#include "input.h"\nint n = VALUE;\n')
        source = "all: main.o\nmain.o: main.c\n\t@clang -c $< -o $@\n"
        self.assertEqual(self.build(source), 1)
        obj = self.root / "main.o"
        first = obj.read_bytes()
        self.assertEqual(self.build(source), 0)
        header.write_text("#define VALUE 1234\n")
        self.assertEqual(self.build(source), 1)
        self.assertNotEqual(obj.read_bytes(), first)

    def test_versioned_driver_literal_and_shell_arguments(self):
        driver = self.root / "clang++-19.1"
        driver.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > args\n')
        driver.chmod(0o755)
        for arg, expected, direct in (
                ("'$$VALUE *' '' 'dep file'", ["$VALUE *", "", "dep file"], 1),
                ('"$$VALUE"', ["expanded"], 0),
                ("'pre'fix", ["prefix"], 0),
                ("'literal' && :", ["literal"], 0)):
            with self.subTest(arg=arg):
                count = self.build("all:\n\t@clang++-19.1 " + arg + "\n",
                                   PATH=str(self.root), VALUE="expanded")
                self.assertEqual(count, direct)
                self.assertEqual((self.root / "args").read_text().splitlines(), expected)

    def test_literal_failure_default(self):
        probe = self.root / "pkg-config"
        probe.write_text('#!/bin/sh\necho called >> log\nprintf "%s" "$1"\n'
                         'echo ignored >&2\n[ "$1" = success ]\n')
        probe.chmod(0o755)
        count = self.build(
            'ok := $(shell pkg-config success 2>/dev/null || echo "wrong")\n'
            'fail := $(shell pkg-config fail 2> /dev/null || echo "-la -lb")\n'
            'status := $(.SHELLSTATUS)\n'
            'empty := $(shell pkg-config empty 2>/dev/null || echo "")\n'
            'all:\n\t@echo "$(ok)|$(fail)|$(status)|$(empty)" > result\n',
            PATH=str(self.root))
        self.assertEqual(count, 3)
        self.assertEqual((self.root / "result").read_text(), "success|fail-la -lb|0|empty\n")
        self.assertEqual((self.root / "log").read_text(), "called\n" * 3)
        count = self.build(
            'v := $(shell pkg-config fail 2>/dev/null || echo "$$MARKER")\n'
            'w := $(shell pkg-config fail 2>/dev/null || echo "-n")\n'
            'all:\n\t@echo "$(v)|$(w)" > result\n',
            PATH=str(self.root), MARKER="expanded")
        self.assertEqual(count, 0)
        self.assertEqual((self.root / "result").read_text(), "failexpanded|fail\n")
        probe.unlink()
        count = self.build(
            'v := $(shell pkg-config missing 2>/dev/null || echo "once")\n'
            'all:\n\t@echo "$(v)" > result\n', PATH=str(self.root))
        self.assertEqual(count, 0)
        self.assertEqual((self.root / "result").read_text(), "once\n")

    def test_comment_only_recipe(self):
        self.build("all:\n\t@# no output; echo wrong > file\n")
        self.assertEqual(self.launches, 0)
        self.assertFalse((self.root / "file").exists())
        self.build(".SHELLFLAGS := -ec\nall:\n\t@# interpreter still runs\n")
        self.assertEqual(self.launches, 1)
        self.build(".ONESHELL:\nall:\n\t@# line one\n\techo retained > file\n")
        self.assertEqual((self.root / "file").read_text(), "retained\n")

    def test_literal_exports_after_noops_and_scoped_recipes(self):
        probe = self.root / "probe"
        probe.write_text('#!/bin/sh\nprintf "%s|%s|%s\\n" "$1" "$NAME" '
                         '"$REMOVED" >> seen\n')
        probe.chmod(0o755)
        count = self.build(
            "export NAME := initial\nunexport REMOVED\n"
            "all: changed\nwarm:\n\t@:\n\t@:\n"
            "first: warm\n\t@./probe $@\n"
            "scoped: private export NAME := local\n"
            "scoped: first\n\t@./probe $@\n"
            "again: scoped\n\t@./probe $@\n"
            "changed: again\n\t@$(eval export NAME := final)./probe $@\n",
            REMOVED="inherited")
        self.assertEqual(count, 4)
        self.assertEqual((self.root / "seen").read_text().splitlines(),
                         ["first|initial|", "scoped|local|", "again|initial|",
                          "changed|final|"])

    def test_literal_env_interpreter(self):
        shell = self.root / "chosen"
        shell.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > arguments\n'
                         'exec /bin/sh "$@"\n')
        shell.chmod(0o755)
        source = ("SHELL := /usr/bin/env chosen\n"
                  "export PATH := $(CURDIR):$(PATH)\n"
                  "all:\n\t@printf '%s' \"$$MARKER words\" > result\n")
        count = self.build(source, MARKER="real")
        self.assertEqual(count, 1)
        self.assertEqual((self.root / "result").read_text(), "real words")
        self.assertEqual((self.root / "arguments").read_text().splitlines(),
                         ["-c", "printf '%s' \"$MARKER words\" > result"])
        self.assertEqual(self.build(".SHELLFLAGS := -ec\n" + source), 0)
        self.assertEqual(self.build(
            source.replace("env chosen", "env KEY=value chosen")), 0)
        self.assertEqual(self.build(
            source.replace("$$MARKER words", "$$$$")), 0)

    def test_literal_utility_during_evaluation_and_execution(self):
        count = self.build(
            "$(shell mkdir -p a b/c)\n"
            "all:\n\t@mkdir -p a/one b/c/two\n")
        self.assertEqual(count, 2)
        self.assertTrue((self.root / "a/one").is_dir())
        self.assertTrue((self.root / "b/c/two").is_dir())

    def test_absolute_cmake_command(self):
        cmake = self.root / "cmake"
        cmake.write_text("#!/bin/sh\nprintf '%s\\n' \"$@\" > args\n")
        cmake.chmod(0o755)
        self.assertEqual(self.build(
            f"all:\n\t@{cmake} -E cmake_progress_start CMakeFiles 0\n"), 1)
        self.assertEqual((self.root / "args").read_text().splitlines(),
                         ["-E", "cmake_progress_start", "CMakeFiles", "0"])

    def test_literal_queries_and_script_paths(self):
        probe = self.root / "probe"
        probe.write_text('#!/bin/sh\nprintf "%s" "$MARKER"\n')
        probe.chmod(0o755)
        source = (
            "export MARKER := child\n"
            "system := $(shell uname -s)\n"
            "limit := $(shell getconf ARG_MAX 2>/dev/null)\n"
            "dir := $(shell ls -d . 2> /dev/null)\n"
            "files := $(shell find . -name probe)\n"
            "relative := $(shell ./probe)\n"
            "absolute := $(shell $(CURDIR)/probe)\n"
            "all:\n\t@echo $(system) $(limit) $(dir) $(files) "
            "$(relative) $(absolute) > result\n")
        for mode in ((), ("--ninja",)):
            with self.subTest(mode=mode):
                count = self.build(source, *mode)
                if not mode:
                    self.assertEqual(count, 6)
                self.assertEqual((self.root / "result").read_text().split(),
                                 [os.uname().sysname, str(os.sysconf("SC_ARG_MAX")),
                                  ".", "./probe", "child", "child"])
                (self.root / "result").unlink()

    def test_assignment_is_not_a_script_path(self):
        # The first word of this command also names an executable file.
        trap = self.root / "MARKER=" / "value"
        trap.parent.mkdir()
        trap.write_text("#!/bin/sh\necho wrong > visited\n")
        trap.chmod(0o755)
        self.assertEqual(self.build("all:\n\t@MARKER=/value\n"), 0)
        self.assertFalse((self.root / "visited").exists())

    def test_literal_quoted_words(self):
        cmake = self.root / "cmake"
        cmake.write_text("#!/bin/sh\nprintf '%s\\n' \"$@\" > args\n")
        cmake.chmod(0o755)
        self.assertEqual(self.build(
            f'all:\n\t@{cmake} -E echo "--switch=" "" "Built target abc"\n'), 1)
        self.assertEqual((self.root / "args").read_text().splitlines(),
                         ["-E", "echo", "--switch=", "", "Built target abc"])
        self.assertEqual(self.build(
            f'all:\n\t@{cmake} "a$$MARK" "b$$(printf c)" "d"e "f\\"g"\n',
            MARK="x"), 0)
        self.assertEqual((self.root / "args").read_text().splitlines(),
                         ["ax", "bc", "de", 'f"g'])

    def test_same_directory_utility(self):
        cmake = self.root / "cmake"
        cmake.write_text('#!/bin/sh\nprintf "%s\\n" "$PWD" "$OLDPWD" "$@" > args\n')
        cmake.chmod(0o755)
        recipe = f'cd {self.root} && {cmake} -E cmake_depends "Unix Makefiles"'
        for mode in ((), ("--ninja",)):
            with self.subTest(mode=mode):
                count = self.build(f"all:\n\t@{recipe}\n", *mode, OLDPWD="/previous")
                if not mode and hasattr(ctypes.CDLL(None),
                                        "posix_spawn_file_actions_addchdir_np"):
                    self.assertEqual(count, 1)
                self.assertEqual((self.root / "args").read_text().splitlines(),
                                 [str(self.root), str(self.root), "-E",
                                  "cmake_depends", "Unix Makefiles"])
                (self.root / "args").unlink()

        # An executable text file without a shebang needs shell fallback.
        cmake.write_text('printf "%s" "$OLDPWD" > args\n')
        self.assertEqual(self.build(f"all:\n\t@{recipe}\n", OLDPWD="/old"), 0)
        self.assertEqual((self.root / "args").read_text(), str(self.root))

    def test_directory_fallback(self):
        nested = self.root / "nested"
        nested.mkdir()
        alias = self.root / "alias"
        alias.symlink_to(nested, target_is_directory=True)
        for path in (nested, alias, "nested", '"$(CURDIR)/nested"'):
            with self.subTest(path=path):
                self.assertEqual(self.build(
                    f"all:\n\t@cd {path} && touch result\n"), 0)
                (nested / "result").unlink()
        self.assertEqual(self.build(
            f"all:\n\t@-cd {self.root}/missing && touch result\n"), 0)
        self.assertFalse((self.root / "result").exists())

    def test_trailing_stderr_redirect(self):
        (self.root / "version").write_text("hello\n")
        count = self.build(
            "v := $(shell cat version 2> /dev/null)\n"
            "missing := $(shell cat absent 2>/dev/null)\n"
            "status := $(.SHELLSTATUS)\n"
            "all:\n\t@echo $(v)-$(status) > result\n"
            "\t@cat absent 2> errors || :\n")
        self.assertEqual(count, 2)
        self.assertEqual((self.root / "result").read_text().strip(), "hello-1")
        self.assertNotIn("cat: ", self.stderr)
        self.assertIn("absent", (self.root / "errors").read_text())

    def test_directory_change_corrects_inherited_pwd(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text("all:\n\t@mkdir -p hello\n")
        script = self.root / "mkdir"
        script.write_text('#!/bin/sh\nprintf "%s" "$PWD" > pwd\n')
        script.chmod(0o755)
        self.assertEqual(self.build("", "-C", "child", PATH=str(self.root)), 1)
        self.assertEqual((child / "pwd").read_text(), str(child))
        alias = self.root / "alias"
        alias.symlink_to(child, target_is_directory=True)
        self.assertEqual(self.build("", "-C", "child", PATH=str(self.root),
                                    PWD=str(alias)), 0)

    def test_clean_environment_initializes_pwd(self):
        # A shell script would repair a missing PWD before we could inspect it.
        driver = self.root / "clang"
        driver.write_text(f"#!{sys.executable}\nimport os\n"
                          "with open('seen', 'w') as output:\n"
                          "    print(os.environ['PWD'], os.environ['OLDPWD'], file=output)\n")
        driver.chmod(0o755)
        nested = self.root / "nested"
        nested.mkdir()
        env = dict(clean_env=True, PATH=str(self.root), OLDPWD="/previous")
        chdir = hasattr(ctypes.CDLL(None), "posix_spawn_file_actions_addchdir_np")
        for prefix, directory, oldpwd, direct in (
                ("", self.root, "/previous", 1),
                (f"cd {self.root} && ", self.root, self.root, int(chdir)),
                (f"cd {nested} && ", nested, self.root, 0)):
            with self.subTest(prefix=prefix):
                count = self.build(f"all:\n\t@{prefix}clang -v\n", **env)
                self.assertEqual(count, direct)
                self.assertEqual((directory / "seen").read_text(),
                                 f"{directory} {oldpwd}\n")
                (directory / "seen").unlink()

        # An ENOEXEC fallback still executes the original cd under sh.
        driver.write_text('printf "%s %s\\n" "$PWD" "$OLDPWD" > seen\n')
        self.assertEqual(self.build(f"all:\n\t@cd {self.root} && clang\n", **env), 0)
        self.assertEqual((self.root / "seen").read_text(),
                         f"{self.root} {self.root}\n")

    def test_shell_syntax_and_builtins(self):
        for args in ((), ("--ninja",)):
            with self.subTest(args=args):
                count = self.build(
                    "all:\n"
                    "\t@mkdir -p 'quoted 'dir\n"
                    "\t@mkdir -p $$(printf expanded) && echo ok > result\n"
                    "\t@cd expanded\n"
                    "\t@cd expanded && pwd > ../cwd\n"
                    "\t@printf '%s' *dir > glob\n", *args)
                self.assertEqual(count, 0)
                self.assertEqual((self.root / "glob").read_text(), "quoted dir")
                self.assertEqual((self.root / "result").read_text(), "ok\n")
                self.assertEqual((self.root / "cwd").read_text().strip(), str(self.root / "expanded"))

    def test_overridden_path_and_shell(self):
        custom = self.root / "bin"
        custom.mkdir()
        mkdir = custom / "mkdir"
        mkdir.write_text("#!/bin/sh\nprintf '%s %s' \"$MARKER\" \"$*\" > marker\n")
        mkdir.chmod(0o755)
        for args in ((), ("--ninja",)):
            with self.subTest(args=args):
                marker = self.root / "marker"
                marker.unlink(missing_ok=True)
                self.build("export PATH := $(CURDIR)/bin:$(PATH)\n"
                           "export MARKER := child\nall:\n\t@mkdir -p result\n", *args)
                self.assertEqual(marker.read_text(), "child -p result")
        shell = self.root / "shell"
        shell.write_text("#!/bin/sh\necho called > used\nexec /bin/sh \"$@\"\n")
        shell.chmod(0o755)
        self.assertEqual(self.build(f"SHELL := {shell}\nall:\n\t@mkdir -p custom\n"), 0)
        self.assertTrue((self.root / "used").exists())
        self.assertEqual(self.build(".SHELLFLAGS := -ec\nall:\n\t@mkdir -p flags\n"), 0)
        self.assertEqual(self.build("export PWD := /\nall:\n\t@mkdir -p stale\n"), 0)
        # A subprocess can inherit an old directory even without a -C flag.
        self.assertEqual(self.build("all:\n\t@mkdir -p stale\n", PWD="/"), 1)

    def test_exec_failure_delegates_to_shell(self):
        # A script without a shebang needs the shell's ENOEXEC fallback.
        script = self.root / "mkdir"
        script.write_text("printf 'script %s' \"$*\" > result\n")
        script.chmod(0o755)
        self.build("all:\n\t@mkdir hello\n", PATH=str(self.root))
        self.assertEqual((self.root / "result").read_text(), "script hello")
        self.assertEqual(self.build("all:\n\t@mkdir hello 2> /dev/null\n",
                                    PATH=str(self.root)), 0)
        self.assertEqual((self.root / "result").read_text(), "script hello")
        self.build("missing := $(shell touch output)\n"
                   "status := $(.SHELLSTATUS)\n"
                   "all:\n\t@echo $(status) > result\n", PATH=str(self.root))
        self.assertEqual((self.root / "result").read_text().strip(), "127")
        script.chmod(0o644)
        # Shells differ on an inaccessible PATH candidate. Match the shell
        # that would have run this recipe on the current host.
        denied = subprocess.run(["/bin/sh", "-c", "mkdir output"],
                                cwd=self.root, env={"PATH": str(self.root)},
                                capture_output=True, timeout=10)
        self.assertNotEqual(denied.returncode, 0)
        self.build("denied := $(shell mkdir output)\n"
                   "status := $(.SHELLSTATUS)\n"
                   "all:\n\t@echo $(status) > result\n", PATH=str(self.root))
        self.assertEqual((self.root / "result").read_text().strip(),
                         str(denied.returncode))


if __name__ == "__main__":
    unittest.main()

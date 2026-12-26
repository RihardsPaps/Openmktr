#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Output and action counts, independent of the external reference engine."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

BIN = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()
MODES = ((), ("build",), ("--ninja", "--regen"))


class Reliability(unittest.TestCase):
    def setUp(self):
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("MAKE", "KATI_", "OMKTR_"))}

    def fixture(self, text):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.root = Path(t.name)
        self.put("Makefile", text)

    def put(self, name, text):
        p = self.root / name
        p.parent.mkdir(exist_ok=True, parents=True)
        p.write_text(text)
        return p

    def read(self, name):
        return (self.root / name).read_text()

    def run_tool(self, *args, status=0):
        result = subprocess.run(args, cwd=self.root, env=self.env, capture_output=True,
                                text=True, timeout=25)
        self.assertEqual(result.returncode, status, (args, result.stdout, result.stderr))
        return result

    def build(self, mode, *args, j=4, fail=False):
        command = (BIN, *mode, "--strict-compat", f"-j{j}", *args)
        if mode == MODES[2]:
            self.run_tool(*command)
            command = ("sh", "./ninja.sh", f"-j{j}")
        if fail:
            result = subprocess.run(command, cwd=self.root, env=self.env, capture_output=True,
                                    text=True, timeout=25)
            self.assertNotEqual(result.returncode, 0, result)
            return result
        return self.run_tool(*command)

    def test_switch_to_ninja_rebuilds_unknown_configuration_then_settles(self):
        for mode in MODES[1:]:
            for features in ((), ("--enable_graph_optimization=pinned_recipes",)):
                with self.subTest(mode=mode, features=features):
                    self.fixture("all: result\nresult: source\n"
                                 "\t@echo $(MODE) > $@; echo $(MODE) >> log\n")
                    self.put("source", "data")
                    self.build((), "MODE=A", "all")
                    for value in ("B", "B", "C"):
                        self.build(mode, *features, f"MODE={value}", "all")
                        self.assertEqual(self.read("result").strip(), value)
                    self.assertEqual(self.read("log"), "A\nB\nC\n")

    def test_require_inputs_after_remake_before_recipes_or_inventory(self):
        for mode in (*MODES, ("--targets", "--json")):
            for flags in ((), ("--strict-compat",)):
                with self.subTest(mode=mode, flags=flags):
                    self.fixture("include settings.mk\nall:\n\t@touch ran\n")
                    result = self.run_tool(BIN, *mode, *flags, status=1)
                    self.assertIn("settings.mk", result.stderr)
                    self.put("Makefile", "-include optional.mk\nsinclude local.mk\nall:\n\t@touch ran\n")
                    result = self.run_tool(BIN, *mode, *flags, "-f", "Makefile", "-f", "absent.mk", status=1)
                    self.assertIn("absent.mk", result.stderr)
                    self.assertFalse((self.root / "ran").exists())
                    self.run_tool(BIN, *mode, *flags)
        self.fixture("include settings.mk\nall:\n\t@echo $(NAME) > ran\n"
                     "settings.mk:\n\t@echo NAME=ready > $@\n")
        self.run_tool(BIN, "all")
        self.assertEqual(self.read("ran"), "ready\n")

    def test_empty_header_rules_only_resolve_matching_missing_inputs(self):
        for mode in (*MODES, ("--targets", "--json")):
            with self.subTest(mode=mode):
                self.fixture("all:\n\t@touch ran\n-include optional.d\n"
                             "include ./declared.mk need.mk\ninclude deps.mk\n")
                headers = "".join(f"header{i}.h:\n" for i in range(512))
                self.put("deps.mk", headers + "declared.mk:\n")
                failure = self.run_tool(BIN, *mode, status=1)
                self.assertIn("need.mk", failure.stderr)
                self.assertFalse((self.root / "ran").exists())
                self.put("deps.mk", headers + "declared.mk ./need.mk:\n")
                self.run_tool(BIN, *mode)

    def test_managed_collisions_preserve_all_public_paths(self):
        for directory in (".", ".openmktr"):
            for name in ("env.sh", "ninja.sh", ".kati_stamp", "build.ninja"):
                with self.subTest(directory=directory, name=name):
                    self.fixture("all:\n\t@touch ran\n")
                    original = self.put(f"{directory}/{name}", "handwritten")
                    flags = ("--ninja_dir", ".") if directory == "." else ()
                    error = self.run_tool(BIN, "build", *flags, "all", status=1)
                    self.assertIn(name, error.stderr)
                    self.assertFalse(original.is_symlink())
                    self.assertEqual(original.read_text(), "handwritten")
                    self.assertFalse((self.root / "ran").exists())
                    self.assertFalse(any(p.is_symlink() for p in original.parent.iterdir()))

    def test_question_pending_current_and_errors(self):
        self.fixture("")
        (self.root / "Makefile").unlink()
        self.run_tool(BIN, "-q", status=2)
        for source in ("$(error broken)", "all:\n    echo wrong", "all: missing", "include absent"):
            self.put("Makefile", source + "\n")
            result = self.run_tool(BIN, "-q", "all", status=2)
            self.assertNotIn("Nothing to be done", result.stdout + result.stderr)
            if "wrong" in source:
                self.assertIn("tab", result.stderr)
        self.put("Makefile", "result:\n\t@echo run > result\n")
        for flag, code in (("-q", 1), ("-t", 0), ("-q", 0)):
            result = self.run_tool(BIN, flag, "result", status=code)
            self.assertEqual(result.stdout, "")
        self.assertEqual(self.read("result"), "")

    def test_ninja_flags_help_and_missing_executable(self):
        self.fixture("all:\n\t@echo ran > log\nworkspace:\n\t@echo literal > log\n")
        for args in (("--regen",), ("--regen_debug",), ("--ninja_dir", "graphs"), ("--adopt-current",)):
            self.assertIn("--ninja", self.run_tool(BIN, *args, status=1).stderr)
            self.assertFalse((self.root / "log").exists())
        help_text = self.run_tool(BIN, "--help").stdout
        for phrase in ("workspace --help", "monitor", "write-if-changed", "--why", "--ninja_dir", "--adopt-current"):
            self.assertIn(phrase, help_text)
        managed = self.run_tool(BIN, "build", "--help").stdout
        self.assertIn("omktr build -C", managed)
        self.assertNotEqual(help_text, managed)
        self.assertIn("--help", self.run_tool(BIN, "--proifle", status=1).stderr)
        self.run_tool(BIN, "workspace")
        self.assertEqual(self.read("log"), "literal\n")
        self.env["PATH"] = str(self.root)
        result = subprocess.run([BIN, "build", "all"], cwd=self.root, env=self.env,
                                capture_output=True, text=True, timeout=15)
        if result.returncode:  # An absolute configured Ninja can still execute.
            self.assertIn("ninja --version", result.stderr)
            self.assertIn("1.13.2", result.stderr)
            self.assertEqual(self.read("log"), "literal\n")
        else:
            self.assertEqual(self.read("log"), "ran\n")

    def test_everyday_make_cli(self):
        # A portable user project. Exercise the public CLI without internal
        # switches, relying only on the supported build image's own tools.
        for mode in ((), ("build",)):
            with self.subTest(mode=mode):
                self.fixture("")
                project = "small project"
                self.put(project + "/project.mk",
                         "include config.mk\nexport FLAVOR\n"
                         ".PHONY: all test install uninstall clean sub broken independent\n"
                         "all: app\napp: main.o value.o\n\t@$(CC) $^ -o $@\n"
                         "%.o: %.c\n\t@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@\n"
                         "test: app\n\t@./app > tested\n"
                         "sub:\n\t@$(MAKE) -C child record\n"
                         "install: app\n\t@mkdir -p $(DESTDIR)/bin; cp app $(DESTDIR)/bin/app\n"
                         "uninstall:\n\t@rm -f $(DESTDIR)/bin/app\n"
                         "clean:\n\t@rm -f app *.o *.d tested child/env\n"
                         "broken:\n\t@false\nindependent:\n\t@echo kept > independent.log\n"
                         "-include main.d value.d\n")
                self.put(project + "/config.mk", "FLAVOR ?= default\nCFLAGS ?= -O0\n")
                self.put(project + "/child/Makefile", 'record:\n\t@echo "$$FLAVOR" > env\n')
                self.put(project + "/main.c", '#include <stdio.h>\nint value(void);\n'
                         'int main(void){printf("%d\\n",value());return 0;}\n')
                self.put(project + "/value.c", '#include "value.h"\nint value(void){return VALUE+EXTRA;}\n')
                header = self.put(project + "/value.h", "#define VALUE 1\n")
                root = self.root / project
                def make(*args, status=0):
                    return self.run_tool(BIN, *mode, "-C", project, "-f", "project.mk", "-j2",
                                         "CC=clang", "CFLAGS=-DEXTRA=3", "FLAVOR=debug", *args, status=status)
                self.assertIn("main", make("-n").stdout)
                self.assertFalse((root / "app").exists())
                if not mode:
                    make("-q", "app", status=1)
                make()
                self.assertEqual(self.run_tool(root / "app").stdout, "4\n")
                before = [(root / p).stat().st_mtime_ns for p in ("main.o", "value.o", "app")]
                make()
                self.assertEqual(before, [(root / p).stat().st_mtime_ns for p in ("main.o", "value.o", "app")])
                if not mode:
                    make("-q", "app")
                header.write_text("#define VALUE 7\n")
                if not mode:
                    make("-q", "app", status=1)
                make("test", "sub")
                self.assertEqual((root / "tested").read_text(), "10\n")
                self.assertEqual((root / "child/env").read_text(), "debug\n")
                self.assertEqual((root / "main.o").stat().st_mtime_ns, before[0])
                make("DESTDIR=stage", "install")
                self.assertEqual(self.run_tool(root / "stage/bin/app").stdout, "10\n")
                make("DESTDIR=stage", "uninstall")
                self.assertFalse((root / "stage/bin/app").exists())
                make("-k", "broken", "independent", status=1)
                self.assertEqual((root / "independent.log").read_text(), "kept\n")
                make("clean")
                self.assertFalse((root / "app").exists())
                make("test")
                self.assertEqual((root / "tested").read_text(), "10\n")

    def test_config_change_is_visible_in_executable(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.fixture("all: check\ncheck: .EXTRA_PREREQS := config.h\ncheck: check.c\n"
                             "\t@echo '$< $^ $+' >> log\n"
                             "\t@clang -include config.h $< -o $@\n")
                self.put("check.c", '#include <stdio.h>\nint main(void){printf("%d",VALUE);}\n')
                for i in (1, 2):
                    self.put("config.h", f"#define VALUE {i}\n")
                    self.build(mode, "all")
                    self.assertEqual(self.run_tool("./check").stdout, str(i))
                self.build(mode, "all")
                self.assertEqual(self.read("log"), "check.c check.c check.c\n" * 2)

    def test_override_empty_and_hidden_generator(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.fixture(".EXTRA_PREREQS := tool\nout: src\n\t@cat $< tool > $@\n"
                             "tool:\n\t@echo generated > $@\n"
                             "other: .EXTRA_PREREQS :=\nother: src\n\t@cp $< $@\n")
                self.put("src", "body ")
                self.build(mode, "other")
                self.assertFalse((self.root / "tool").exists())
                self.build(mode, "out")
                self.assertEqual(self.read("out"), "body generated\n")

    def test_grouped_scheduling_and_deleted_peer(self):
        for mode in MODES:
            for jobs in (1, 4):
                with self.subTest(mode=mode, jobs=jobs):
                    self.fixture("all: left right\nleft: a\nright: b\na b &: spec\n"
                                 "\t@echo $@ >> actions; cp spec a; cp spec b\n")
                    self.put("spec", "initial")
                    self.build(mode, "all", j=jobs)
                    self.build(mode, "all", j=jobs)
                    self.assertEqual(len(self.read("actions").splitlines()), 1)
                    for requested, missing in (("b", "a"), ("a", "b")):
                        (self.root / missing).unlink()
                        self.build(mode, requested, j=jobs)
                        self.assertEqual(self.read(missing), "initial")
                        self.assertEqual(self.read("actions").splitlines()[-1], requested)
                    self.put("spec", "updated")
                    self.build(mode, "b", "a", j=jobs)
                    self.assertEqual(len(self.read("actions").splitlines()), 4)
                    self.assertEqual(self.read("a"), "updated")
                    self.assertEqual(self.read("b"), "updated")

    def test_grouped_writer_failure(self):
        for mode in MODES:
            self.fixture(".DELETE_ON_ERROR:\nall: a b\na b &: spec\n"
                         "\t@touch a b; test ! -e fail\n")
            self.put("spec", "x")
            self.put("fail", "")
            self.build(mode, "all", fail=True)
            for peer in ("a", "b"):
                self.assertFalse((self.root / peer).exists())
            (self.root / "fail").unlink()
            self.build(mode, "all")
            self.assertTrue((self.root / "b").exists())

    def test_virtual_times_are_local_to_one_build(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.fixture("result: dir/src\n\t@echo run >> log; cp $< $@\n")
                self.put("dir/src", "new")
                self.put("result", "old")
                trust = ("--adopt-current",) if mode else ()
                self.build(mode, *trust, "result")
                for option in ("-W", "--assume-new"):
                    self.build(mode, *trust, option, "./dir/src", "result")
                self.build(mode, *trust, "result")
                self.assertEqual(self.read("log"), "run\nrun\n")
                self.put("dir/src", "newer")
                for option in ("-o", "--assume-old"):
                    self.build(mode, *trust, option, "dir/src", "result")
                    self.assertEqual(self.read("result"), "new")
                self.build(mode, *trust, "result")
                self.assertEqual(self.read("result"), "newer")

    def test_virtual_missing_rule_and_ignored_subtree(self):
        for mode in MODES:
            for option in ("-o", "-W"):
                with self.subTest(mode=mode, option=option):
                    self.fixture("out: input\n\t@echo built > out\ninput:\n\t@touch producer input\n")
                    self.build(mode, option, "sub/../input", "out")
                    self.assertEqual(self.read("out"), "built\n")
                    self.assertFalse((self.root / "producer").exists())
                    self.build(mode, "out")
                    self.assertTrue((self.root / "producer").is_file())
            self.fixture("out: input\n\t@touch out\ninput: missing\n\t@touch input\n")
            self.build(mode, "-o", "input", "out")
            self.assertFalse((self.root / "input").exists())

    def test_hidden_edges_do_not_leak_into_children(self):
        for mode in MODES:
            self.fixture("all: .EXTRA_PREREQS := tool\nall: dep\n\t@echo all >> log\n"
                         "dep:\n\t@echo dep >> log\ntool:\n\t@echo tool >> log\n")
            self.build(mode, "all", j=1)
            self.assertEqual(self.read("log"), "dep\ntool\nall\n")

    def test_supplemental_peer_rules_do_not_change_automatic_variables(self):
        for mode in MODES:
            for target in ("a", "b"):
                self.fixture("a b &: spec\n\t@echo '$@ $^' > args; touch a b\n"
                             "a: one\nb: two\none two:\n\t@touch $@\n")
                self.put("spec", "")
                self.build(mode, target)
                self.assertTrue(all((self.root / f).is_file() for f in ("one", "two")))
                self.assertEqual(self.read("args"), target + " spec " +
                                 ("one\n" if target == "a" else "two\n"))
            self.fixture("all: .EXTRA_PREREQS := all unexpected\nall:\n\t@touch ok\n")
            self.build(mode, "all")
            self.assertTrue((self.root / "ok").exists())

    def test_nonintermediate(self):
        for mode in MODES:
            for keep in ("", "%.mid", "x.mid"):
                with self.subTest(mode=mode, keep=keep):
                    self.fixture(f".NOTINTERMEDIATE: {keep}\nall: x.out\n"
                                 "%.out: %.mid\n\t@cp $< $@\n%.mid: %.in\n\t@cp $< $@\n")
                    self.put("x.in", "ok")
                    self.build(mode, "all")
                    self.assertEqual(self.read("x.mid"), "ok")
                    (self.root / "x.mid").unlink()
                    self.build(mode, "all")
                    self.assertEqual(self.read("x.mid"), "ok")

    def test_query_exit_codes_and_preview(self):
        self.fixture("out: src\n\t@cp src out\n")
        self.run_tool(BIN, "-q", "out", status=2)
        self.put("src", "ok")
        self.run_tool(BIN, "-q", "out", status=1)
        for arg in ("-t", "-q"):
            result = self.run_tool(BIN, "build", arg, "out", status=2)
            self.assertIn("Direct", result.stderr)
        self.assertFalse((self.root / "out").exists())
        self.build((), "out")
        self.run_tool(BIN, "-q", "out")

    def test_direct_queries_recurse_only_into_literal_submakes(self):
        self.fixture(".PHONY: all empty opaque\nall:\n\t@$(MAKE) -C sub out\n"
                     "empty:\nopaque:\n\t@$(MAKE) -C sub out; touch unsafe\n")
        self.put("sub/Makefile", "out: input\n\t@cp input out\n")
        self.run_tool(BIN, "-q", "all", status=2)
        self.put("sub/input", "expected")
        self.run_tool(BIN, "-q", "all", status=1)
        self.assertFalse((self.root / "sub/out").exists())
        self.run_tool(BIN, "all")
        self.run_tool(BIN, "-q", "all")
        self.run_tool(BIN, "-q", "empty")
        self.run_tool(BIN, "-q", "opaque", status=1)
        self.assertFalse((self.root / "unsafe").exists())

    def test_preview_recursive_and_forced_commands(self):
        self.fixture("all:\n\t+@touch plus\n\t@$(MAKE) -C sub child\n\t@touch normal\n")
        self.put("sub/Makefile", "child:\n\t+@touch recursive\n")
        result = self.run_tool(BIN, "build", "-n", "all")
        self.assertIn("preview", result.stderr)
        self.assertFalse(any((self.root / p).exists() for p in ("normal", "plus", "sub/recursive")))
        self.run_tool(BIN, "-n", "all")
        self.assertTrue(all((self.root / p).exists() for p in ("plus", "sub/recursive")))
        self.assertFalse((self.root / "normal").exists())

    def test_assume_new_missing_source_and_named_output(self):
        for mode in MODES:
            self.fixture("out: input\n\t@echo forced > out\n")
            self.build(mode, "-W", "input", "out")
            self.assertEqual(self.read("out"), "forced\n")
            (self.root / "out").unlink()
            self.put("input", "")
            self.build(mode, "-W", "out", "out")
            self.assertFalse((self.root / "out").exists())

    def test_compdb_recognition_and_preservation(self):
        for mode in MODES[:2]:
            self.fixture("all: x.o\nx.o: x.c\n\t@unknown-wrapper cc -c x.c -o x.o\n")
            self.put("x.c", "int x;\n")
            previous = '[{"directory":"previous"}]\n'
            self.put("compile_commands.json", previous)
            self.run_tool(BIN, *mode, "--compdb", status=1)
            self.assertEqual(self.read("compile_commands.json"), previous)
            self.run_tool(BIN, *mode, "--allow-empty-compdb", "--compdb")
            self.assertEqual(json.loads(self.read("compile_commands.json")), [])
            commands = ["clang-23", "aarch64-linux-musl-gcc", "env clang", "ccache clang++",
                        "DISTCC_HOSTS=localhost distcc clang", "clang --sysroot /sdk", "clang @opts.rsp"]
            self.put("opts.rsp", "-I inc -DMODE=1\n")
            self.put("Makefile", "all:\n" + "".join(
                f"\t@{driver} -c s{i}.c -o f{i}.o\n" for i, driver in enumerate(commands)))
            self.run_tool(BIN, *mode, "--compdb", "--min-coverage=100", status=2)
            rows = json.loads(self.run_tool(BIN, *mode, "--compdb=-", "--response-files",
                                            "--strict-coverage").stdout)
            self.assertEqual({r["file"] for r in rows}, {f"s{i}.c" for i in range(len(commands))})
            self.assertIn("@opts.rsp", next(r for r in rows if r["file"] == "s6.c")["arguments"])
            self.put("opts.rsp", "@opts.rsp\n")
            self.run_tool(BIN, *mode, "--compdb=-", "--response-files",
                          "--strict-coverage", status=2)

    def test_recursive_compdb_does_not_run_child_recipe(self):
        for mode in MODES[:2]:
            self.fixture("all:\n\t@$(MAKE) -C src child\n")
            self.put("src/Makefile", "child: x.o\n\t@touch ran\nx.o: x.c\n\t@clang -c x.c -o x.o\n")
            self.put("src/x.c", "int x;\n")
            entries = json.loads(self.run_tool(BIN, *mode, "--compdb=-", "--compdb-recursive").stdout)
            self.assertEqual(len(entries), 1)
            self.assertEqual(entries[0]["directory"], str(self.root / "src"))
            for file in ("ran", "x.o"):
                self.assertFalse((self.root / "src" / file).exists())

    def test_depfile_confidence_and_generated_header(self):
        for mode in MODES[:2]:
            self.fixture("all: a.o b.o\na.o: a.c\n\t@clang -MMD -MF a.d -c $< -o $@\n"
                         "b.o: b.c\n\t@unknown clang -c $< -o $@\n"
                         "generated.h:\n\t@touch ran\n")
            self.put("a.c", '#include "generated.h"\n')
            self.put("b.c", "")
            self.put("a.d", "a.o: a.c generated.h\n")
            result = self.run_tool(BIN, *mode, "--check-deps", "--json", status=1)
            record = json.loads(result.stdout)
            self.assertEqual(record["probable_skipped"], 1)
            row = next(r for r in record["checks"] if r["target"] == "a.o")
            self.assertEqual(row["unordered_generated_inputs"], ["generated.h"])
            self.assertIn("missing_output", row["evidence_warnings"])
            self.put("a.d", "a.o: a.c\n")
            os.utime(self.root / "a.d", (1, 1))
            report = json.loads(self.run_tool(BIN, *mode, "--check-deps", "--json",
                                              "--strict-coverage", status=2).stdout)
            self.assertEqual(report["coverage_percent"], 0)
            self.assertFalse((self.root / "ran").exists())

    def test_scan_recovers_missing_evidence_without_running_recipe(self):
        for mode in MODES[:2]:
            self.fixture("all: x.o\nx.o: x.c\n\t@clang -I . -MMD -MF keep.d -MP -c $< -o $@\n"
                         "generated.h:\n\t@echo '#define NUMBER 7' > $@\n")
            self.put("x.c", '#include "generated.h"\nint x = NUMBER;\n')
            self.put("keep.d", "x.o: x.c\n")
            audit = [BIN, *mode, "--check-deps", "--fresh-scan", "--json", "--strict-coverage"]
            row = json.loads(self.run_tool(*audit, status=1).stdout)["checks"][0]
            self.assertEqual(row["evidence"], "clang_scan")
            self.assertEqual(row["unordered_generated_inputs"], ["generated.h"])
            self.assertEqual(self.read("keep.d"), "x.o: x.c\n")
            for name in ("generated.h", "x.o"):
                self.assertFalse((self.root / name).exists())
            self.put("Makefile", self.read("Makefile") + "\nx.o: generated.h\n")
            self.build(mode, "all")
            self.assertTrue((self.root / "x.o").is_file())
            self.assertEqual(json.loads(self.run_tool(*audit).stdout)["missing"], 0)
            self.put("Makefile", "x.o: x.c\n\t@wrapper clang -c $< -o $@\n")
            self.run_tool(*audit, status=2)

    def test_ninja_missingdeps_requires_current_graph(self):
        self.fixture("x.o: x.c\n\t@clang -MMD -MF x.d -c $< -o $@\n")
        self.put("x.c", "int x;\n")
        audit = [BIN, "build", "--check-deps", "--fresh-scan", "--json",
                 "--ninja-missingdeps", "x.o"]
        self.assertEqual(json.loads(self.run_tool(*audit, status=2).stdout)
                         ["ninja_missingdeps"], "stale_graph")
        self.run_tool(BIN, "build", "x.o")
        checked = json.loads(self.run_tool(*audit).stdout)
        self.assertEqual(checked["ninja_missingdeps"], "clear")
        self.assertIn("processed", checked["ninja_diagnostics"].lower())

    def test_listing_and_completion_are_distinct(self):
        self.fixture("$(info message)\ndefine unused\nfake:\nendef\nifeq (a,b)\ninactive:\nendif\n"
                     "## Build it\nall: part\npart: ## A component\n.PHONY: clean\n")
        labels = self.run_tool(BIN, "--complete").stdout.splitlines()
        self.assertCountEqual(labels, ["all", "part", "clean"])
        for mode in MODES[:2]:
            labels = self.run_tool(BIN, *mode, "-w", "--targets").stdout.splitlines()
            self.assertCountEqual(labels, ["all", "part", "clean"])
            desc = self.run_tool(BIN, *mode, "--describe", "--public", "--json")
            self.assertEqual({row["name"]: row["description"] for row in json.loads(desc.stdout)["targets"]},
                             {"all": "Build it", "part": "A component"})
        self.put("Makefile", "$(shell touch ran)\nifeq ($(x),x)\nfirst:\nelse\nsecond:\nendif\n")
        self.run_tool(BIN, "--complete")
        self.assertFalse((self.root / "ran").exists())

    def test_real_editor_consumer(self):
        if not shutil.which("clangd"):
            self.skipTest("Optional clangd consumer is unavailable")
        for mode in MODES[:2]:
            self.fixture("all: app.o\napp.o: app.c\n\t@clang --sysroot=sysroot -I generated -DVALUE=$(VALUE) -c $< -o $@\n")
            self.put("generated/setting.h", "#include <system.h>\n")
            self.put("sysroot/usr/include/system.h", "#define SETTING 2\n")
            self.put("app.c", '#include "setting.h"\n_Static_assert(VALUE==SETTING, "wrong configuration");\n')
            for value in (1, 2, 2):
                if value == 2 and self.root.name != "relocated":
                    original = self.root
                    self.root = original / "relocated"
                    self.root.mkdir()
                    for child in ("app.c", "Makefile", "generated", "sysroot"):
                        (original / child).rename(self.root / child)
                self.run_tool(BIN, *mode, "--compdb", f"VALUE={value}")
                p = subprocess.run(["clangd", "--check=app.c", "--enable-config=false",
                                    "--compile-commands-dir=."], cwd=self.root, env=self.env,
                                   capture_output=True, text=True, timeout=30)
                self.assertEqual(p.returncode == 0, value == 2, p.stderr)
                if value == 1:
                    self.assertIn("wrong configuration", p.stderr)

    def test_direct_command_tracking(self):
        self.fixture("app: app.c\n\t@clang -DVALUE=$(VALUE) $< -o $@\n\t@echo run >> log\n")
        self.put("app.c", '#include <stdio.h>\nint main(void){printf("%d",VALUE);}\n')
        for value in (1, 1, 2, 2):
            self.build((), "app", f"VALUE={value}", "--track-commands")
            self.assertEqual(self.run_tool("./app").stdout, str(value))
        self.assertEqual(self.read("log"), "run\nrun\n")
        self.run_tool(BIN, "--track-commands", "-q", "app", "VALUE=3", status=1)
        self.assertEqual(self.read("log"), "run\nrun\n")

    def test_unique_inputs_skip_current_jobs_without_losing_edits_or_errors(self):
        count = 64
        self.fixture(".PHONY: all\nall: " + " ".join(f"o{i}" for i in range(count)) +
                     "\n" + "".join(f"o{i}: i{i} common\n\t@echo $@ >> actions; cp $< $@\n"
                                    for i in range(count)))
        os.utime(self.put("common", ""), (1, 1))
        for i in range(count):
            os.utime(self.put(f"i{i}", "old"), (1, 1))
            os.utime(self.put(f"o{i}", "old"), (2, 2))
        self.build((), "--stat_logs=off", "--stats_json=report.json", "all")
        stats = json.loads(self.read("report.json"))
        self.assertEqual(stats["counters"]["scheduler_nodes"], 1)
        self.put("i17", "updated")
        (self.root / "o29").unlink()
        self.build((), "all")
        self.assertCountEqual(self.read("actions").splitlines(), ["o17", "o29"])
        self.assertEqual(self.read("o17"), "updated")
        self.build((), "all")
        self.assertEqual(len(self.read("actions").splitlines()), 2)
        (self.root / "i4").unlink()
        self.build((), "all", fail=True)

    def test_shared_ninja_setup_keeps_quoting_and_exports(self):
        self.fixture("")
        sub = self.root / "source dir's test"
        sub.mkdir()
        self.root = sub
        self.put("Makefile", "export MESSAGE := two words\nall: " +
                 " ".join(f"dest{i}" for i in range(40)) +
                 "\n" + "".join(f"dest{i}: src\n\t@printf '%s' \"$$MESSAGE:{i}\" > $@\n"
                                  for i in range(40)))
        self.put("src", "")
        for mode in MODES[1:]:
            self.build(mode, "all")
            for i in range(40):
                self.assertEqual(self.read(f"dest{i}"), f"two words:{i}")
            graph = self.read(".openmktr/build.ninja" if mode == ("build",) else "build.ninja")
            self.assertLess(graph.count("if [ -r "), 6)
            before = (self.root / "dest1").stat().st_mtime_ns
            self.build(mode, "all")
            self.assertEqual((self.root / "dest1").stat().st_mtime_ns, before)
            for i in range(40):
                (self.root / f"dest{i}").unlink()

    def test_chain_explanation_and_live_trace(self):
        self.fixture("all: out\nout: intermediate\n\t@cp $< $@\nintermediate: src\n\t@cp $< $@\n")
        self.put("src", "value")
        for mode in MODES[:2]:
            self.build(mode, "all")
            self.put("src", "changed")
            report = json.loads(self.run_tool(BIN, *mode, "--why", "--json", "out").stdout)
            node = next(x for x in report["targets"] if x["target"] == "out")
            self.assertEqual(node["reason_code"], "changed_input")
            self.assertEqual(node["cause_path"], ["out", "intermediate", "src"])
            result = self.run_tool(BIN, *mode, "--trace", "out")
            self.assertIn("out", result.stderr)
            self.assertEqual(self.read("out"), "changed")


if __name__ == "__main__":
    unittest.main()

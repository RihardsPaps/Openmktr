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
MODES = ((), ("--ninja",), ("--emit-ninja=.",))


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

    def test_automatic_goal_order_survives_include_restart(self):
        self.fixture("include config.mk\nconfig.mk: ; @touch $@\n"
                     "clean: ; @sleep .1; rm -f product\nall: ; @touch product\n")
        self.run_tool(BIN, "clean", "all")
        self.assertTrue((self.root / "product").exists())

    def test_export_rejects_execution_modes(self):
        self.fixture("out:\n\t@touch out\n")
        for flag in ("-q", "-t", "-n"):
            self.run_tool(BIN, "--emit-ninja=graph", flag, "out", status=2)
            self.assertEqual(list(self.root.iterdir()), [self.root / "Makefile"])

    def test_phony_collision_and_failure_cleanup(self):
        for mode in MODES:
            for j in (1, 4):
                with self.subTest(mode=mode, j=j):
                    self.fixture(".DELETE_ON_ERROR:\n.PHONY: task\n"
                                 "task: input input | order\n\t@echo \"$?\" > seen\n\t@false\n")
                    self.put("task", "keep")
                    self.put("order", "")
                    os.utime(self.put("input", ""), (1, 1))
                    self.build(mode, j=j, fail=True)
                    self.assertEqual(self.read("seen"), "input\n")
                    self.assertEqual(self.read("task"), "keep")

    def test_failed_symlink_output_only_unlinks_changed_target(self):
        for mode in MODES:
            for policy in ("changed", "unchanged", "precious", "dangling"):
                with self.subTest(mode=mode, policy=policy):
                    self.fixture(".DELETE_ON_ERROR:\n" +
                                 (".PRECIOUS: result\n" if policy == "precious" else "") +
                                 "result: input\n" +
                                 ("\t@echo partial > $@\n" if policy != "unchanged" else "") +
                                 "\t@false\n")
                    os.utime(self.put("input", "new"), (10, 10))
                    if policy != "dangling":
                        os.utime(self.put("actual", "old"), (1, 1))
                    link = self.root / "result"
                    link.symlink_to("actual")
                    self.build(mode, "result", fail=True)
                    self.assertEqual(self.read("actual"), "old" if policy == "unchanged" else "partial\n")
                    self.assertEqual(link.is_symlink(), policy in ("unchanged", "precious"))

    def test_silent_noop_still_expands_and_respects_dry_run(self):
        self.fixture(".PHONY: all\nall:\n\t@:\n\t:\n")
        self.assertEqual(self.run_tool(BIN).stdout, ":\n")
        self.assertEqual(self.run_tool(BIN, "-n").stdout, ":\n:\n")
        self.assertEqual(self.run_tool(BIN, "-s").stdout, "")
        self.run_tool(BIN, "-q", status=1)

    def test_optional_include_cache_rechecks_absence_and_implicit_producers(self):
        self.fixture("CC := false\nall: out\nout: in\n\t@cp $< $@\n"
                     "-include missing.d deps.mk\n")
        self.put("in", "one")
        self.put("deps.mk", "unused.h:\n")

        def reused(status=0):
            return "Validated graph reused" in self.run_tool(
                BIN, "--profile", status=status).stderr

        self.assertFalse(reused())
        self.assertTrue(reused())
        self.put("missing.d", "newer.h:\n")
        self.assertFalse(reused())
        self.assertTrue(reused())
        (self.root / "missing.d").unlink()
        self.assertFalse(reused())
        self.assertTrue(reused())
        self.put("missing.d.c", "make can now remake the include")
        result = self.run_tool(BIN, "--profile")
        self.assertNotIn("Validated graph reused", result.stderr)
        self.assertIn("missing.d.c", result.stdout)
        self.assertIn("[missing.d] Error", result.stderr)

    def test_parallel_cache_rechecks_last_input_and_missing_outputs(self):
        names = [f"out{i}" for i in range(2050)]
        self.fixture(".PHONY: all\nall: " + " ".join(names) + "\n" +
                     " ".join(names) + ": input\n\t@cp $< $@\n")
        os.utime(self.put("input", "expected"), (1, 1))
        for name in names:
            self.put(name, "old")
        self.run_tool(BIN, "-j4", "--profile")
        self.assertIn("Validated graph reused", self.run_tool(BIN, "-j4", "--profile").stderr)
        (self.root / names[-1]).unlink()
        self.run_tool(BIN, "-j4", "--profile")
        self.assertEqual(self.read(names[-1]), "expected")
        self.assertEqual(self.read(names[0]), "old")

    def test_dependency_flags_and_temporary_depfiles(self):
        for options, after in (("-MT custom", ""), ("-MQcustom", ""),
                               ("-MT 'a.o a.d'", ""), ("", "\t@mv -f a.d a.Po\n"),
                               ("-MT custom", "\t@echo 'custom: a.c' > a.d\n")):
            with self.subTest(options=options, after=after):
                self.fixture("a.o: a.c\n\t@clang -MMD -MF a.d " + options +
                             " -c $< -o ./$@\n" + after)
                self.put("a.c", '#include "value.h"\nint n = VALUE;\n')
                self.put("value.h", "#define VALUE 1\n")
                self.run_tool(BIN)
                self.run_tool(BIN, "-q")
                self.put("value.h", "#define VALUE 2\n")
                self.run_tool(BIN, "-q", status=1)
                self.run_tool(BIN)
                self.run_tool(BIN, "-q")

    def test_ignored_compile_failure_never_certifies_old_object(self):
        self.fixture("a.o: a.c\n\t-@clang $(OPT) -c $< -o $@\n")
        self.put("a.c", "int n;\n")
        self.run_tool(BIN)
        self.run_tool(BIN, "-q")
        invalid = "OPT=-not-a-real-flag"
        self.run_tool(BIN, invalid)
        self.run_tool(BIN, "-q", invalid, status=1)
        self.assertIn("ignored", self.run_tool(BIN, invalid).stderr)

    def test_dependency_stream_preserves_adjacent_files(self):
        for mode in MODES:
            for flags in ("", "-MMD -MF a.d", "-MMD -MF /dev/null"):
                with self.subTest(mode=mode, flags=flags):
                    self.fixture(f"a.o: a.c\n\t@clang {flags} -c $< -o ./$@\n")
                    self.put("a.c", '#include "value.h"\nint n = VALUE;\n')
                    self.put("value.h", "#define VALUE 1\n")
                    self.put("a.d.tmp", "keep")
                    self.build(mode)
                    obj = self.root / "a.o"
                    first = obj.stat().st_mtime_ns
                    self.build(mode)
                    self.assertEqual(obj.stat().st_mtime_ns, first)
                    self.assertEqual(self.read("a.d.tmp"), "keep")
                    if "/dev/null" not in flags:
                        self.put("value.h", "#define VALUE 2\n")
                        self.build(mode)
                        self.assertNotEqual(obj.stat().st_mtime_ns, first)

    def test_shuffle_preserves_inputs_barriers_and_seed(self):
        self.fixture("all: a b c d\n\t@echo '$^ $<' >> ran\n"
                     "a b c d:\n\t@echo $@ >> ran\n")
        def order(*args):
            self.put("ran", "")
            self.run_tool(BIN, "-j1", *args)
            return self.read("ran")
        self.assertEqual(order("--shuffle=reverse"), "d\nc\nb\na\na b c d a\n")
        self.assertEqual(order("--shuffle=reverse", "d", "b", "a"), "a\nb\nd\n")
        self.assertEqual(order("--shuffle=57"), order("--shuffle=57"))
        self.env["MAKEFLAGS"] = "--shuffle=reverse"
        self.assertEqual(order("--shuffle=none"), "a\nb\nc\nd\na b c d a\n")
        for guard in ("all: a b .WAIT c d\n", ".NOTPARALLEL:\nall: a b c | d\n"):
            self.put("Makefile", guard + "a b c d:\n\t@echo $@ >> ran\n")
            self.assertEqual(order("--shuffle=reverse"), "a\nb\nc\nd\n")
        self.put("Makefile", "all:\n\t@$(MAKE) -f child.mk\n")
        self.put("child.mk", "sub: a b c\na b c:\n\t@echo $@ >> ran\n")
        self.assertEqual(order("--shuffle=reverse"), "c\nb\na\n")
        self.assertEqual(order("--shuffle=none"), "a\nb\nc\n")
        self.assertNotIn("reproduce", self.run_tool(BIN, "--shuffle=xyz", status=2).stderr)
        self.assertRegex(self.run_tool(BIN, "--shuffle", "missing", status=2).stderr,
                         r"reproduce with --shuffle=\d+")

    def test_compatibility_inspection_never_runs_producers(self):
        self.fixture("all: input\n\t+@touch ran\ninput:\n\t@touch input\n"
                     "special twin:\n\t@$(if 1,$(eval NAME=ok))touch $@\n"
                     "unknown: absent\n")
        def report(goal, status=0):
            return json.loads(self.run_tool(BIN, "--check-compat", "--json", goal,
                                            status=status).stdout)
        self.assertEqual(report("all")["recommendation"], "either")
        for flag in ("--shuffle=reverse", "--jobserver-style=pipe", "-q"):
            result = self.run_tool(BIN, "--check-compat", "--json", flag, "all")
            self.assertEqual(json.loads(result.stdout)["recommendation"], "direct")
        goals = ("special", "twin")
        summary = self.run_tool(BIN, "--check-compat", *goals).stdout
        self.assertEqual(summary.count("$(eval)"), 1)
        self.assertIn("1 more finding", summary)
        self.assertIn("--json", summary)
        detail = self.run_tool(BIN, "--check-compat", "--json", *goals)
        self.assertCountEqual(json.loads(detail.stdout)["findings"], [
            {"reason": "recipe_eval", "target": goal} for goal in goals
        ])
        self.assertEqual(report("unknown", 2)["recommendation"], "incomplete")
        self.assertEqual(sorted(p.name for p in self.root.iterdir()), ["Makefile"])
        self.put("Makefile", "include generated.mk\nall:\n\t@touch ran\n"
                 "generated.mk:\n\t+@touch generated.mk\n")
        self.run_tool(BIN, "--check-compat", status=2)
        self.assertFalse((self.root / "generated.mk").exists())

    def test_auto_jobs_and_tracking_through_submake(self):
        self.fixture("all:\n\t@$(MAKE) -C sub item.o\n")
        self.put("sub/Makefile", "item.o: item.c\n\tclang -DVALUE=$(V) -c $< -o $@\n")
        self.put("sub/item.c", "int val = VALUE;\n")
        def jobs(*flags):
            return json.loads(self.run_tool(BIN, *flags, "--why", "--json", "all").stdout)["jobs"]
        self.assertEqual(jobs(), jobs("-j"))
        self.assertEqual(jobs("-j1", "--jobs"), jobs())
        self.assertEqual(jobs("-j", "-j7"), 7)
        self.run_tool(BIN, "V=1")
        obj = self.root / "sub/item.o"
        first = obj.read_bytes()
        cache = self.root / "sub/.openmktr/commands"
        receipt, = cache.iterdir()
        recorded = receipt.read_bytes()
        self.run_tool(BIN, "--no-cache", "V=2")
        self.assertNotEqual(obj.read_bytes(), first)
        self.assertEqual(receipt.read_bytes(), recorded)
        self.run_tool(BIN, "V=2")
        self.assertNotEqual(receipt.read_bytes(), recorded)
        old = obj.stat().st_mtime_ns
        self.run_tool(BIN, "V=2")
        self.assertEqual(obj.stat().st_mtime_ns, old)

        for style in ("fifo", "pipe"):
            flags = ("-j2", "--jobserver-style=" + style, "V=2")
            self.run_tool(BIN, *flags)
            old = obj.stat().st_mtime_ns
            self.run_tool(BIN, *flags)
            self.assertEqual(obj.stat().st_mtime_ns, old)

    def test_cancel_inherited_modes_and_scope_jobserver_descriptors(self):
        self.fixture("all:\n\t@$(MAKE) -f child.mk\n")
        self.put("child.mk", "all: fail ok\nfail:\n\tfalse\nok:\n\t@touch wrong\n")
        for flags in ("ks", "ksj2", "-ksOtarget"):
            self.env["MAKEFLAGS"] = flags
            result = self.run_tool(BIN, "-j1", "-S", "--no-silent", status=2)
            self.assertIn("false", result.stdout)
            self.assertFalse((self.root / "wrong").exists())
        self.put("Makefile", 'all:\n\t@echo "$$MAKEFLAGS"\n')
        for flags in ("ksj 2", "-ksl 0.5"):
            self.env["MAKEFLAGS"] = flags
            result = self.run_tool(BIN, "-j1", "-S", "--no-silent")
            self.assertNotIn(flags.split()[1], result.stdout.split())
        del self.env["MAKEFLAGS"]
        self.put("Makefile", "all:\n\t@python3 fds.py closed\n\t+@python3 fds.py open\n")
        self.put("fds.py", "import os, sys, re, stat\n"
                 "pair = re.search(r'--jobserver-auth=(\\d+),(\\d+)', os.environ['MAKEFLAGS'])\n"
                 "for fd in map(int, pair.groups()):\n"
                 "    try: live = stat.S_ISFIFO(os.fstat(fd).st_mode)\n"
                 "    except OSError: live = False\n"
                 "    assert live == (sys.argv[1] == 'open')\n")
        self.run_tool(BIN, "-j2", "--jobserver-style=pipe")

    def test_inherited_pipe_preserves_bytes_and_blocking_mode(self):
        self.fixture("all: a b c\n"
                     "a b c:\n\t@python3 -c 'import time; time.sleep(.05)' \n"
                     "broken:\n\t@false\n")
        rd, wr = os.pipe()
        try:
            os.write(wr, b"Z")
            for args in (["all"], ["-k", "broken", "all"]):
                result = subprocess.run([BIN, *args], cwd=self.root, timeout=10,
                                        env=self.env | {"MAKEFLAGS": f" -j2 --jobserver-auth={rd},{wr}"},
                                        pass_fds=(rd, wr), capture_output=True)
                self.assertEqual(result.returncode, 2 if "broken" in args else 0, result)
                self.assertTrue(os.get_blocking(rd))
                os.set_blocking(rd, False)
                self.assertEqual(os.read(rd, 5), b"Z")
                os.set_blocking(rd, True)
                os.write(wr, b"Z")
        finally:
            os.close(rd)
            os.close(wr)

    def test_switch_to_ninja_rebuilds_unknown_configuration_then_settles(self):
        for mode in MODES[1:]:
            for features in ((), ("--internal-enable-graph-optimization=pinned_recipes",)):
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
                    failure = 2 if mode in MODES[:2] else 1
                    result = self.run_tool(BIN, *mode, *flags, status=failure)
                    self.assertIn("settings.mk", result.stderr)
                    self.put("Makefile", "-include optional.mk\nsinclude local.mk\nall:\n\t@touch ran\n")
                    result = self.run_tool(BIN, *mode, *flags, "-f", "Makefile", "-f", "absent.mk", status=failure)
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
                failure = self.run_tool(BIN, *mode, status=2 if mode in MODES[:2] else 1)
                self.assertIn("need.mk", failure.stderr)
                self.assertFalse((self.root / "ran").exists())
                self.put("deps.mk", headers + "declared.mk ./need.mk:\n")
                self.run_tool(BIN, *mode)

    def test_managed_collisions_preserve_all_public_paths(self):
        for directory in (".", ".openmktr/ninja"):
            for name in ("env.sh", "ninja.sh", ".kati_stamp", "build.ninja"):
                with self.subTest(directory=directory, name=name):
                    self.fixture("all:\n\t@touch ran\n")
                    original = self.put(f"{directory}/{name}", "handwritten")
                    flags = ("--output-dir", ".") if directory == "." else ()
                    error = self.run_tool(BIN, "--ninja", *flags, "all", status=2)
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

    def test_help_matches_entry_point(self):
        self.fixture("$(shell touch ran)\n")
        for args, usage in (((), "omktr"), (("--ninja",), "omktr --ninja"),
                            (("--emit-ninja=.",), "omktr --emit-ninja=DIR")):
            with self.subTest(args=args):
                help_text = self.run_tool(BIN, *args, "--help").stdout
                self.assertEqual(help_text, self.run_tool(BIN, *args, "-h").stdout)
                self.assertTrue(help_text.startswith(f"Usage: {usage} [OPTIONS]"))
                self.assertEqual(help_text.count("Usage:"), 1)
                for flag in ("--ignore-errors", "--why", "--check-deps"):
                    self.assertEqual(help_text.count(flag), 1)
                for flag in ("--shuffle", "--check-compat", "--workspace", "--cache-info"):
                    self.assertEqual(flag in help_text, not args)
        self.assertFalse((self.root / "ran").exists())

    def test_ninja_flags_and_missing_executable(self):
        self.fixture("all:\n\t@echo ran > log\nworkspace:\n\t@echo literal > log\n")
        for args in (("--regen-debug",), ("--output-dir", "graphs"), ("--adopt-current",)):
            self.assertIn("--ninja", self.run_tool(BIN, *args, status=2).stderr)
            self.assertFalse((self.root / "log").exists())
        self.assertIn("--help", self.run_tool(BIN, "--proifle", status=2).stderr)
        self.run_tool(BIN, "workspace")
        self.assertEqual(self.read("log"), "literal\n")
        self.env["PATH"] = str(self.root)
        result = subprocess.run([BIN, "--ninja", "all"], cwd=self.root, env=self.env,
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
        for mode in ((), ("--ninja",)):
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
                outputs = [root / name for name in ("main.o", "value.o", "app")]
                built = [path.stat().st_mtime_ns for path in outputs]
                make("DESTDIR=stage", "install")
                self.assertEqual(self.run_tool(root / "stage/bin/app").stdout, "10\n")
                if not mode:
                    self.assertEqual([path.stat().st_mtime_ns for path in outputs], built)
                make("DESTDIR=stage", "uninstall")
                self.assertFalse((root / "stage/bin/app").exists())
                make("-k", "broken", "independent", status=2)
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

    def test_assume_old_in_a_prepopulated_tree(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.fixture("out: input other\n\t@echo run >> log; cp input out\n"
                             "separate: other\n\t@echo fresh > separate\n")
                for name, value, stamp in (("other", "old", 10), ("out", "old", 20),
                                           ("separate", "unknown", 20), ("input", "new", 30)):
                    os.utime(self.put(name, value), (stamp, stamp))
                self.build(mode, "-o", "input", "out", "separate")
                self.assertEqual(self.read("out"), "old")
                self.assertFalse((self.root / "log").exists())
                self.assertEqual(self.read("separate").strip(), "fresh" if mode else "unknown")
                self.build(mode, "out")
                self.assertEqual(self.read("out"), "new")
                self.put("input", "newer")
                self.build(mode, "--assume-old", "input", "out")
                self.assertEqual(self.read("log"), "run\n")
                self.put("other", "changed")
                self.build(mode, "-o", "input", "out")
                self.assertEqual(self.read("out"), "newer")
                self.assertEqual(self.read("log"), "run\nrun\n")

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
            result = self.run_tool(BIN, "--ninja", arg, "out", status=2)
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
        result = self.run_tool(BIN, "--ninja", "-n", "all")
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
        audit = [BIN, "--ninja", "--check-deps", "--fresh-scan", "--json",
                 "--ninja-missingdeps", "x.o"]
        self.assertEqual(json.loads(self.run_tool(*audit, status=2).stdout)
                         ["ninja_missingdeps"], "stale_graph")
        self.run_tool(BIN, "--ninja", "x.o")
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

    def test_one_command_and_literal_goals(self):
        goals = ("build", "workspace", "run", "compare", "monitor", "status", "write-if-changed")
        self.fixture(".PHONY: " + " ".join(goals) + "\n" +
                     " ".join(goals) + ":\n\t@echo $@ >> log\n"
                     "nested:\n\t@$(MAKE) build workspace\n")
        self.run_tool(BIN, *goals)
        self.assertEqual(self.read("log").splitlines(), list(goals))
        self.run_tool(BIN, "nested")
        # The submake inherits a fixed job limit, so either goal can finish first.
        self.assertCountEqual(self.read("log").splitlines()[len(goals):], ["build", "workspace"])
        self.assertFalse((self.root / ".openmktr/ninja/build.ninja").exists())
        help_text = self.run_tool(BIN, "--help").stdout
        for obsolete in ("--make-compat", "--engine=ninja", "--track-commands",
                         "--recursive_cache", "--enable_graph_optimization=monitor",
                         "--detect-depfiles", "--regen", "--explain", "--list"):
            self.assertNotIn(obsolete + " ", help_text)
            self.run_tool(BIN, obsolete, status=2)
        self.run_tool(BIN, "--ninja", "--emit-ninja=graph", status=2)
        self.run_tool(BIN, "--output-dir=x", "--emit-ninja=y", status=2)
        self.run_tool(BIN, "--emit-ninja=graph", "build")
        self.assertFalse((self.root / "build.ninja").exists())
        self.run_tool("sh", "graph/ninja.sh")
        self.assertEqual(self.read("log").splitlines()[-1], "build")

    def test_automatic_jobs_sequence_goals_and_share_prerequisites(self):
        self.fixture(".PHONY: clean all test shared\n"
                     "clean:\n\t@sleep .05; rm -f output\n"
                     "all test: output shared\n\t@test -f output\n"
                     "output: input\n\t@cp input output\n"
                     "shared:\n\t@echo once >> visits\n")
        self.put("input", "new")
        self.put("output", "old")
        self.run_tool(BIN, "clean", "all", "test")
        self.assertEqual(self.read("output"), "new")
        self.assertEqual(self.read("visits"), "once\n")

    def test_validated_graph_and_scoped_cache_management(self):
        self.fixture("answer: input\n\t@cp $< $@\n")
        self.put("input", "one")
        state = self.root / ".openmktr"
        for args in (("--cache-info",), ("--cache-clear",), ("--why", "answer"),
                     ("--targets",), ("-n", "answer")):
            self.run_tool(BIN, *args)
        self.assertFalse(state.exists())
        self.run_tool(BIN, "--no-cache")
        self.assertFalse(state.exists())
        self.run_tool(BIN, "--profile")
        self.assertIn("Validated graph reused", self.run_tool(BIN, "--profile").stderr)
        self.assertNotIn("Validated graph reused", self.run_tool(BIN, "--no-cache", "--profile").stderr)
        graph = state / "graph"
        self.assertIn("1 record", self.run_tool(BIN, "--cache-info").stdout)
        graph.write_bytes(graph.read_bytes()[:-4])
        self.assertNotIn("Validated graph reused", self.run_tool(BIN, "--profile").stderr)
        self.put("input", "two")
        self.run_tool(BIN, "--profile")
        self.assertEqual(self.read("answer"), "two")
        self.put(".openmktr/commands/v1-42", "unrelated")
        self.put(".openmktr/ninja/build.ninja", "owned separately")
        self.run_tool(BIN, "--cache-clear", "answer", status=2)
        self.assertTrue(graph.is_file())
        self.run_tool(BIN, "--cache-clear")
        self.assertFalse(graph.exists())
        self.assertEqual(self.read(".openmktr/commands/v1-42"), "unrelated")
        self.assertEqual(self.read(".openmktr/ninja/build.ninja"), "owned separately")
        self.assertEqual(self.read("answer"), "two")
        graph.write_text("foreign")
        self.run_tool(BIN)
        self.run_tool(BIN, "--cache-clear")
        self.assertEqual(graph.read_text(), "foreign")

    def test_compiler_budget_shared_with_submake(self):
        # The child consumes the last slot between two parent admissions.
        self.fixture("all: first.o child last.o\n.PHONY: child\n"
                     "child:\n\t@$(MAKE) middle.o\n"
                     "first.o middle.o last.o: unit.c\n\t@clang -c $< -o $@\n")
        self.put("unit.c", "int x;\n")
        folder = self.root / ".openmktr/commands"
        folder.mkdir(parents=True)
        # Hard links keep the full-size boundary test small on disk.
        for i in range(65534):
            if i % 8192 == 0:
                seed = self.put(f"seed{i}", "OMKTR_RECIPE1\n")
            os.link(seed, folder / f"v1-{i}")
        self.run_tool(BIN, "-j1")
        self.assertEqual(len(os.listdir(folder)), 65536)
        self.assertTrue((self.root / "last.o").is_file())
        self.run_tool(BIN, "-q", "last.o", status=1)
        counter = folder.parent / "command-count"
        at_limit = counter.read_bytes()
        self.run_tool(BIN, "-B", "first.o")
        self.run_tool(BIN, "-q", "first.o")
        self.assertEqual(counter.read_bytes(), at_limit)
        self.assertEqual(len(os.listdir(folder)), 65536)
        # A subsequent invocation repairs stale accounting from a real scan.
        (folder / "v1-0").unlink()
        self.run_tool(BIN, "last.o")
        self.run_tool(BIN, "-q", "last.o")
        self.assertEqual(len(os.listdir(folder)), 65536)
        self.run_tool(BIN, "--cache-clear")
        self.assertFalse(counter.exists())
        self.assertFalse(os.listdir(folder))

    def test_command_counter_preserves_unrelated_files(self):
        self.fixture("unit.o: unit.c\n\t@clang -c $< -o $@\n")
        self.put("unit.c", "int x;\n")
        path = self.put(".openmktr/command-count", "unrelated")
        for link in (False, True):
            if link:
                path.rename(self.root / "user-file")
                path.symlink_to("../user-file")
            self.run_tool(BIN, "-B")
            self.run_tool(BIN, "--cache-clear")
            self.assertEqual(path.is_symlink(), link)
            self.assertEqual(path.read_text(), "unrelated")

    def test_cache_refuses_symlinked_directory(self):
        self.fixture("out: in\n\t@cp in out\n")
        self.put("in", "data")
        self.put("elsewhere/graph", "protected")
        (self.root / ".openmktr").symlink_to("elsewhere")
        self.run_tool(BIN)
        self.run_tool(BIN, "--cache-clear", status=2)
        self.assertEqual(self.read("elsewhere/graph"), "protected")

    def test_directory_rules_require_a_dependency(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.fixture("all: docs/site/info out/result\n"
                             "docs/site/info:\n\t@mkdir -p docs/site\n\t@echo ready > $@\n"
                             "out/result: | out/\n\t@echo ready > $@\n"
                             "%/:\n\t@test '$@' = out/\n\t@mkdir $@\n\t@echo $@ >> log\n")
                self.build(mode)
                self.assertEqual(self.read("log"), "out/\n")
                self.assertEqual(self.read("docs/site/info"), "ready\n")
                self.assertEqual(self.read("out/result"), "ready\n")

    def test_implicit_header_capture(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.fixture("all: app other.o\napp: unit.o\n\t@clang $< -o $@\n"
                             "%.o: %.c\n\t@clang -c $<\n")
                self.put("unit.c", '#include "nested.h"\n#include <stdio.h>\n'
                         'int main(void) {printf("%d", VALUE);}\n')
                self.put("nested.h", '#include "value file.h"\n')
                self.put("other.c", "int other;\n")
                self.put("unit.d", "project data")
                h = self.put("value file.h", "#define VALUE 1\n")
                self.build(mode)
                self.assertEqual(self.run_tool("./app").stdout, "1")
                stamps = {name: (self.root / name).stat().st_mtime_ns
                          for name in ("other.o", "unit.o")}
                self.build(mode)
                for name, stamp in stamps.items():
                    self.assertEqual((self.root / name).stat().st_mtime_ns, stamp)
                stamp = h.stat().st_mtime_ns
                h.write_text("#define VALUE 2\n")
                if not mode:
                    os.utime(h, ns=(stamp, stamp))
                    self.run_tool(BIN, "-q", status=1)
                    dry = self.run_tool(BIN, "-n")
                    self.assertNotIn("-MMD", dry.stdout)
                    self.assertEqual(self.run_tool("./app").stdout, "1")
                self.build(mode)
                self.assertEqual(self.run_tool("./app").stdout, "2")
                self.assertEqual((self.root / "other.o").stat().st_mtime_ns, stamps["other.o"])
                self.assertEqual(self.read("unit.d"), "project data")
                self.assertFalse(list((self.root / ".openmktr").glob(".deps-*")))

    def test_failed_compile_never_commits_header_record(self):
        self.fixture("a.o: a.c\n\t@clang -c a.c\n")
        self.put("a.c", '#include "v.h"\nint n = VALUE;\n')
        header = self.put("v.h", "#define VALUE 42\n")
        self.run_tool(BIN)
        header.unlink()
        self.run_tool(BIN, "-q", status=1)
        self.run_tool(BIN, status=2)
        self.assertFalse(list((self.root / ".openmktr").glob(".deps-*")))
        self.run_tool(BIN, "-q", status=1)
        header.write_text("#define VALUE 43\n")
        self.run_tool(BIN)
        self.run_tool(BIN, "-q")

    def test_install_exports_and_actual_compiler_inputs(self):
        self.fixture("all: unit.o\nunit.o: unit.c\n\t@cat message\n"
                     "\t@clang $(CFLAGS) -c $<\ninstall: unit.o\n\t@cp $< $(PREFIX)\n")
        self.put("unit.c", "int n;\n")
        self.put("message", "compiling")
        self.run_tool(BIN)
        obj = self.root / "unit.o"
        before = obj.stat().st_mtime_ns
        self.run_tool(BIN, "DESTDIR=stage", "PREFIX=installed", "prefix=local", "install")
        self.assertEqual(before, obj.stat().st_mtime_ns)
        self.assertEqual(obj.read_bytes(), (self.root / "installed").read_bytes())
        self.run_tool(BIN, "-q")
        self.run_tool(BIN, "CFLAGS=-O2", "-q", status=1)
        self.run_tool(BIN, "CPATH=include", "-q", status=1)

    def test_prefix_can_still_change_a_compile_or_companion_step(self):
        self.fixture("a.o: a.c\n\t@clang -DV=$(PREFIX) -c $<\n"
                     "b.o: a.c\n\t@clang -c $< -o $@\n\t@echo $$PREFIX > message\n")
        self.put("a.c", "#ifndef V\n#define V 0\n#endif\nint n = V;\n")
        self.run_tool(BIN, "PREFIX=1", "a.o", "b.o")
        before = (self.root / "a.o").read_bytes()
        self.run_tool(BIN, "PREFIX=2", "a.o", "b.o")
        self.assertNotEqual(before, (self.root / "a.o").read_bytes())
        self.assertEqual(self.read("message"), "2\n")

    def test_compiler_depfile_and_nonexecuting_queries(self):
        self.fixture("unit.o: unit.c\n\t@clang $(CFLAGS) -MMD -MF unit.d -c $< -o $@\n"
                     "\t@echo compile >> visits\n")
        self.put("unit.c", '#include "value.h"\nint n = VALUE;\n')
        header = self.put("value.h", "#define VALUE 1\n")
        self.run_tool(BIN)
        self.run_tool(BIN, "-j2")
        self.run_tool(BIN, "-q")
        stamp = header.stat().st_mtime_ns
        header.write_text("#define VALUE 2\n")
        os.utime(header, ns=(stamp, stamp))
        self.run_tool(BIN, "-q", status=1)
        for flags, reason in (([], "compiler inputs"), (["CFLAGS=-O1"], "compiler command")):
            report = self.run_tool(BIN, "--why", "--json", *flags)
            item = json.loads(report.stdout)["targets"][-1]
            self.assertEqual(item["reason_code"], "compiler_changed")
            self.assertIn(reason, item["decision"])
        self.assertEqual(self.read("visits"), "compile\n")
        self.run_tool(BIN)
        self.run_tool(BIN, "-q")
        self.assertEqual(self.read("visits"), "compile\ncompile\n")
        self.run_tool(BIN, "--cache-clear")
        self.run_tool(BIN, "-q", status=1)

    def test_current_compiler_does_not_expand_make_side_effects(self):
        for effect in ("$(shell echo extra >> side)", "$(file >>side,extra)"):
            with self.subTest(effect=effect):
                self.fixture("a.o: a.c\n\t@" + effect + "clang -c a.c -o a.o\n")
                self.put("a.c", "int x;\n")
                self.run_tool(BIN)
                self.run_tool(BIN)
                self.run_tool(BIN, "-q")
                self.assertEqual(self.read("side"), "extra\n")

    def test_target_append_follows_replaced_global(self):
        for change, expected in ((":= new", "new suffix"),
                                 ("+= more", "hello more suffix")):
            with self.subTest(change=change):
                self.fixture(
                    ".PHONY: prepare\nall: prepare future.o\n"
                    f"prepare:\n\t@$(eval X {change})echo prep\n"
                    "future.o: X += suffix\nX = hello\n"
                    "future.o: future.c\n\t@echo $(X)\n")
                self.put("future.c", "")
                for args in (("-n",), ()):
                    result = self.run_tool(BIN, "-j1", *args)
                    self.assertIn(expected, result.stdout)

    def test_late_target_append_tracks_compiler_headers(self):
        self.fixture(
            "FLAGS = -DA=1\nall: prep a.o\n.PHONY: prep\n"
            "prep:\n\t@$(eval FLAGS += -DB=2):\na.o: FLAGS += -DC=3\n"
            "a.o: a.c\n\t@clang $(FLAGS) -c $< -o $@\n")
        self.put("a.c", '#include "dep.h"\nint value = A+B+C+D;\n')
        self.put("dep.h", "#define D 4\n")
        self.run_tool(BIN, "-j1")
        old = (self.root / "a.o").read_bytes()
        self.put("dep.h", "#define D 5\n")
        self.run_tool(BIN, "-j1")
        self.assertNotEqual((self.root / "a.o").read_bytes(), old)

    def test_compiler_purity_tracks_scope_and_late_global_changes(self):
        self.fixture(
            "all: a.o b.o local.o update c.o\n"
            "FLAGS = -DNUM=1\n"
            "local.o: FLAGS = $(file >>side,local)-DNUM=2\n"
            ".PHONY: update\n"
            "update:\n\t@$(eval FLAGS = $$(file >>side,global)-DNUM=3):\n"
            "%.o: %.c\n\t@clang $(FLAGS) -c $< -o $@\n")
        for name in "a b local c".split():
            self.put(name + ".c", "int value = NUM;\n")
        self.env = {name: value for name, value in self.env.items()
                    if name in ("PATH", "ASAN_OPTIONS", "UBSAN_OPTIONS")}
        self.env["HOME"] = str(self.root)
        self.run_tool(BIN, "-j1")
        self.assertEqual(self.read("side"), "local\nglobal\n")
        self.run_tool(BIN, "-j1", "--stats-json=stats.json")
        counters = json.loads(self.read("stats.json"))["counters"]
        self.assertGreater(counters.get("recipe.compiler_inspection_hits", 0), 0)
        self.assertEqual(self.read("side"), "local\nglobal\n")

    def test_compiler_staging_path_in_arguments_still_matters(self):
        self.fixture('a.o: a.c\n\t@clang -DVALUE=$(DESTDIR) -c $< -o $@\n')
        self.put("a.c", "int number = VALUE;\n")
        self.run_tool(BIN, "DESTDIR=1")
        output = self.root / "a.o"
        before = output.read_bytes()
        self.run_tool(BIN, "DESTDIR=2")
        self.assertNotEqual(before, output.read_bytes())

    def test_direct_command_tracking(self):
        self.fixture("app: app.c\n\t@clang -DVALUE=$(VALUE) $< -o $@\n\t@echo run >> log\n")
        self.put("app.c", '#include <stdio.h>\nint main(void){printf("%d",VALUE);}\n')
        for value in (1, 1, 2, 2):
            self.build((), "app", f"VALUE={value}")
            self.assertEqual(self.run_tool("./app").stdout, str(value))
        self.assertEqual(self.read("log"), "run\nrun\n")
        self.run_tool(BIN, "-q", "app", "VALUE=3", status=1)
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
        self.build((), "--stat-logs=off", "--stats-json=report.json", "all")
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
            graph = self.read(".openmktr/ninja/build.ninja" if mode == ("--ninja",) else "build.ninja")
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

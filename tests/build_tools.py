#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Black-box checks of the public Direct and managed Ninja entry points."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()
MODES = ((), ("--ninja",))


class BuildTools(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("MAKE", "KATI_", "OMKTR_"))}

    def invoke(self, *args, status=0, **env):
        result = subprocess.run([BINARY, *args], cwd=self.root, env=self.env | env,
                                capture_output=True, text=True, timeout=15)
        self.assertEqual(result.returncode, status, (args, result.stdout, result.stderr))
        return result

    def test_ignore_errors_executes_and_dry_run_does_not(self):
        (self.root / "Makefile").write_text("all:\n\t@false\n\t@printf made > out\n")
        for mode in MODES:
            self.invoke(*mode, "-n", "all")
            self.assertFalse((self.root / "out").exists())
            for flags, env in [(("-i",), {}), (("-si",), {}), (("--ignore-errors",), {}),
                               ((), {"MAKEFLAGS": "i"})]:
                with self.subTest(mode=mode, flags=flags):
                    self.invoke(*mode, "--strict-compat", *flags, "all", **env)
                    self.assertEqual((self.root / "out").read_text(), "made")
                    (self.root / "out").unlink()

    def test_recursive_build_goal_and_explicit_subdirectory(self):
        (self.root / "Makefile").write_text(
            "all:\n\t@printf wrong > out\nentry:\n\t@$(MAKE) build\n"
            "build:\n\t@printf right > out\nnested:\n\t@$(MAKE) --ninja -C sub all\n")
        sub = self.root / "sub"
        sub.mkdir()
        (sub / "Makefile").write_text("all:\n\t@touch ran\n")
        for mode in MODES:
            for jobs in ("-j1", "-j4"):
                self.invoke(*mode, jobs, "entry")
                self.assertEqual((self.root / "out").read_text(), "right")
                (self.root / "out").unlink()
            self.invoke(*mode, "nested")
            self.assertTrue((sub / ".openmktr/ninja/build.ninja").is_file())
            (sub / "ran").unlink()
        self.invoke("--", "build")
        self.assertEqual((self.root / "out").read_text(), "right")

    def test_aliases_prefix_reset_and_forced_rebuild(self):
        project = self.root / "sub"
        project.mkdir()
        (project / "rules.mk").write_text(
            ".RECIPEPREFIX := >\nall: out\nout: source\n>@printf '$(CC)A' >> out\n"
            ".RECIPEPREFIX =\nreset:\n\t@printf B >> out\n")
        (project / "source").touch()
        for mode in MODES:
            args = (*mode, "--jobs=2", "--directory=sub", "--file=rules.mk", "-rR", "-Otarget")
            self.invoke(*args, "all")
            self.invoke(*args, "all")
            self.assertEqual((project / "out").read_text(), "A")
            self.invoke(*args, "-B", "all")
            self.assertEqual((project / "out").read_text(), "AA")
            self.invoke(*mode, "--jobs", "2", "--directory", "sub", "--makefile", "rules.mk",
                        "--no-builtin-variables", "--no-builtin-rules", "--always-make",
                        "-Oline", "all", "reset", "-j1")
            self.assertEqual((project / "out").read_text(), "AAAB")
            (project / "out").unlink()

    def test_editor_database_and_forced_dry_run(self):
        (self.root / "Makefile").write_text("all: result\nresult: input\n\t@cp input result\n")
        (self.root / "input").write_text("old")
        (self.root / "result").write_text("current")
        output = self.invoke("--print-data-base", "--no-builtin-variables",
                             "--no-builtin-rules", "--question").stdout
        self.assertIn("# Files\n", output)
        self.assertIn("result: input\n", output)
        self.assertIn("# Finished Make data base", output)
        preview = self.invoke("--dry-run", "--always-make", "--keep-going", "--print-directory")
        self.assertIn("Entering directory", preview.stdout)
        self.assertIn("cp input result", preview.stdout)
        self.assertEqual((self.root / "result").read_text(), "current")
        for _ in range(2):
            output = self.invoke("--ninja", "-w", "all").stdout
            self.assertEqual(output.count("Entering directory"), 1)
            self.assertEqual(output.count("Leaving directory"), 1)

    def test_target_inventory_and_json_explanation(self):
        (self.root / "Makefile").write_text(
            "$(info extra output)\ninclude extra.mk\n.PHONY: all clean\n"
            ".DEFAULT_GOAL := all\nall: x | setup\n\t+@touch ran\n"
            "setup:\n\t@touch setup\n%.obj: %.c\n\t@false\n")
        (self.root / "extra.mk").write_text("x:\n\t@touch x\n")
        for mode in MODES:
            targets = json.loads(self.invoke(*mode, "--targets", "--json").stdout)["targets"]
            rows = {row["name"]: row for row in targets}
            self.assertEqual(set(rows), {"all", "clean", "setup", "x"})
            self.assertTrue(rows["all"]["default"])
            self.assertTrue(rows["clean"]["phony"])
            self.assertEqual(rows["x"]["file"], "extra.mk")
            self.assertEqual(rows["all"]["order_only"], ["setup"])
            report = json.loads(self.invoke(*mode, "--why", "--json", "all").stdout)
            self.assertIn("outdated", report["targets"][-1]["decision"])
            self.assertFalse((self.root / "ran").exists())
            self.assertFalse((self.root / "setup").exists())

    def test_real_compiler_dependency_miss_and_repair(self):
        makefile = self.root / "Makefile"
        body = ("all: main.o\nmain.o: main.c | config.h\n"
                "\t@clang -D'MSG=\"a b\"' -MMD -MP -MF main.d -c $< -o $@\n")
        header = self.root / "config.h"
        (self.root / "main.c").write_text('#include "config.h"\nint value = VALUE;\n')
        obj = self.root / "main.o"
        for mode in MODES:
            makefile.write_text(body)
            header.write_text("#define VALUE 1\n")
            self.invoke(*mode, "--compdb", "main.o")
            row, = json.loads((self.root / "compile_commands.json").read_text())
            self.assertEqual(row["file"], "main.c")
            self.assertEqual(row["directory"], str(self.root))
            self.assertEqual(row["output"], "main.o")
            self.assertIn('-DMSG="a b"', row["arguments"])
            self.assertFalse(obj.exists())
            self.invoke(*mode, "--check-deps", "main.o", status=2)
            self.invoke(*mode, "main.o")
            original = obj.read_bytes()
            audit = self.invoke(*mode, "--check-deps", "--json", "main.o", status=1)
            # Clang can inject additional headers (e.g. Gentoo fortify).
            # -MP emits an empty rule for every header, excluding main.c.
            missing = json.loads(audit.stdout)["checks"][0]["missing"]
            records = (self.root / "main.d").read_text().splitlines()
            self.assertIn("config.h", missing)
            self.assertCountEqual(missing, [line[:-1] for line in records if line.endswith(":")])
            self.assertIn("-include main.d",
                          self.invoke(*mode, "--check-deps", "main.o", status=1).stdout)
            makefile.write_text(body + "-include main.d\n")
            self.invoke(*mode, "--check-deps", "main.o")
            header.write_text("#define VALUE 2\n")
            # Only the header is newer than the object.
            old = obj.stat().st_mtime_ns - 1000000
            os.utime(self.root / "main.c", ns=(old - 1000000, old - 1000000))
            os.utime(obj, ns=(old, old))
            self.invoke(*mode, "main.o")
            self.assertNotEqual(obj.read_bytes(), original)
            obj.unlink()
            (self.root / "main.d").unlink()

    def test_dependency_files_are_literal_and_bound_to_the_output(self):
        (self.root / "Makefile").write_text(
            "out.o: a.c\n\t@clang -MMD -MF out.d -c a.c -o out.o\n")
        (self.root / "a.c").touch()
        depfile = self.root / "out.d"
        for mode in MODES:
            for record in ("different.o: input.h\n", "out.o: $(shell touch ran)\n"):
                depfile.write_text(record)
                self.invoke(*mode, "--check-deps", status=2)
                self.assertFalse((self.root / "ran").exists())
            depfile.write_text("out.o: a.c \\\n  escaped\\ header.h\nescaped\\ header.h:\n")
            result = self.invoke(*mode, "--check-deps", "--json", status=1)
            self.assertEqual(json.loads(result.stdout)["checks"][0]["missing"], ["escaped header.h"])

    def test_dependency_coverage_requires_the_compiler_input(self):
        (self.root / "Makefile").write_text(
            "out.o: inc.h\n\t@clang -MMD -MF out.d -c actual.c -o out.o\n")
        for path in ("out.o", "inc.h"):
            (self.root / path).touch()
        (self.root / "out.d").write_text("out.o: inc.h\n")
        for mode in MODES:
            result = self.invoke(*mode, "--check-deps", "--strict-coverage", "--json", status=2)
            report = json.loads(result.stdout)
            self.assertEqual(report["coverage_percent"], 0)
            self.assertCountEqual(report["checks"][0]["evidence_warnings"],
                                  ["missing_source", "source_absent_from_record"])

    def test_recursive_coverage_is_aggregated_without_a_shell(self):
        trap = self.root / "env"
        trap.write_text("#!/bin/sh\ntouch env-ran\nexit 1\n")
        trap.chmod(0o755)
        self.env["PATH"] = str(self.root) + ":" + self.env["PATH"]
        (self.root / "Makefile").write_text(
            "all:\n\t@$(MAKE) -C 'sub dir' child\n\t@clang -c parent.c -o parent.o\n")
        child = self.root / "sub dir"
        child.mkdir()
        (child / "Makefile").write_text(
            "child:\n\t@clang -c child.c -o child.o\n\t@badwrapper cc -c other.c -o other.o\n")
        for mode in MODES:
            args = (*mode, "--compdb=-", "--compdb-recursive")
            result = self.invoke(*args, "--min-coverage=66")
            self.assertIn("2/3 (66%)", result.stderr)
            self.assertCountEqual([e["file"] for e in json.loads(result.stdout)],
                                  ["parent.c", "child.c"])
            self.assertEqual(self.invoke(*args, "--min-coverage=67", status=2).stdout, "")
            self.assertFalse((self.root / "env-ran").exists())

    def test_recursive_probe_stops_at_cycles_and_nonliteral_invocations(self):
        (self.root / "Makefile").write_text(
            "all:\n\t@$(MAKE) -C . all\n\t@$(MAKE) all && touch ran\n")
        for mode in MODES:
            result = self.invoke(*mode, "--compdb=-", "--compdb-recursive",
                                 "--strict-coverage", status=2)
            self.assertIn("unresolved submake", result.stderr)
            self.assertLess(result.stderr.count("unresolved submake"), 5)
            self.assertFalse((self.root / "ran").exists())

    def test_explain_bounds_cause_paths_and_preserves_shortest(self):
        (self.root / "Makefile").write_text(
            "all: t0 short\n\t@touch $@\nshort:\n\t@touch $@\n"
            + "".join(f"t{i}: t{i+1}\n\t@touch $@\n" for i in range(80))
            + "t80:\n\t@touch $@\n")
        for mode in MODES:
            rows = json.loads(self.invoke(*mode, "--why", "--json").stdout)["targets"]
            by_target = {row["target"]: row for row in rows}
            self.assertEqual(by_target["all"]["cause_path"], ["all", "short"])
            self.assertFalse(by_target["all"]["cause_path_truncated"])
            self.assertTrue(by_target["t0"]["cause_path_truncated"])
            self.assertEqual(by_target["t0"]["cause_path"], [f"t{i}" for i in range(32)])

    def test_completion_avoids_dynamic_definitions_and_unbounded_nesting(self):
        makefile = self.root / "Makefile"
        makefile.write_text(
            "define\tBODY\nfake:\nendef\n.PHONY: clean $(shell touch ran) install\n"
            "ifeq\t(a,b)\nno:\nelse ifneq (a,b)\nyes:\nelse\nno2:\nendif\n"
            "ifeq ($(x),x)\nmaybe:\nelse\nalso:\nendif\n"
            + "ifdef x\n" * 8000 + "ok:\n" + "endif\n" * 8000 + "last:")
        self.assertCountEqual(self.invoke("--complete").stdout.splitlines(),
                              ["clean", "yes", "maybe", "also", "ok", "last"])
        self.assertFalse((self.root / "ran").exists())
        makefile.write_text("## text\x1b[31m\nsafe:\n")
        for mode in MODES:
            self.assertIn(r"text\x1b[31m", self.invoke(*mode, "--describe").stdout)
            output = self.invoke(*mode, "--describe", "--json").stdout
            self.assertEqual(json.loads(output)["targets"][0]["description"], "text\x1b[31m")

    def test_compdb_skips_shell_and_preserves_argv(self):
        (self.root / "Makefile").write_text(
            "all:\n\t@touch ran && cc -c unsafe.c\n\tccache clang++ -c 'dir/a b.cc' -o 'a b.o'\n")
        for mode in MODES:
            result = self.invoke(*mode, "--compdb=-")
            entry, = json.loads(result.stdout)
            self.assertEqual(entry["arguments"], ["ccache", "clang++", "-c", "dir/a b.cc", "-o", "a b.o"])
            self.assertIn("1 other or unsupported", result.stderr)
            self.assertFalse((self.root / "ran").exists())

    def test_profile_and_job_precedence(self):
        (self.root / "Makefile").write_text("all:\n\t@echo $(MAKEFLAGS) > jobs\n")
        for mode in MODES:
            for args, env, jobs in [((), {"KATI_JOBS": "5"}, 5),
                                    ((), {"KATI_JOBS": "5", "MAKEFLAGS": "-j3"}, 3),
                                    (("-j2",), {"MAKEFLAGS": "-j3"}, 2)]:
                result = self.invoke(*mode, *args, "--profile", "all", **env)
                self.assertIn(f"jobs={jobs}", result.stderr)
                self.assertIn("Ninja execution time" if mode else "Direct total", result.stderr)
                self.assertIn(f"-j{jobs}", (self.root / "jobs").read_text())

    def test_force_recreates_missing_implicit_intermediate_before_consumer(self):
        (self.root / "Makefile").write_text(
            "%.out: %.mid\n\t@cat $< > $@\n\t@echo parent >> $*.log\n"
            "%.mid: %.src\n\t@cp $< $@\n\t@echo middle >> $*.log\n")
        for mode in MODES:
            for jobs in (1, 4):
                with self.subTest(mode=mode, jobs=jobs):
                    name = f"chain{len(mode)}-{jobs}"
                    (self.root / f"{name}.src").write_text("source\n")
                    mid = self.root / f"{name}.mid"
                    out = self.root / f"{name}.out"
                    log = self.root / f"{name}.log"
                    args = (*mode, f"-j{jobs}", out.name)
                    self.invoke(*args)
                    self.assertFalse(mid.exists())
                    self.invoke(*args)
                    self.assertEqual(log.read_text(), "middle\nparent\n")
                    self.invoke(*args, "-B")
                    self.assertEqual(out.read_text(), "source\n")
                    self.assertEqual(log.read_text(), "middle\nparent\n" * 2)
                    self.assertFalse(mid.exists())

    def test_forced_include_remake_does_not_restart_forever(self):
        (self.root / "Makefile").write_text(
            "include config.mk\nconfig.mk:\n\t@echo VALUE=done > $@\n"
            "all:\n\t@echo $(VALUE) > result\n")
        for mode in MODES:
            (self.root / "config.mk").write_text("VALUE=old\n")
            self.invoke(*mode, "-B", "all")
            self.assertEqual((self.root / "result").read_text(), "done\n")

    def test_recursive_explicit_same_directory_does_not_wait_for_parent(self):
        (self.root / "Makefile").write_text(
            "all:\n\t@$(MAKE) --ninja -C . sub\nsub:\n\t@touch ran\n")
        child = subprocess.run([BINARY, "--ninja", "all"], cwd=self.root, env=self.env,
                               text=True, capture_output=True, timeout=5)
        self.assertNotEqual(child.returncode, 0)
        self.assertIn("active parent directory", child.stderr + child.stdout)

    def test_completion_never_evaluates_makefile(self):
        (self.root / "Makefile").write_text(
            "$(shell touch ran)\ninclude extra.mk\nall build clean: x\n\t@touch also-ran\n"
            "var := foo\n$(generated):\n")
        self.assertEqual(self.invoke("--complete").stdout.splitlines(), ["all", "build", "clean"])
        for shell in ("fish", "zsh"):
            script = self.invoke("--completion=" + shell).stdout
            self.assertIn("omktr --complete", script)
            self.assertNotIn("build", script)
            self.assertEqual(script.count("check-compat"), 1)
        self.assertFalse((self.root / "ran").exists())

    def test_comparison_help_needs_no_external_oracle(self):
        result = self.invoke("--compare", "--help")
        self.assertIn("usage: omktr --compare", result.stdout)
        self.assertNotIn("--omktr OMKTR", result.stdout)
        self.assertIn("--source", result.stdout)
        self.assertIn("--artifact", result.stdout)

    def test_identity(self):
        for mode in MODES:
            self.assertEqual(json.loads(self.invoke(*mode, "--version-json").stdout)["name"], "omktr")
            self.assertIn("GNU Make 4.2.1", self.invoke(*mode, "--version").stdout)

    def test_build_explains_the_managed_graph_without_rebuilding(self):
        (self.root / "Makefile").write_text("out: in\n\t@cp in out\n")
        (self.root / "in").write_text("original")
        self.invoke("--ninja", "out")
        stamp = self.root / ".openmktr/ninja/.kati_stamp"
        before = stamp.stat().st_mtime_ns
        (self.root / "in").write_text("changed")
        os.utime(self.root / "out", (1, 1))
        result = self.invoke("--ninja", "--why", "out")
        self.assertIn("Regeneration: recorded inputs unchanged", result.stdout)
        self.assertIn("Outdated prerequisite: in", result.stdout)
        detail = json.loads(self.invoke("--ninja", "--why", "--json", "out").stdout)
        self.assertFalse(detail["regeneration_required"])
        self.assertIn("ninja explain:", detail["ninja"])
        self.assertIn("in", detail["targets"][-1]["outdated_prerequisites"])
        self.assertEqual(stamp.stat().st_mtime_ns, before)
        self.assertEqual((self.root / "out").read_text(), "original")


if __name__ == "__main__":
    unittest.main()

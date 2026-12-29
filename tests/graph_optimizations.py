#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Behavioral coverage for graph reuse, imports, monitors and output publication."""
import json
import os
from graph_features import ALL_FEATURES, graph_flags
import platform
from pathlib import Path
import signal
import shutil
import socket
import struct
import re
import subprocess
import sys
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class GraphOptimizations(unittest.TestCase):
    def test_unimplemented_capsule_controls_refuse_active_use(self):
        self.makefile('.PHONY: all\nall:\n\t@:\n')
        for option in ('--internal-capsule-validation=closed-world',
                       '--internal-capsule-refresh=delta'):
            with self.subTest(option=option):
                result = self.run_tool('--internal-graph-capsules=reuse',
                                       '--internal-capsule-engine=arena', option,
                                       'all', check=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('not implemented yet', result.stdout)

    def test_journal_without_monitor_falls_back(self):
        self.makefile('.PHONY: all\nall:\n\t@printf ok > result\n')
        self.run_tool('--internal-graph-capsules=reuse', '--internal-capsule-engine=arena',
                      '--internal-capsule-validation=journal', '-j1', 'all')
        self.assertEqual((self.root / 'result').read_text(), 'ok')

    def test_arena_controls_fall_back_in_direct_and_ninja_modes(self):
        self.makefile('.PHONY: all\nall:\n\t@printf ok > result\n')
        options = ('--internal-graph-capsules=reuse', '--internal-capsule-engine=arena')
        for mode in ((), ('--ninja',)):
            for snapshot in ((), ('--internal-capsule-snapshot=arena',)):
                with self.subTest(mode=mode, snapshot=snapshot):
                    (self.root / 'result').unlink(missing_ok=True)
                    self.run_tool(*mode, *options, *snapshot, 'all')
                    self.assertEqual((self.root / 'result').read_text(), 'ok')

    def test_arena_control_validation_and_recursive_transport(self):
        child = self.root / 'sub'
        child.mkdir()
        (child / 'Makefile').write_text(
            '.PHONY: all\nall:\n\t@printf "%s" "$$KATI_GRAPH_SETTINGS" > settings\n')
        self.makefile('.PHONY: all\nall:\n\t@$(MAKE) -C sub all\n')
        self.run_tool('--internal-graph-capsules=reuse', '--internal-capsule-engine=arena', 'all')
        settings = (child / 'settings').read_text()
        self.assertIn(':capsule_engine=arena', settings)
        self.assertIn(':capsule=reuse', settings)
        self.run_tool('--internal-graph-capsules=reuse', '--internal-capsule-engine=arena',
                      '--internal-capsule-engine=legacy', 'all')
        self.assertNotIn(':capsule_engine=arena', (child / 'settings').read_text())
        self.run_tool('--internal-graph-capsules=reuse', '--internal-capsule-engine=arena',
                      '--internal-disable-graph-optimization=graph_capsules', 'all')
        self.assertIn(':graph_capsules', (child / 'settings').read_text())
        for option in ('--internal-capsule-engine=bad', '--internal-capsule-validation=bad',
                       '--internal-capsule-refresh=bad', '--internal-capsule-admission=bad',
                       '--internal-capsule-snapshot=bad'):
            with self.subTest(option=option):
                self.assertNotEqual(self.run_tool(option, 'all', check=False).returncode, 0)
        for options in (('--internal-graph-capsules=shadow', '--internal-capsule-engine=arena'),
                        ('--internal-graph-capsules=reuse', '--internal-capsule-engine=legacy',
                         '--internal-capsule-refresh=delta')):
            with self.subTest(options=options):
                self.assertNotEqual(self.run_tool(*options, 'all', check=False).returncode, 0)

    def test_stat_logs_separates_text_from_json_collection_in_either_order(self):
        (self.root / "source").mkdir()
        (self.root / "source/input").write_text("input")
        source = (".SUFFIXES:\nVPATH = source\n.PHONY: all\nall: output\n"
                  "output: input\n\t@cp $< $@\n")
        cases = (
            (("--stats-json=TRACE", "--stat-logs=off"), False),
            (("--stat-logs=off", "--stats-json", "TRACE"), False),
            (("--stat-logs=off", "--stats-json=TRACE", "--kati-stats"), False),
            (("--kati-stats", "--stats-json", "TRACE", "--stat-logs=off"), False),
            (("--stat-logs=on", "--stats-json=TRACE"), True),
            (("--stats-json", "TRACE", "--stat-logs=on"), True),
            (("--stat-logs=off", "--stats-json=TRACE", "--stat-logs=on"), True),
            (("--stat-logs=on", "--stats-json=TRACE", "--stat-logs=off"), False),
            (("--stats-json=TRACE",), True),
        )
        for mode, frontend in (("direct", ()), ("build", ("--ninja",))):
            expected = None
            for index, (arguments, text) in enumerate(cases):
                with self.subTest(mode=mode, arguments=arguments):
                    # Require actual frontend work in every case; changing a
                    # diagnostic destination alone intentionally does not regen.
                    self.makefile(source + f"UNREAD_CASE := {mode}{index}\n")
                    (self.root / "output").unlink(missing_ok=True)
                    trace = self.root / f"{mode}-{index}.jsonl"
                    options = tuple(value.replace("TRACE", str(trace)) for value in arguments)
                    output = self.run_tool(*frontend, "--internal-graph-optimizations=off",
                                           *options, "all").stdout
                    self.assertEqual("*kati*:" in output, text, output)
                    self.assertEqual((self.root / "output").read_text(), "input")
                    records = [json.loads(line) for line in trace.read_text().splitlines()]
                    self.assertTrue(any("make dep time" in row["phases"] for row in records))
                    probes = sum(row["counters"].get("vpath_resolution_queries", 0)
                                 for row in records)
                    merges = sum(stat["count"] for row in records
                                 for stat in row["statistics"]
                                 if stat["name"] == "pattern variable merge")
                    self.assertGreater(probes, 0)
                    self.assertGreater(merges, 0)
                    for row in records:
                        self.assertTrue(all(value >= 0 for value in row["phases"].values()))
                        self.assertTrue(all(stat["seconds"] >= 0 for stat in row["statistics"]))
                    if expected is None:
                        expected = (probes, merges)
                    self.assertEqual((probes, merges), expected)

        for arguments, text in (((), False), (("--kati-stats",), True),
                                (("--stat-logs=on",), True), (("--stat-logs=off",), False)):
            with self.subTest(legacy=arguments):
                self.assertEqual("*kati*:" in self.run_tool(*arguments, "all").stdout, text)
        for value in ("invalid", ""):
            result = self.run_tool("--stat-logs=" + value, check=False)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Invalid statistics log mode", result.stdout)

    def test_stat_logs_is_nonpropagated_and_does_not_invalidate_graph(self):
        self.makefile(".PHONY: all\nall:\n\t@printf '%s' '$(MAKE)' > make-command\n")
        self.run_tool("--ninja", "--internal-graph-optimizations=off", "all")
        graph = self.root / ".openmktr/ninja/build.ninja"
        before = graph.stat().st_mtime_ns
        for mode in ("off", "on", "off"):
            output = self.run_tool("--ninja", "--internal-graph-optimizations=off",
                                   "--stat-logs=" + mode,
                                   "--stats-json=" + str(self.root / "trace.jsonl"), "all").stdout
            self.assertEqual("*kati*:" in output, mode == "on", output)
            self.assertEqual(graph.stat().st_mtime_ns, before)
            self.assertNotIn("--stat-logs", (self.root / "make-command").read_text())
        # Verify the direct recursive-command representation independently of
        # generated Ninja launcher handling.
        self.run_tool("--stat-logs=on", "all")
        self.assertNotIn("--stat-logs", (self.root / "make-command").read_text())

    def test_graph_import_includes_its_string_declarations(self):
        # log.h and libc++ can mask a missing declaration on the reference build.
        source = (Path(__file__).resolve().parents[1] / 'src/graph_import.cc').read_text()
        if re.search(r'\b(?:strcmp|strlen)\s*\(', source):
            self.assertTrue('#include <cstring>' in source.splitlines(),
                            'graph_import.cc must include <cstring> directly')

    def test_deferred_recursive_import_retains_exported_environment(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text(
            "all: output\noutput: input\n"
            "\t@printf '%s' '$(LABEL):$(PROBE)' > $@\n")
        (child / "input").write_text("input")
        self.makefile("export LABEL := inherited\n"
                      "export PROBE = $(shell printf marker)\n"
                      ".PHONY: all FORCE child\nall: child\nFORCE:\n"
                      "child: FORCE\n\t@$(MAKE) -C child all\n")
        result = self.run_tool("--ninja", *ALL_FEATURES, "-j4")
        self.assertEqual((child / "output").read_text(), "inherited:marker", result.stdout)
        self.assertIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())

    def test_import_revalidates_file_backed_export_and_inherited_reassignment(self):
        child = self.root / "child"
        child.mkdir()
        (self.root / "mode").write_text("one")
        (child / "input").touch()
        (child / "Makefile").write_text(
            "all: output\noutput: input\n"
            "\t@printf '%s' '$(LABEL):$(PROBE)' > $@\n")
        self.makefile("LABEL := reassigned\nexport PROBE = $(file <mode)\n"
                      ".PHONY: all child FORCE\nall: child\nFORCE:\n"
                      "child: FORCE\n\t@$(MAKE) -C child all\n")
        env = dict(os.environ, LABEL="inherited")
        command = ("--ninja", *ALL_FEATURES, "-j4")
        self.run_tool(*command, env=env)
        self.assertEqual((child / "output").read_text(), "reassigned:one")
        self.assertIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        (self.root / "mode").write_text("two")
        (child / "output").unlink()
        self.run_tool(*command, env=env)
        self.assertEqual((child / "output").read_text(), "reassigned:two")

    def test_import_export_effect_runs_only_at_the_original_boundary(self):
        child = self.root / "child"
        child.mkdir()
        (child / "input").touch()
        (child / "Makefile").write_text(
            "all: output\noutput: input\n\t@printf '%s' '$(PROBE)' > $@\n")
        self.makefile("export PROBE = $(shell printf once >> effects; printf token)\n"
                      ".PHONY: all child FORCE\nall: child\nFORCE:\n"
                      "child: FORCE\n\t@$(MAKE) -C child all\n")
        self.run_tool("--ninja", *ALL_FEATURES, "-j4")
        self.assertEqual((self.root / "effects").read_text(), "once")
        self.assertEqual((child / "output").read_text(), "token")
        self.assertNotIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())

    def test_current_prerequisite_import_proof_expires_when_output_disappears(self):
        child = self.root / "child"
        child.mkdir()
        (child / "input").touch()
        (child / "Makefile").write_text(
            "all: output\noutput: input\n\t@printf '%s' '$(PROBE)' > $@\n")
        (self.root / "mode").write_text("one")
        (self.root / "first").touch()
        self.makefile("export PROBE = $(file <mode)\n.PHONY: all child FORCE\n"
                      "all: child\nFORCE:\nfirst:\n\t@printf two > mode\n"
                      "child: first FORCE\n\t@$(MAKE) -C child all\n")
        command = ("--ninja", *ALL_FEATURES, "-j4")
        self.run_tool(*command)
        self.assertEqual((child / "output").read_text(), "one")
        self.assertIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        (self.root / "first").unlink()
        (child / "output").unlink()
        self.run_tool(*command)
        self.assertEqual((child / "output").read_text(), "two")
        self.assertNotIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_kbuild_probe_preserves_path_utility_overrides(self):
        self.kbuild_markers()
        helper = self.root / "helper-bin"
        helper.mkdir()
        mkdir = helper / "mkdir"
        system_mkdir = shutil.which("mkdir")
        self.assertIsNotNone(system_mkdir)
        mkdir.write_text("#!/bin/sh\nif [ \"$(cat utility-mode)\" = yes ]; then "
                         f"exec '{system_mkdir}' \"$@\"; else exit 1; fi\n")
        mkdir.chmod(0o755)
        compiler = self.root / "fake-cc"
        compiler.write_text("#!/bin/sh\n: > \"$2\"\n")
        compiler.chmod(0o755)
        probe = ('set -e; TMP=.tmp_$$$$/tmp; trap "rm -rf .tmp_$$$$" EXIT; '
                 'mkdir -p .tmp_$$$$; if ( ./fake-cc -o "$$TMP") >/dev/null 2>&1; '
                 'then echo "supported"; else echo "unsupported"; fi')
        (self.root / "child.mk").write_text(
            "VALUE := $(shell " + probe + ")\n.PHONY: all\nall: init/result\n"
            "init/result:\n\t@printf '%s' '$(VALUE)' > $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -f child.mk all\n")
        env = dict(os.environ, PATH=str(helper) + ":" + os.environ["PATH"])
        command = ("--ninja", *ALL_FEATURES,
                   "--use-ninja-phony-output", "--kati-stats", "all")
        for mode, expected in (("yes", "supported"), ("no", "")):
            (self.root / "utility-mode").write_text(mode)
            (self.root / "init/result").unlink(missing_ok=True)
            result = self.run_tool(*command, env=env)
            self.assertEqual((self.root / "init/result").read_text(), expected, result.stdout)
        self.assertFalse(list(self.root.glob(".tmp_*")))

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_kbuild_compiler_probe_validation_preserves_results_and_cleanup(self):
        self.kbuild_markers()
        compiler = self.root / "fake-cc"
        compiler.write_text("#!/bin/sh\nif [ \"$(cat probe-mode)\" = yes ]; then "
                            ": > \"$2\"; exit 0; else exit 1; fi\n")
        compiler.chmod(0o755)
        for number, extra in enumerate(("", " && :")):
            with self.subTest(extra=extra):
                child = f"probe-{number}.mk"
                probe = ('set -e; TMP=.tmp_$$$$/tmp; trap "rm -rf .tmp_$$$$" EXIT; '
                         'mkdir -p .tmp_$$$$; if ( ./fake-cc -o "$$TMP"' + extra +
                         ') >/dev/null 2>&1; then echo "supported"; else echo "unsupported"; fi')
                (self.root / child).write_text(
                    "VALUE := $(shell " + probe + ")\n.PHONY: all\nall: init/result\n"
                    "init/result:\n\t@printf '%s' '$(VALUE)' > $@\n")
                self.makefile(f".PHONY: all\nall:\n\t@$(MAKE) -f {child} all\n")
                command = ("--ninja", *ALL_FEATURES,
                           "--use-ninja-phony-output", "all")
                for mode, expected in (("yes", "supported"), ("no", "unsupported")):
                    (self.root / "probe-mode").write_text(mode)
                    (self.root / "init/result").unlink(missing_ok=True)
                    self.run_tool(*command)
                    self.assertEqual((self.root / "init/result").read_text(), expected)
                    self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
                    self.assertFalse(list(self.root.glob(".tmp_*")))

    def test_nested_raw_ninja_uses_independent_recipe_admission(self):
        for raw_outer in (False, True):
            for deferred in (False, True):
                for jobs in (1, 4):
                    with self.subTest(raw_outer=raw_outer, deferred=deferred, jobs=jobs):
                        work = self.root / f"nested-{raw_outer}-{deferred}-{jobs}"
                        (work / "grand").mkdir(parents=True)
                        (work / "grand/Makefile").write_text(
                            ".PHONY: all\nall:\n\t@printf done >> result\n")
                        recursive = ("for directory in grand; do "
                                     "$(MAKE) -C $$directory all; done")
                        prefix = "MODE := RUN\nRUN = "
                        (work / "child.mk").write_text(
                            (prefix + recursive + "\n" if deferred else "") +
                            ".PHONY: all\nall:\n\t@" +
                            ("$($(MODE))" if deferred else recursive) + "\n")
                        recursive = ("$(MAKE) --emit-ninja=. --internal-enable-graph-optimization=recursive "
                                     "-f child.mk all && ninja all")
                        (work / "Makefile").write_text(
                            (prefix + recursive + "\n" if deferred else "") +
                            ".PHONY: all\nall:\n\t@" +
                            ("$($(MODE))" if deferred else recursive) + "\n")
                        for count in (1, 2):
                            command = [str(BINARY), "--ninja", *ALL_FEATURES,
                                       f"-j{jobs}", "all"]
                            if raw_outer:
                                generated = subprocess.run(
                                    [str(BINARY), "--emit-ninja=.", *ALL_FEATURES,
                                     f"-j{jobs}", "all"], cwd=work, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
                                self.assertEqual(generated.returncode, 0, generated.stdout)
                                command = ["ninja", f"-j{jobs}", "all"]
                            process = subprocess.Popen(command, cwd=work, text=True,
                                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                                       start_new_session=True)
                            try:
                                output = process.communicate(timeout=10)[0]
                            except subprocess.TimeoutExpired:
                                os.killpg(process.pid, signal.SIGKILL)
                                output = process.communicate()[0]
                                self.fail("Nested raw Ninja deadlocked:\n" + output)
                            self.assertEqual(process.returncode, 0, output)
                            self.assertEqual((work / "grand/result").read_text(), "done" * count)

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_dynamic_import_waits_after_probe_stdout_closes(self):
        self.kbuild_markers()
        for number, delay in enumerate((0, .1)):
            with self.subTest(delay=delay):
                (self.root / "early-eof.probe").write_text(
                    f"import os, time\nos.close(1)\ntime.sleep({delay})\n")
                child = f"early-{number}.mk"
                (self.root / child).write_text(
                    "VALUE := $(shell python3 early-eof.probe)\n.PHONY: all\nall: init/result\n"
                    "init/result:\n\t@printf done > $@\n")
                self.makefile(f".PHONY: all\nall:\n\t@$(MAKE) -f {child} all\n")
                (self.root / "init/result").unlink(missing_ok=True)
                previous = set((self.root / ".openmktr/ninja/.imports").rglob("build.ninja"))
                result = self.run_tool("--ninja", *ALL_FEATURES,
                                       "--use-ninja-phony-output", "--kati-stats", "all")
                self.assertEqual((self.root / "init/result").read_text(), "done")
                self.assertTrue(any(path not in previous and "init/result" in path.read_text()
                                    for path in (self.root / ".openmktr/ninja/.imports").rglob("build.ninja")),
                                result.stdout)

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_import_observer_reads_page_boundary_paths_with_bulk_fallback(self):
        self.kbuild_markers()
        (self.root / "probe-input").write_text("boundary")
        (self.root / "probe.py").write_text(
            "import ctypes, os\n"
            "libc = ctypes.CDLL(None, use_errno=True)\n"
            "libc.mmap.restype = ctypes.c_void_p\n"
            "libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]\n"
            "page = os.sysconf('SC_PAGE_SIZE')\n"
            "memory = libc.mmap(None, page * 2, 3, 0x22, -1, 0)\n"
            "assert memory not in (None, ctypes.c_void_p(-1).value)\n"
            "assert libc.munmap(memory + page, page) == 0\n"
            "path = b'probe-input\\0'\n"
            "address = memory + page - len(path)\n"
            "ctypes.memmove(address, path, len(path))\n"
            "fd = libc.syscall(257, -100, ctypes.c_void_p(address), 0, 0)\n"
            "assert fd >= 0, ctypes.get_errno()\n"
            "print(os.read(fd, 100).decode())\n"
            "os.close(fd)\n"
            "assert libc.munmap(memory, page) == 0\n")
        wrapper = self.root / "deny-bulk.py"
        wrapper.write_text(
            "import ctypes, os, sys\n"
            "class Instruction(ctypes.Structure):\n"
            " _fields_ = [('code',ctypes.c_ushort),('yes',ctypes.c_ubyte),"
            "('no',ctypes.c_ubyte),('value',ctypes.c_uint)]\n"
            "class Program(ctypes.Structure):\n"
            " _fields_ = [('count',ctypes.c_ushort),('data',ctypes.POINTER(Instruction))]\n"
            "code = (Instruction * 4)(Instruction(0x20,0,0,0),"
            "Instruction(0x15,0,1,310),Instruction(0x06,0,0,0x50001),"
            "Instruction(0x06,0,0,0x7fff0000))\n"
            "program = Program(4, code)\n"
            "libc = ctypes.CDLL(None, use_errno=True)\n"
            "assert libc.prctl(38,1,0,0,0) == 0\n"
            "assert libc.prctl(22,2,ctypes.byref(program),0,0) == 0\n"
            "os.execv(sys.argv[1],sys.argv[1:])\n")
        for deny_bulk in (False, True):
            with self.subTest(deny_bulk=deny_bulk):
                child = f"child-{int(deny_bulk)}.mk"
                (self.root / child).write_text(
                    "VALUE := $(shell python3 probe.py)\n.PHONY: all\nall: init/result\n"
                    "init/result:\n\t@printf '%s' '$(VALUE)' > $@\n")
                self.makefile(f".PHONY: all\nall:\n\t@$(MAKE) -f {child} all\n")
                (self.root / "init/result").unlink(missing_ok=True)
                command = ["--ninja", *ALL_FEATURES,
                           "--use-ninja-phony-output", "all"]
                previous = set((self.root / ".openmktr/ninja/.imports").rglob("build.ninja"))
                if deny_bulk:
                    result = subprocess.run([sys.executable, str(wrapper), str(BINARY), *command],
                                            cwd=self.root, text=True, stdout=subprocess.PIPE,
                                            stderr=subprocess.STDOUT, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout)
                else:
                    result = self.run_tool(*command)
                self.assertEqual((self.root / "init/result").read_text(), "boundary")
                self.assertTrue(any(path not in previous and "init/result" in path.read_text()
                                    for path in (self.root / ".openmktr/ninja/.imports").rglob("build.ninja")),
                                result.stdout)

    def test_recursive_import_preserves_shell_line_continuations(self):
        for spelling, filename in (("child\\\n.mk", "child.mk"),
                                   ('"child\\\n.mk"', "child.mk"),
                                   ('"child\\\n .mk"', "child .mk"),
                                   ("child.mk \\\n  ", "child.mk")):
            with self.subTest(spelling=spelling):
                (self.root / "child").write_text(
                    ".PHONY: all .mk\nall .mk:\n\t@printf wrong > result\n")
                (self.root / filename).write_text(
                    ".PHONY: all\nall: result\nresult:\n\t@printf correct > $@\n")
                self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -f " + spelling + " all\n")
                result = self.root / "result"
                result.unlink(missing_ok=True)
                self.run_tool("all")
                self.assertEqual(result.read_text(), "correct")
                result.unlink()
                self.run_tool("--ninja", *ALL_FEATURES, "all")
                self.assertEqual(result.read_text(), "correct")
                self.assertTrue(any("printf correct" in path.read_text()
                                    for path in (self.root / ".openmktr/ninja/.imports").rglob("build.ninja")))

    def test_include_dot_alias_reuses_content_and_preserves_producer_freshness(self):
        (self.root / "config.mk").write_text("VALUE := first\n")
        (self.root / "ready-seed").write_text("# ready\n")
        self.makefile("include ./config.mk ready.mk\nready.mk: ready-seed\n"
                      "\t@cp $< $@\n.PHONY: all\nall:\n"
                      "\t@printf '%s' '$(VALUE)' > result\n")
        command = ("--ninja", *ALL_FEATURES, "--kati-stats", "all")
        self.run_tool(*command)
        self.run_tool(*command)
        config = self.root / "config.mk"
        config.write_text(config.read_text())
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        self.assertEqual((self.root / "result").read_text(), "first")
        config.unlink()
        (self.root / "seed").write_text("VALUE := generated\n")
        self.makefile("include ./config.mk\nconfig.mk: seed\n"
                      "\t@cp $< $@; printf x >> remakes\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(VALUE)' > result\n")
        self.run_tool(*command)
        self.run_tool(*command)
        time.sleep(.02)
        (self.root / "seed").touch()
        self.run_tool(*command)
        self.assertEqual((self.root / "remakes").read_text(), "xx")
        self.assertEqual((self.root / "result").read_text(), "generated")

    def test_shared_include_input_keeps_producer_freshness(self):
        (self.root / "shared.mk").write_text("# shared\n")
        (self.root / "plain.mk").write_text("# plain\n")
        self.makefile("include config.mk plain.mk\nplain.mk: shared.mk\n"
                      "config.mk: shared.mk\n\t@cp $< $@; printf x >> remakes\n"
                      ".PHONY: all\nall:\n\t@:\n")
        command = ("--ninja", *ALL_FEATURES, "all")
        self.run_tool(*command)
        self.run_tool(*command)
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        time.sleep(.02)
        (self.root / "shared.mk").touch()
        self.run_tool(*command)
        self.assertEqual((self.root / "remakes").read_text(), "xx")

    def test_include_producer_freshness_tracks_timestamp_only_makefile_edits(self):
        for grouped in (False, True):
            with self.subTest(grouped=grouped):
                for path in ("config.mk", "peer", "remakes"):
                    (self.root / path).unlink(missing_ok=True)
                self.makefile("include config.mk\n" +
                              ("config.mk: .KATI_IMPLICIT_OUTPUTS := peer\n" if grouped else "") +
                              "config.mk: Makefile\n"
                              "\t@printf 'VALUE := first\\n' > config.mk; touch peer; printf x >> remakes\n"
                              ".PHONY: all\nall:\n\t@:\n")
                command = ("--ninja", *ALL_FEATURES, "all")
                for _ in range(3):
                    self.run_tool(*command)
                self.assertEqual((self.root / "remakes").read_text(), "x")
                time.sleep(.02)
                (self.root / "Makefile").touch()
                self.run_tool(*command)
                self.assertEqual((self.root / "remakes").read_text(), "xx")

    def test_phony_recursive_owner_preserves_downstream_invalidation(self):
        (self.root / "input").write_text("input")
        for absolute, phony_outputs in ((False, False), (True, False), (False, True), (True, True)):
            with self.subTest(absolute=absolute, phony_outputs=phony_outputs):
                target = str(self.root / "result") if absolute else "result"
                for output in ("result", "downstream"):
                    (self.root / output).unlink(missing_ok=True)
                (self.root / "child.mk").write_text(f"{target}: input\n\t@cp $< $@\n")
                self.makefile(f".PHONY: all FORCE {target}\nall: downstream\nFORCE:\n"
                              f"{target}: FORCE\n\t@$(MAKE) -f child.mk {target}\n"
                              f"downstream: {target}\n\t@printf x >> $@\n")
                command = ["--ninja", "-j4", *ALL_FEATURES, "all"]
                if phony_outputs:
                    command.append("--use-ninja-phony-output")
                for count in (1, 2):
                    self.run_tool(*command)
                    self.assertEqual((self.root / "downstream").read_text(), "x" * count)

    @unittest.skipUnless(sys.platform.startswith("linux"), "uses Linux process descriptors")
    def test_waiting_deferred_admission_does_not_consume_shared_tokens(self):
        import array
        import fcntl
        import termios
        (self.root / "seed").touch()
        self.makefile("MODE := RUN\nRUN := :\n.PHONY: all a b c d\n"
                      "all: a b c d\na b c d: seed\n\t@$($(MODE))\n")
        self.run_tool("--emit-ninja=.", *ALL_FEATURES, "all")
        state = self.root / ".kati-recursion-lock"
        fifo = self.root / "tokens"
        os.mkfifo(fifo)
        descriptor = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, descriptor)
        os.write(descriptor, b"xxxx")
        env = dict(os.environ, KATI_JOBSERVER_FIFO=str(fifo), KATI_JOBSERVER_RESERVED="0",
                   KATI_NINJA_RECURSION_STATE=str(state), KATI_JOBS="4")
        env.pop("KATI_RECIPE_ADMISSION_FD", None)
        with state.open("w") as lock:
            # Cover both the old process lock and the transferred file-description
            # lease, so this test independently reproduces token consumption.
            fcntl.lockf(lock, fcntl.LOCK_EX)
            fcntl.flock(lock, fcntl.LOCK_EX)
            process = subprocess.Popen(["ninja", "-j4"], cwd=self.root, env=env,
                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                       start_new_session=True)
            try:
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    helpers = 0
                    for path in Path("/proc").glob("[0-9]*/cmdline"):
                        try:
                            command = path.read_bytes().split(b"\0")
                        except OSError:
                            continue
                        if (len(command) > 2 and command[0] == os.fsencode(BINARY)
                                and command[1].startswith(b"--internal-run-")
                                and os.fsencode(self.root) in b" ".join(command)):
                            helpers += 1
                    if helpers == 4:
                        break
                    time.sleep(.01)
                self.assertEqual(helpers, 4)
                time.sleep(.1)
                available = array.array("i", [0])
                fcntl.ioctl(descriptor, termios.FIONREAD, available, True)
                self.assertEqual(available[0], 4)
            finally:
                fcntl.lockf(lock, fcntl.LOCK_UN)
                fcntl.flock(lock, fcntl.LOCK_UN)
                try:
                    output = process.communicate(timeout=10)[0]
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    output = process.communicate()[0]
            self.assertEqual(process.returncode, 0, output.decode())
        available = array.array("i", [0])
        fcntl.ioctl(descriptor, termios.FIONREAD, available, True)
        self.assertEqual(available[0], 4)

    def test_absolute_recursive_output_keeps_all_child_goals(self):
        result = self.root / "result"
        (self.root / "child.mk").write_text(
            f".PHONY: all action\nall: {result} action\n"
            f"{result}: input\n\t@cp $< $@\n"
            "action:\n\t@printf x >> actions\n")
        (self.root / "input").write_text("first")
        self.makefile(f".PHONY: all FORCE\nall: {result}\nFORCE:\n"
                      f"{result}: FORCE\n\t@$(MAKE) -f child.mk all\n")
        command = ("--ninja", "-j4", *ALL_FEATURES,
                   "--use-ninja-phony-output", "all")
        for count in (1, 2):
            self.run_tool(*command)
            self.assertEqual((self.root / "actions").read_text(), "x" * count)
            self.assertEqual(result.read_text(), "first")

    def test_forwarded_phony_output_keeps_invalidation_and_recursive_goals(self):
        (self.root / "input").write_text("first")
        self.makefile(".PHONY: all result recursive FORCE\nall: downstream\nFORCE:\n"
                      "recursive: FORCE\n\t@$(MAKE) -f child.mk all\n"
                      "result: recursive\n\t@:\n"
                      "downstream: result\n\t@printf x >> $@\n")
        for phony_outputs, extra_goal in ((False, False), (True, False), (False, True), (True, True)):
            with self.subTest(phony_outputs=phony_outputs, extra_goal=extra_goal):
                (self.root / "child.mk").write_text(
                    ".PHONY: all action\nall: result" + (" action" if extra_goal else "") + "\n"
                    "result: input\n\t@cp $< $@\n"
                    "action:\n\t@printf x >> actions\n")
                for output in ("result", "downstream", "actions"):
                    (self.root / output).unlink(missing_ok=True)
                command = ["--ninja", "-j4", *ALL_FEATURES, "all"]
                if phony_outputs:
                    command.append("--use-ninja-phony-output")
                for count in (1, 2):
                    self.run_tool(*command)
                    self.assertEqual((self.root / "downstream").read_text(), "x" * count)
                    if extra_goal:
                        self.assertEqual((self.root / "actions").read_text(), "x" * count)

    def test_opaque_compiler_commands_run_parallel_but_recursion_stays_serial(self):
        self.root = self.root / "space's $directory"
        self.root.mkdir()
        (self.root / "worker.py").write_text(
            "import fcntl,json,time\n"
            "def update(delta):\n"
            " with open('counter','a+') as stream:\n"
            "  fcntl.flock(stream,fcntl.LOCK_EX);stream.seek(0);data=stream.read()\n"
            "  state=json.loads(data) if data else dict(active=0,peak=0)\n"
            "  state['active']+=delta;state['peak']=max(state['peak'],state['active'])\n"
            "  stream.seek(0);stream.truncate();json.dump(state,stream)\n"
            "update(1);time.sleep(.06);update(-1)\n")
        (self.root / "seed").touch()
        (self.root / "compiler-mode").write_text("RUN")
        goals = " ".join(f"task{i}" for i in range(12))
        options = ("--ninja", "-j4", *ALL_FEATURES, "all")
        self.makefile(f"MODE = $(file <compiler-mode)\nRUN := python worker.py\n.PHONY: all {goals}\n"
                      f"all: {goals}\n{goals}: seed\n\t@$($(MODE))\n")
        self.run_tool(*options)
        self.assertIn("--internal-run-admitted-recipe",
                      (self.root / ".openmktr/ninja/build.ninja").read_text())
        state = json.loads((self.root / "counter").read_text())
        self.assertEqual(state["active"], 0)
        self.assertGreaterEqual(state["peak"], 3)
        self.assertLessEqual(state["peak"], 4)
        (self.root / "counter").unlink()
        self.run_tool("--emit-ninja=.", *ALL_FEATURES, "all")
        subprocess.run(["ninja", "-f", "build.ninja", "-j4"], cwd=self.root,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       check=True, timeout=30)
        state = json.loads((self.root / "counter").read_text())
        self.assertGreaterEqual(state["peak"], 3)
        self.assertLessEqual(state["peak"], 4)
        (self.root / "counter").unlink()
        (self.root / "child.mk").write_text(".PHONY: all\nall:\n\t@python worker.py\n")
        self.makefile(f"MODE := RUN\nRUN := {BINARY} -f child.mk all\n"
                      f".PHONY: all known {goals}\nall: {goals} known\n"
                      f"{goals}: seed\n\t@$($(MODE))\n"
                      f"known: seed\n\t@{BINARY} -k -f child.mk all\n")
        self.run_tool(*options)
        state = json.loads((self.root / "counter").read_text())
        self.assertEqual(state, dict(active=0, peak=1))
        # Native nested Ninja launchers own separate admission files; their
        # deferred recipes must not wait on the outer recursive recipe's lock.
        (self.root / "nested").mkdir()
        shutil.copyfile(self.root / "child.mk", self.root / "nested/Makefile")
        shutil.copyfile(self.root / "worker.py", self.root / "nested/worker.py")
        self.makefile(f"MODE := RUN\nRUN := {BINARY} --ninja -C nested all\n"
                      "all: seed\n\t@$($(MODE))\n")
        self.run_tool(*options)

    def kbuild_markers(self):
        (self.root / "scripts").mkdir()
        (self.root / "scripts/Kbuild.include").touch()
        (self.root / "init").mkdir()
        (self.root / "init/main.c").write_text("source\n")
        (self.root / "init/.main.o.cmd").write_text(
            "source_init/main.o := init/main.c\n"
            "deps_init/main.o := init/main.c\n")

    def test_shell_indirect_recursion_retains_deferred_admission(self):
        (self.root / "seed").touch()
        (self.root / "mode").write_text("RUN")
        (self.root / "worker.py").write_text(
            "import fcntl,json,time\n"
            "def update(delta):\n"
            " with open('counter','a+') as stream:\n"
            "  fcntl.flock(stream,fcntl.LOCK_EX);stream.seek(0);data=stream.read()\n"
            "  state=json.loads(data) if data else dict(active=0,peak=0)\n"
            "  state['active']+=delta;state['peak']=max(state['peak'],state['active'])\n"
            "  stream.seek(0);stream.truncate();json.dump(state,stream)\n"
            "update(1);time.sleep(.06);update(-1)\n")
        (self.root / "child.mk").write_text(".PHONY: all\nall:\n\t@python worker.py\n")
        goals = " ".join(f"task{i}" for i in range(8))
        for expression in ('$$CHILD', '"$${CHILD}"',
                           '$$(printf "%s" "$$CHILD")', '`printf "%s" "$$CHILD"`'):
            for native in (True, False):
                with self.subTest(expression=expression, native=native):
                    (self.root / "counter").unlink(missing_ok=True)
                    self.makefile(f"export CHILD := {BINARY}\nMODE = $(file <mode)\n"
                                  f"RUN = {expression} -f child.mk all\n"
                                  f".PHONY: all known {goals}\nall: {goals} known\n"
                                  f"{goals}: seed\n\t@$($(MODE))\n"
                                  f"known: seed\n\t@{BINARY} -k -f child.mk all\n")
                    self.run_tool("--ninja" if native else "--emit-ninja=.", "-j4",
                                  *ALL_FEATURES, "all")
                    graph = self.root / (".openmktr/ninja/build.ninja" if native else "build.ninja")
                    self.assertIn("--internal-run-admitted-recipe", graph.read_text())
                    if not native:
                        subprocess.run(["ninja", "-f", "build.ninja", "-j4"], cwd=self.root,
                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                       check=True, timeout=30)
                    self.assertEqual(json.loads((self.root / "counter").read_text()),
                                     dict(active=0, peak=1))

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_recursive_import_binds_current_automatic_target(self):
        self.kbuild_markers()
        (self.root / "first").touch()
        (self.root / "child.mk").write_text(
            "MODE := $(shell printf ready)\n"
            ".PHONY: all\nall: $(obj)/result\n"
            "$(obj)/result: init/main.c\n\t@printf '%s' '$(obj):$(MODE):$(LABEL)' > $@\n")
        self.makefile("export PROBE = $(shell :)\nexport LABEL := inherited\n"
                      ".PHONY: all FORCE\nall: init\nFORCE:\n"
                      "first:\n\t@:\ninit: first FORCE\n"
                      "\t@$(MAKE) -f child.mk obj=$@ all\n")
        outputs = []
        for _ in range(2):
            outputs.append(self.run_tool("--ninja", "-j4", *ALL_FEATURES,
                          "--use-ninja-phony-output", "--kati-stats", "all").stdout)
        self.assertEqual((self.root / "init/result").read_text(), "init:ready:inherited")
        self.assertFalse((self.root / "first/result").exists())
        self.assertTrue(any("init/result" in path.read_text()
                            for path in (self.root / ".openmktr/ninja/.imports").rglob("build.ninja")),
                        "\n".join(outputs))

    def test_kbuild_dynamic_validation_and_noop_output_proxy(self):
        self.kbuild_markers()
        (self.root / "mode").write_text("one")
        (self.root / "child.mk").write_text(
            "MODE := $(shell cat mode)\nINPUTS := $(wildcard *.src)\n"
            "all: init/main.o\ninit/main.o: init/main.c $(INPUTS)\n"
            "\t@printf '%s' '$(MODE):$(INPUTS)' > $@\n")
        self.makefile(".PHONY: all recursive FORCE\nall: init/main.o\nFORCE:\n"
                      "recursive: FORCE\n\t@$(MAKE) -f child.mk all\n"
                      "init/main.o: recursive\n\t@:\n")
        command = ("--ninja", "-j4", "--kati-stats", *ALL_FEATURES,
                   "--use-ninja-phony-output", "all")
        self.run_tool(*command)
        self.run_tool(*command)
        self.assertEqual((self.root / "init/main.o").read_text(), "one:")
        # Clean builds add fixdep records after frontend generation. Refresh
        # the immutable index on the next invocation, even with no source edit.
        (self.root / "outside-input.inc").touch()
        (self.root / "init/new.o").touch()
        (self.root / "init/.new.o.cmd").write_text(
            "source_init/new.o := init/main.c\n"
            "deps_init/new.o := outside-input.inc\n")
        promoted = self.run_tool(*command)
        self.assertIn("2 owners", promoted.stdout)
        (self.root / "mode").write_text("two")
        (self.root / "new.src").touch()
        self.run_tool(*command)
        self.assertEqual((self.root / "init/main.o").read_text(), "two:new.src")
        (self.root / "init/main.o").unlink()
        self.run_tool(*command)
        self.assertEqual((self.root / "init/main.o").read_text(), "two:new.src")

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_dynamic_import_accepts_shared_read_only_mapping(self):
        self.kbuild_markers()
        (self.root / "mapped-input").write_text("mapped")
        (self.root / "probe.py").write_text(
            "import mmap\n"
            "with open('mapped-input','rb') as source:\n"
            " with mmap.mmap(source.fileno(),0,flags=mmap.MAP_SHARED,prot=mmap.PROT_READ) as view:\n"
            "  print(view[:].decode())\n")
        (self.root / "child.mk").write_text(
            "VALUE := $(shell python3 probe.py)\n"
            ".PHONY: all\nall: init/result\n"
            "init/result: mapped-input\n\t@printf '%s' '$(VALUE)' > $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -f child.mk all\n")
        result = self.run_tool("--ninja", *ALL_FEATURES,
                               "--use-ninja-phony-output", "--kati-stats", "all")
        self.assertEqual((self.root / "init/result").read_text(), "mapped")
        self.assertTrue(any("init/result" in path.read_text()
                            for path in (self.root / ".openmktr/ninja/.imports").rglob("build.ninja")),
                        result.stdout)

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_dynamic_import_reuses_frontend_after_identical_fixdep_rewrite(self):
        self.kbuild_markers()
        (self.root / "child.mk").write_text(
            "MODE := $(shell printf ready)\n"
            ".PHONY: all\nall: init/result\n"
            "init/result: init/main.c\n\t@printf '%s' '$(MODE)' > $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -f child.mk all\n")
        command = ("--ninja", *ALL_FEATURES,
                   "--use-ninja-phony-output", "--kati-stats", "all")
        first = self.run_tool(*command)
        self.assertIn("imported child graph", first.stdout)
        graphs = list((self.root / ".openmktr/ninja/.imports").rglob("build.ninja"))
        self.assertTrue(graphs)
        stamps = {p: p.stat().st_mtime_ns for p in graphs}
        record = self.root / "init/.main.o.cmd"
        record.write_text(record.read_text())
        with (self.root / "Makefile").open("a") as output:
            output.write("# force parent evaluation\n")
        result = self.run_tool(*command)
        self.assertIn("imported child graph", result.stdout)
        self.assertNotIn("import discovery:", result.stdout)
        for path, stamp in stamps.items():
            self.assertEqual(path.stat().st_mtime_ns, stamp)
        (self.root / "extra.h").touch()
        with record.open("a") as output:
            output.write("deps_init/main.o := init/main.c extra.h\n")
        self.assertIn("import discovery:", self.run_tool(*command).stdout)

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_dynamic_import_transfer_does_not_consume_caller_input(self):
        self.kbuild_markers()
        (self.root / "child.mk").write_text(
            "VALUE := $(shell python3 transfer.py)\n"
            ".PHONY: all FORCE\nall: result\nFORCE:\n"
            "result: FORCE\n\t@printf '%s' '$(VALUE)' > $@\n")
        # The parent owns the same output. Import preflight must reject it
        # without letting speculative discovery consume the real child's byte.
        self.makefile(".PHONY: all recursive\nall: recursive result\n"
                      "recursive:\n\t@$(MAKE) -f child.mk all\n"
                      "result: seed\n\t@printf parent > $@\n")
        (self.root / "seed").touch()
        os.utime(self.root / "seed", (1, 1))
        (self.root / "result").write_text("original")
        probes = ("os.splice(0,1,1)", "os.read(os.dup(0),1)",
                  "os.read(os.dup2(0,17),1)",
                  "os.read(ctypes.CDLL(None).syscall(292,0,17,0),1)",
                  "os.read(fcntl.fcntl(0,fcntl.F_DUPFD,17),1)",
                  "os.read(fcntl.fcntl(0,fcntl.F_DUPFD_CLOEXEC,17),1)")
        for probe in probes:
            with self.subTest(probe=probe):
                (self.root / "transfer.py").write_text(
                    "import ctypes, fcntl, os\n" + probe + "\n")
                reader, writer = os.pipe()
                os.write(writer, b"ab")
                os.close(writer)
                with os.fdopen(reader, "rb") as source:
                    result = self.run_tool("--emit-ninja=.", *ALL_FEATURES,
                                           "--use-ninja-phony-output", "--kati-stats", "all", stdin=source)
                    self.assertEqual(source.read(), b"ab", result.stdout)
        self.assertEqual((self.root / "result").read_text(), "original")

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_dynamic_import_seek_does_not_advance_caller_input(self):
        self.kbuild_markers()
        (self.root / "seek.py").write_text("import os\nos.lseek(0,1,0)\n")
        (self.root / "child.mk").write_text(
            "VALUE := $(shell python3 seek.py)\n"
            ".PHONY: all\nall: init/result\n"
            "init/result:\n\t@printf done > $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -f child.mk all\n")
        (self.root / "caller-input").write_bytes(b"ab")
        with (self.root / "caller-input").open("rb") as source:
            result = self.run_tool("--emit-ninja=.", *ALL_FEATURES,
                                   "--use-ninja-phony-output", "--kati-stats", "all", stdin=source)
            self.assertEqual(source.tell(), 0, result.stdout)
            self.assertEqual(source.read(), b"ab")

    def test_dynamic_import_waits_for_parent_producers_and_rejects_effects(self):
        self.kbuild_markers()
        (self.root / "child.mk").write_text(
            "MODE := $(shell if test -f ready; then printf x >> effects; fi)\n"
            ".PHONY: all\nall:\n\t@cp ready init/result\n")
        self.makefile(".PHONY: all recursive\nall: recursive\n"
                      "recursive: ready\n\t@$(MAKE) -f child.mk all\n"
                      "ready: seed\n\t@cp $< $@\n")
        (self.root / "seed").write_text("ready")
        command = ("--ninja", *ALL_FEATURES,
                   "--use-ninja-phony-output", "all")
        self.run_tool(*command)
        self.assertEqual((self.root / "effects").read_text(), "x")
        self.assertEqual((self.root / "init/result").read_text(), "ready")
        # Remove the producing boundary: speculative evaluation must still
        # reject writes before they happen, then execute the ordinary child once.
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -f child.mk all\n")
        self.run_tool(*command)
        self.assertEqual((self.root / "effects").read_text(), "xx")

    def test_deferred_recipe_diagnostics_do_not_invalidate_frontend(self):
        (self.root / "input").touch()
        self.makefile("all: output\noutput: input\n"
                      "\t@$(info recipe-info)$(warning recipe-warning)cp $< $@\n")
        command = ("--ninja", *ALL_FEATURES, "--kati-stats", "all")
        first = self.run_tool(*command)
        self.assertEqual(first.stdout.count("recipe-info"), 1, first.stdout)
        self.assertEqual(first.stdout.count("recipe-warning"), 1, first.stdout)
        second = self.run_tool(*command)
        self.assertIn("No need to regenerate", second.stdout)
        self.assertNotIn("recipe-info", second.stdout)
        time.sleep(0.02)
        (self.root / "input").touch()
        third = self.run_tool(*command)
        self.assertEqual(third.stdout.count("recipe-info"), 1, third.stdout)

    def test_grouped_include_certificate_tracks_every_peer(self):
        (self.root / "seed").write_text("VALUE := first\n")
        self.makefile("include config.mk\n"
                      "config.mk: .KATI_IMPLICIT_OUTPUTS := peer\nconfig.mk: seed\n"
                      "\t@cp $< config.mk; cp $< peer; printf x >> remakes\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(VALUE)' > result\n")
        command = ("--ninja", *ALL_FEATURES, "--kati-stats", "all")
        self.run_tool(*command)
        self.run_tool(*command)
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        self.assertEqual((self.root / "remakes").read_text(), "x")
        (self.root / "peer").unlink()
        invalidated = self.run_tool(*command)
        self.assertNotIn("No need to regenerate", invalidated.stdout)
        # Only config.mk is requested here. Ordinary Make evaluation may
        # leave an unrequested peer absent; the certificate must still expire.
        self.assertEqual((self.root / "remakes").read_text(), "x")
        time.sleep(0.02)
        (self.root / "seed").write_text("VALUE := second\n")
        self.run_tool(*command)
        self.assertEqual((self.root / "result").read_text(), "second")

    def test_caller_recursion_flags_survive_makefile_mutation(self):
        self.makefile("MAKEFLAGS += --no-print-directory\n"
                      "MAKEOVERRIDES += local=1\nMFLAGS += local-flag\n"
                      ".PHONY: all\nall:\n"
                      "\t@printf '%s' '$(MAKEOVERRIDES)|$(MFLAGS)|$(obj)' > result\n")
        command = ("--ninja", *ALL_FEATURES, "--kati-stats", "obj=init", "all")
        env = dict(os.environ)
        for key in ("MAKEFLAGS", "MFLAGS", "MAKEOVERRIDES"):
            env.pop(key, None)
        self.run_tool(*command, env=env)
        self.assertIn("No need to regenerate", self.run_tool(*command, env=env).stdout)
        env["MAKEOVERRIDES"] = "external=changed"
        changed = self.run_tool(*command, env=env)
        self.assertNotIn("No need to regenerate", changed.stdout)
        self.assertIn("No need to regenerate", self.run_tool(*command, env=env).stdout)

    @unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64",
                         "requires the native Kbuild import observer")
    def test_kbuild_frontiers_rebuild_owners_and_generated_prerequisites(self):
        source = self.root / "source"
        build = self.root / "build"
        (source / "scripts").mkdir(parents=True)
        (source / "scripts/Kbuild.include").touch()
        build.mkdir()
        (build / "source").symlink_to(source, target_is_directory=True)
        for scope in ("init", "other"):
            (source / scope).mkdir()
            (source / scope / "main.c").write_text(scope + " source\n")
            (source / scope / "local.h").write_text(scope + " header\n")
            (build / scope).mkdir()
            (build / scope / ".main.o.cmd").write_text(
                f"source_{scope}/main.o := {source}/{scope}/main.c\n"
                f"deps_{scope}/main.o := \\\n  {source}/{scope}/main.c \\\n  {source}/{scope}/local.h \\\n  generated.h \\\n  $(wildcard include/config/UNSET)\n")
        (build / "seed").write_text("generated one\n")
        (build / "generated.h").write_text("generated one\n")
        (source / "child.mk").write_text(
            ".PHONY: all\nall: $(obj)/built-in.a\n"
            "$(obj)/built-in.a: $(obj)/main.o\n\t@cp $< $@\n"
            f"$(obj)/main.o: {source}/$(obj)/main.c {source}/$(obj)/local.h generated.h\n"
            "\t@cat $^ > $@\n")
        (source / "Makefile").write_text(
            ".PHONY: all FORCE\nFORCE:\nall: init/built-in.a other/built-in.a\n"
            "init/built-in.a: FORCE generated.h\n"
            f"\t@$(MAKE) -f {source}/child.mk obj=init all\n"
            "other/built-in.a: FORCE generated.h\n"
            f"\t@$(MAKE) -f {source}/child.mk obj=other all\n")
        self.root = build
        command = ("--ninja", "-j4", "-f", str(source / "Makefile"),
                   *ALL_FEATURES, "--use-ninja-phony-output",
                   "--kati-stats", "all")
        self.run_tool(*command)
        self.run_tool(*command)
        sibling = build / "other/main.o"
        sibling_stamp = sibling.stat().st_mtime_ns
        graphs = {p: p.stat().st_mtime_ns for p in (build / ".openmktr").rglob("build.ninja")
                  if "other/main.o" in p.read_text() and "init/main.o" not in p.read_text()}
        self.assertTrue(graphs)
        root_graph = build / ".openmktr/ninja/build.ninja"
        root_stamp = root_graph.stat().st_mtime_ns
        # Kernel preparation refreshes this alias without changing its target.
        (build / "source").unlink()
        (build / "source").symlink_to(source, target_is_directory=True)
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        self.assertEqual(root_graph.stat().st_mtime_ns, root_stamp)
        time.sleep(0.02)
        (source / "init/main.c").write_text("updated init source\n")
        result = self.run_tool(*command)
        self.assertIn("No need to regenerate", result.stdout)
        self.assertEqual(root_graph.stat().st_mtime_ns, root_stamp)
        self.assertIn("updated init source", (build / "init/main.o").read_text())
        self.assertEqual(sibling.stat().st_mtime_ns, sibling_stamp)
        for path, stamp in graphs.items():
            self.assertEqual(path.stat().st_mtime_ns, stamp)
        time.sleep(0.02)
        (source / "init/local.h").write_text("updated init header\n")
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        self.assertIn("updated init header", (build / "init/main.o").read_text())
        self.assertEqual(sibling.stat().st_mtime_ns, sibling_stamp)
        # Rewriting identical fixdep content must retain frontend reuse; a
        # changed record must still rebuild the ownership index below.
        record = build / "init/.main.o.cmd"
        record.write_text(record.read_text())
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        with (source / "Makefile").open("a") as output:
            output.write("generated.h: seed\n\t@cp $< $@\n")
        time.sleep(0.02)
        (build / "seed").write_text("generated two\n")
        self.run_tool(*command)
        for scope in ("init", "other"):
            self.assertIn("generated two", (build / scope / "main.o").read_text())
        (build / "init/main.o").unlink()
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        self.assertTrue((build / "init/main.o").is_file())
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        unknown_object = build / "init/unindexed.o"
        unknown_object.touch()
        self.assertIn("complete=0", self.run_tool(*command).stdout)
        unknown_object.unlink()
        # Unknown fixdep syntax must keep the complete recursive correctness
        # path instead of claiming that an incomplete index proves ownership.
        (build / "init/.main.o.cmd").write_text("deps_init/main.o := $(UNKNOWN)\n")
        time.sleep(0.02)
        (source / "init/main.c").write_text("fallback init source\n")
        result = self.run_tool(*command)
        self.assertNotIn("covered changes", result.stdout)
        self.assertIn("fallback init source", (build / "init/main.o").read_text())

    def test_large_metadata_batch_keeps_content_and_missing_file_validation(self):
        files = [f"config{i}.mk" for i in range(2300)]
        for name in files:
            (self.root / name).touch()
        (self.root / files[-1]).write_text("VALUE := first\n")
        self.makefile("-include absent.mk\ninclude " + " ".join(files) +
                      "\n.PHONY: all\nall:\n\t@printf '%s' '$(VALUE)' > result\n")
        self.run_tool("--ninja")
        self.run_tool("--ninja")
        original = (self.root / files[-1]).stat()
        (self.root / files[-1]).write_text("VALUE := second\n")
        os.utime(self.root / files[-1], ns=(original.st_atime_ns, original.st_mtime_ns))
        self.run_tool("--ninja")
        self.assertEqual((self.root / "result").read_text(), "second")
        (self.root / "absent.mk").write_text("VALUE := third\n")
        (self.root / files[-1]).write_text("")
        self.run_tool("--ninja")
        self.assertEqual((self.root / "result").read_text(), "third")

    def test_shell_validation_stops_before_obsolete_conditional_effects(self):
        (self.root / "mode").write_text("old")
        self.makefile("MODE := $(shell cat mode)\n"
                      "ifeq ($(MODE),old)\nVALUE := $(shell printf x >> old-effects)\n"
                      "else\nVALUE := $(shell printf x >> new-effects)\nendif\n"
                      ".PHONY: all\nall:\n\t@:\n")
        self.run_tool("--ninja", "all")
        (self.root / "mode").write_text("new")
        self.run_tool("--ninja", "all")
        self.assertEqual((self.root / "old-effects").read_text(), "x")
        self.assertEqual((self.root / "new-effects").read_text(), "x")

    def test_shell_validation_preserves_diagnostics_once_per_invocation(self):
        self.makefile("VALUE := $(shell printf diagnostic >&2; printf value)\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(VALUE)' > output\n")
        for _ in range(2):
            result = self.run_tool("--ninja", "all")
            self.assertEqual(result.stdout.count("diagnostic"), 1, result.stdout)

    def test_imported_phony_prerequisites_and_dotted_phonies_keep_running(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text(
            ".PHONY: all FORCE action.done\nall: output action.done\n"
            "FORCE:\noutput: FORCE\n\t@printf x >> $@\n"
            "action.done:\n\t@printf x >> $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        for repeat in (1, 2):
            self.run_tool("--ninja", "-j8", *ALL_FEATURES,
                          "--use-ninja-phony-output", "all")
            for output in ("output", "action.done"):
                self.assertEqual((child / output).read_text(), "x" * repeat, output)

    def test_imported_shell_and_wildcard_inputs_invalidate_cached_children(self):
        child = self.root / "child"
        child.mkdir()
        (child / "config").write_text("one")
        (child / "first.src").touch()
        (child / "Makefile").write_text(
            "VALUE := $(shell cat config)\nSOURCES := $(wildcard *.src)\n"
            ".PHONY: all\nall: output\noutput: config $(SOURCES)\n"
            "\t@printf '%s' '$(VALUE):$(SOURCES)' > $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        command = ("--ninja", "-j8", *ALL_FEATURES,
                   "--use-ninja-phony-output", "all")
        self.run_tool(*command)
        self.assertEqual((child / "output").read_text(), "one:first.src")
        (child / "config").write_text("two")
        (child / "second.src").touch()
        self.run_tool(*command)
        self.assertEqual((child / "output").read_text(), "two:first.src second.src")

    def test_import_discovery_never_runs_effects_before_parent_prerequisites(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text(
            "$(file >>effects,$(wildcard ../ready))\n"
            ".PHONY: all\nall:\n\t@:\n")
        self.makefile(".PHONY: all child\nall: child\nchild: ready\n"
                      "\t@$(MAKE) -C child all\nready:\n\t@touch $@\n")
        for repeat in (1, 2):
            self.run_tool("--ninja", "-j8", *ALL_FEATURES,
                          "--use-ninja-phony-output", "all")
            self.assertEqual((child / "effects").read_text(), "../ready\n" * repeat)

    def test_deferred_environment_changes_keep_noop_generation_reusable(self):
        (self.root / "seed").write_text("ready")
        self.makefile("all: output\noutput: seed\n"
                      "\t@printf '%s:%s' '$(shell cat seed)' \"$$TEST_VALUE\" > $@\n")
        command = ("--ninja", *ALL_FEATURES, "all")
        env = {**os.environ, "TEST_VALUE": "one"}
        self.run_tool(*command, env=env)
        graph_time = (self.root / ".openmktr/ninja/build.ninja").stat().st_mtime_ns
        self.run_tool(*command, env=env)
        self.assertEqual((self.root / ".openmktr/ninja/build.ninja").stat().st_mtime_ns,
                         graph_time)
        self.run_tool(*command, env={**env, "TEST_VALUE": "two"})
        self.assertEqual((self.root / "output").read_text(), "ready:two")

    def test_import_cache_is_bound_to_generator_identity(self):
        executable = self.root / "tool"
        shutil.copy2(BINARY, executable)
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text("all: output\noutput:\n\t@touch $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        command = [str(executable), "--ninja", *ALL_FEATURES,
                   "--use-ninja-phony-output", "all"]
        subprocess.run(command, cwd=self.root, check=True, capture_output=True,
                       timeout=30)
        original = (self.root / ".openmktr/ninja/build.ninja").read_text()
        metadata = executable.stat()
        os.utime(executable, ns=(metadata.st_atime_ns,
                                 metadata.st_mtime_ns + 1_000_000))
        subprocess.run(command, cwd=self.root, check=True, capture_output=True,
                       timeout=30)
        self.assertNotEqual((self.root / ".openmktr/ninja/build.ninja").read_text(), original)

    def test_import_cache_checks_preserved_timestamp_makefile_edits(self):
        child = self.root / "child"
        child.mkdir()
        makefile = child / "Makefile"
        makefile.write_text("all: output\noutput:\n\t@printf first > $@\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        command = ("--ninja", *ALL_FEATURES, "all")
        self.run_tool(*command)
        before = makefile.stat()
        makefile.write_text(makefile.read_text().replace("first", "other"))
        os.utime(makefile, ns=(before.st_atime_ns, before.st_mtime_ns))
        self.run_tool(*command)
        self.assertEqual((child / "output").read_text(), "other")

    def test_phony_output_imports_preserve_alias_ownership_checks(self):
        (self.root / "alias").symlink_to(".", target_is_directory=True)
        self.makefile(".PHONY: all a b\nall: a b\na:\n\t@$(MAKE) -C a all\n"
                      "b:\n\t@$(MAKE) -C b all\n")
        for name, output in (("a", "../shared"), ("b", "../alias/shared")):
            child = self.root / name
            child.mkdir()
            (child / "Makefile").write_text(
                f"all: {output}\n{output}:\n\t@printf value > {output}\n")
        self.run_tool("--emit-ninja=.", *ALL_FEATURES,
                      "--use-ninja-phony-output", "all")
        self.assertNotIn("subninja ", (self.root / "build.ninja").read_text())
        self.assertFalse((self.root / "shared").exists())

    def test_dependency_fragments_recheck_directory_aliases_after_effects(self):
        (self.root / "dir").mkdir()
        self.makefile(
            ".PHONY: all dir\nall: a b dir\na b: dir/\n"
            "a: .KATI_TAGS = $(if $(shell rmdir dir),removed,removed)\n"
            "a:\n\t@printf a > $@\nb:\n\t@test -d dir && printf b > $@\n"
            "dir:\n\t@mkdir -p dir\n")
        # A directory input without its own rule is filtered only while it
        # exists. Visit the source before the tag removes it.
        self.run_tool("--emit-ninja=.", "-j32", *ALL_FEATURES,
                      "dir/", "all")
        graph = (self.root / "build.ninja").read_text()
        self.assertRegex(graph, r"(?m)^build a: \S+ \|\| \S+/.omktr-objects/env-\d+$")
        self.assertRegex(graph, r"(?m)^build b: \S+ dir/ \|\| \S+/.omktr-objects/env-\d+$")
        subprocess.run(["ninja", "-j32"], cwd=self.root, check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=30)
        self.assertEqual((self.root / "a").read_text(), "a")
        self.assertEqual((self.root / "b").read_text(), "b")

    def test_directory_producer_survives_emission_effects(self):
        (self.root / "dir").mkdir()
        self.makefile(
            ".PHONY: all dir\nall: a b dir\na b: dir/\n"
            "a: .KATI_TAGS = $(if $(shell rmdir dir),removed,removed)\n"
            "a b:\n\t@test -d dir && printf '$@' > $@\n"
            "dir:\n\t@touch plain\ndir/:\n\t@mkdir -p dir\n")
        self.run_tool("--emit-ninja=.", "-j32", *ALL_FEATURES, "dir/", "all")
        self.assertFalse((self.root / "dir").exists())
        subprocess.run(["ninja", "-j32"], cwd=self.root, check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=30)
        for name in ("a", "b"):
            self.assertEqual((self.root / name).read_text(), name)
        self.assertTrue((self.root / "plain").exists())

    def test_shared_prerequisite_fragments_preserve_duplicates_and_target_scopes(self):
        (self.root / "first").write_text("ready")
        (self.root / "second").write_text("unused")
        self.makefile(
            "all: a b\na: WORD = alpha\nb: WORD = beta\n"
            "a b: first second first\n"
            "\t@printf '%s' '$^|$+|$<|$(WORD)|$(shell cat first)' > $@\n")
        for mode in ("direct", "build"):
            with self.subTest(mode=mode):
                for name in ("a", "b"):
                    (self.root / name).unlink(missing_ok=True)
                args = ["-j32", *ALL_FEATURES, "all"]
                if mode == "build":
                    args.insert(0, "--ninja")
                self.run_tool(*args)
                for name, word in (("a", "alpha"), ("b", "beta")):
                    self.assertEqual((self.root / name).read_text(),
                                     f"first second|first second first|first|{word}|ready")
        (self.root / "first").write_text("changed")
        self.run_tool("--ninja", "-j32", *ALL_FEATURES, "all")
        for name, word in (("a", "alpha"), ("b", "beta")):
            self.assertEqual((self.root / name).read_text(),
                             f"first second|first second first|first|{word}|changed")

    def test_single_expression_admission_is_bounded_and_keeps_nested_effects(self):
        words = " ".join(str(i) for i in range(70000))
        self.makefile(
            "VALUES := $(foreach item," + words + ","
            "$(if $(filter 69999,$(item)),$(info EXPANSION-END))"
            "$(subst x,y,x$(item)))\n"
            "$(eval LAST := $(lastword $(VALUES)))\n"
            "all:\n\t@printf '%s' '$(words $(VALUES)):$(firstword $(VALUES)):$(LAST)' > result\n")
        output = self.run_tool("--ninja", "-j32", *ALL_FEATURES,
                               "--kati-stats", "all").stdout
        self.assertLess(output.index("evaluation recording disabled"),
                        output.index("EXPANSION-END"))
        match = re.search(r"recording disabled after (\d+) hits and (\d+) misses", output)
        self.assertIsNotNone(match, output)
        self.assertLessEqual(int(match[1]) + int(match[2]), 65536)
        self.assertEqual((self.root / "result").read_text(), "70000:y0:y69999")
        self.run_tool("-j32", "all")
        self.assertEqual((self.root / "result").read_text(), "70000:y0:y69999")

    def test_unproductive_recording_falls_back_without_losing_effects(self):
        (self.root / "bulk.mk").write_text(
            "".join(f"V{i} := $(subst X,Y,X{i})\n" for i in range(70000)) +
            "$(info ADMISSION-NESTED-END)\n")
        self.makefile("$(eval include bulk.mk)\n"
                      "$(eval EFFECT := $(V69999))\n"
                      "all:\n\t@printf '%s' '$(V0):$(EFFECT)' > result\n")
        output = self.run_tool("--ninja", "-j32", *ALL_FEATURES,
                               "--kati-stats", "all").stdout
        self.assertIn("evaluation recording disabled", output)
        self.assertLess(output.index("evaluation recording disabled"),
                        output.index("ADMISSION-NESTED-END"))
        self.assertEqual((self.root / "result").read_text(), "Y0:Y69999")
        output = self.run_tool("-j32", *ALL_FEATURES, "all").stdout
        self.assertEqual((self.root / "result").read_text(), "Y0:Y69999")

    def test_compact_absolute_paths_preserve_outputs(self):
        directory = self.root / ("long-directory-" * 4) / "build"
        directory.mkdir(parents=True)
        target = directory / "output"
        (directory / "Makefile").write_text(
            f"all: {target}\n{target}:\n\t@printf done > $@\n")
        for profile in ("off", "features"):
            if target.exists():
                target.unlink()
            subprocess.run([str(BINARY), "--ninja", "-j32",
                            *graph_flags(profile)], cwd=directory,
                           capture_output=True, check=True, timeout=30)
            self.assertEqual(target.read_text(), "done")
            graph = (directory / ".openmktr/ninja/build.ninja").read_text()
            self.assertEqual("omktr_path_" in graph, profile == "features")

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="omktr-graph-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def run_tool(self, *args, check=True, **kwargs):
        return subprocess.run([str(BINARY), *args], cwd=self.root, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              check=check, timeout=30, **kwargs)

    def makefile(self, source):
        (self.root / "Makefile").write_text(source)

    def test_shared_dependency_waiters_keep_the_recipe_budget_busy(self):
        worker = '''import fcntl,json,sys,time
from pathlib import Path
expected=int(sys.argv[2])
def update(change):
 with open('counter','a+') as stream:
  fcntl.flock(stream,fcntl.LOCK_EX);stream.seek(0);data=stream.read()
  value=json.loads(data) if data else dict(active=0,peak=0,started=0,release=False,deadline=time.monotonic()+2)
  result=change(value);stream.seek(0);stream.truncate();json.dump(value,stream)
  return result
def enter(value):
 value['active']+=1;value['started']+=1;value['peak']=max(value['peak'],value['active'])
 value['release']=value['release'] or value['peak']>=expected
update(enter)
def ready(value):
 value['release']=value['release'] or time.monotonic()>=value['deadline']
 return value['release']
while not update(ready):time.sleep(.01)
time.sleep(.02)
update(lambda value:value.update(active=value['active']-1))
Path(sys.argv[1]).write_text('built')
'''
        for mode, jobs, serialized in (("direct", 1, False), ("direct", 8, False),
                                       ("direct", 16, False), ("build", 8, False),
                                       ("build", 16, False), ("recursive", 8, False),
                                       ("recursive", 16, False), ("direct", 8, True),
                                       ("direct-cycle", 8, False),
                                       ("recursive-cycle", 8, False)):
            with self.subTest(mode=mode, jobs=jobs, serialized=serialized):
                build = self.root / f"{mode}-{jobs}-{serialized}"
                build.mkdir()
                outputs = build
                execution_mode = mode.removesuffix("-cycle")
                if execution_mode == "recursive":
                    outputs = build / "child"
                    outputs.mkdir()
                    (build / "Makefile").write_text(
                        "all:\n\t@for directory in child; do $(MAKE) -C $$directory all || exit $$?; done\n")
                (outputs / "worker.py").write_text(worker)
                expected = 1 if serialized else jobs
                aliases = [f"alias{i}" for i in range(32)]
                leaves = [f"leaf{i}" for i in range(16)]
                source = ".NOTPARALLEL:\n" if serialized else ""
                source += "all: " + " ".join(aliases) + " consumer\n"
                source += "consumer: alias0\n\t@printf done > $@\n"
                for i, alias in enumerate(aliases):
                    source += f"{alias}: shared extra{i}\n\t@printf done > $@\n"
                    source += f"extra{i}:\n\t@:\n"
                source += "shared: " + " ".join(leaves) + "\n\t@printf done > $@\n"
                if mode.endswith("-cycle"):
                    source += "shared: cycle-a\ncycle-a: cycle-b\ncycle-b: cycle-a\n"
                source += " ".join(leaves) + f":\n\t@python worker.py $@ {expected}\n"
                (outputs / "Makefile").write_text(source)
                command = [str(BINARY), *(["--ninja"] if execution_mode != "direct" else []),
                           f"-j{jobs}", "all", "--kati-stats"]
                if execution_mode == "recursive":
                    command.extend(ALL_FEATURES)
                result = subprocess.run(command, cwd=build, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=30, check=True)
                if not mode.endswith("-cycle"):
                    self.assertNotIn("Circular", result.stdout)
                counter = json.loads((outputs / "counter").read_text())
                self.assertEqual(counter["started"], 16)
                self.assertEqual(counter["active"], 0)
                self.assertEqual(counter["peak"], expected)
                for leaf in leaves:
                    self.assertEqual((outputs / leaf).read_text(), "built")
                self.assertEqual((outputs / "consumer").read_text(), "done")

    def test_write_if_changed_content_mode_and_failures(self):
        self.run_tool("--write-if-changed", "output", "--", "printf", "one")
        output = self.root / "output"
        output.chmod(0o640)
        before = output.stat()
        self.run_tool("--write-if-changed", "output", "--", "printf", "one")
        self.assertEqual(before.st_mtime_ns, output.stat().st_mtime_ns)
        self.assertEqual(output.stat().st_mode & 0o777, 0o640)
        failed = self.run_tool("--write-if-changed", "output", "--", "sh", "-c",
                               "printf broken; printf error >&2; exit 7", check=False)
        self.assertEqual(failed.returncode, 7)
        self.assertIn("error", failed.stdout)
        self.assertEqual(output.read_text(), "one")
        self.run_tool("--write-if-changed", "output", "--", "printf", "two")
        self.assertEqual(output.read_text(), "two")
        self.assertEqual(output.stat().st_mode & 0o777, 0o640)
        self.assertEqual(list(self.root.glob("*.tmp.*")), [])
        output.chmod(0o4640)
        self.run_tool("--write-if-changed", "output", "--", "printf", "special mode")
        self.assertEqual(output.stat().st_mode & 0o7777, 0o4640)

    def test_write_if_changed_shares_the_recursive_recipe_budget(self):
        worker = '''import fcntl,json,sys,time
from pathlib import Path
path=Path('../counter')
def update(change):
 with path.open('a+') as stream:
  fcntl.flock(stream,fcntl.LOCK_EX);stream.seek(0);data=stream.read()
  value=json.loads(data) if data else dict(active=0,peak=0,started=0,release=False,deadline=time.monotonic()+2)
  result=change(value);stream.seek(0);stream.truncate();json.dump(value,stream)
  return result
def enter(value):
 value['active']+=1;value['started']+=1;value['peak']=max(value['peak'],value['active'])
 value['release']=value['release'] or value['peak']>int(sys.argv[2])
update(enter)
if sys.argv[1]=='helper':Path('../helper-ready').touch()
def ready(value):
 value['release']=value['release'] or time.monotonic()>=value['deadline']
 return value['release']
while not update(ready):time.sleep(.01)
time.sleep(.03)
update(lambda value:value.update(active=value['active']-1))
print(sys.argv[1])
'''
        for jobs in (1, 4, 8, 16):
            with self.subTest(jobs=jobs):
                build = self.root / str(jobs)
                build.mkdir()
                (build / "mid").mkdir()
                (build / "leaf").mkdir()
                (build / "worker.py").write_text(worker)
                (build / "Makefile").write_text(
                    "all:\n\t@for directory in mid; do $(MAKE) -C $$directory all; done\n")
                (build / "mid/Makefile").write_text(
                    "all: helper child\nhelper:\n"
                    f"\t@$(MAKE) --write-if-changed output -- python ../worker.py helper {jobs}\n"
                    "child:\n\t@while [ ! -f ../helper-ready ]; do sleep .01; done; "
                    "$(MAKE) -C ../leaf all\n")
                leaves = " ".join(f"leaf{i}" for i in range(16))
                (build / "leaf/Makefile").write_text(
                    f"all: {leaves}\n{leaves}:\n\t@python ../worker.py $@ {jobs}\n")
                subprocess.run([str(BINARY), "--ninja", f"-j{jobs}", "all"], cwd=build,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               text=True, timeout=30, check=True)
                counter = json.loads((build / "counter").read_text())
                self.assertEqual(counter["started"], 17)
                self.assertEqual(counter["active"], 0)
                self.assertLessEqual(counter["peak"], jobs)
                self.assertEqual((build / "mid/output").read_text(), "helper\n")

    @unittest.skipUnless(sys.platform.startswith("linux"), "uses Linux process descriptors")
    def test_write_if_changed_interrupts_while_waiting_for_a_job_slot(self):
        output = self.root / "output"
        output.write_text("previous")
        fifo = self.root / "budget"
        os.mkfifo(fifo)
        fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, fd)
        env = dict(os.environ, KATI_JOBSERVER_FIFO=str(fifo), KATI_JOBSERVER_RESERVED="0")
        process = subprocess.Popen([str(BINARY), "--write-if-changed", "output", "--", "sh", "-c",
                                    "touch producer-started; printf changed"], cwd=self.root,
                                   env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.addCleanup(lambda: process.kill() if process.poll() is None else None)
        opened = False
        for _ in range(500):
            if process.poll() is not None:
                break
            for descriptor in Path(f"/proc/{process.pid}/fd").glob("*"):
                try:
                    opened |= os.readlink(descriptor) == str(fifo)
                except FileNotFoundError:
                    pass
            if opened:
                break
            time.sleep(.01)
        self.assertTrue(opened, "helper did not enter jobserver admission")
        process.send_signal(signal.SIGINT)
        process.communicate(timeout=5)
        self.assertEqual(process.returncode, 130)
        self.assertEqual(output.read_text(), "previous")
        self.assertFalse((self.root / "producer-started").exists())
        self.assertEqual(list(self.root.glob("output.tmp.*")), [])

    def test_write_if_changed_returns_failed_and_inherited_job_slots(self):
        output = self.root / "output"
        output.write_text("previous")
        before = output.stat().st_mtime_ns
        fifo = self.root / "budget"
        os.mkfifo(fifo)
        fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, fd)
        os.write(fd, b"x")
        env = dict(os.environ, KATI_JOBSERVER_FIFO=str(fifo), KATI_JOBSERVER_RESERVED="0")
        failed = self.run_tool("--write-if-changed", "output", "--", "sh", "-c",
                               "printf broken; exit 7", env=env, check=False)
        self.assertEqual(failed.returncode, 7)
        self.assertEqual(output.read_text(), "previous")
        self.assertEqual(output.stat().st_mtime_ns, before)
        self.assertEqual(os.read(fd, 1), b"x")
        env["KATI_JOBSERVER_RESERVED"] = "1"
        self.run_tool("--write-if-changed", "output", "--", "printf", "stable", env=env)
        self.assertEqual(output.read_text(), "stable")
        with self.assertRaises(BlockingIOError):
            os.read(fd, 1)

    def test_write_if_changed_rejects_nonregular_outputs(self):
        (self.root / "target").write_text("untouched")
        (self.root / "link").symlink_to("target")
        (self.root / "directory").mkdir()
        for name in ("link", "directory"):
            self.assertNotEqual(self.run_tool("--write-if-changed", name, "--", "printf",
                                              "changed", check=False).returncode, 0)
        self.assertEqual((self.root / "target").read_text(), "untouched")

    def test_write_if_changed_comparison_failure_preserves_previous_output(self):
        output = self.root / "output"
        output.write_text("previous")
        output.chmod(0)
        before = output.stat().st_mtime_ns
        binary = self.root / "helper"
        shutil.copyfile(BINARY, binary)
        binary.chmod(0o755)
        self.root.chmod(0o777)
        kwargs = {"preexec_fn": lambda: os.setuid(65534)} if os.geteuid() == 0 else {}
        result = subprocess.run([str(binary), "--write-if-changed", "output", "--", "printf", "new"],
                                cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=10, **kwargs)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"cannot compare", result.stdout)
        output.chmod(0o600)
        self.assertEqual(output.read_text(), "previous")
        self.assertEqual(output.stat().st_mtime_ns, before)
        self.assertEqual(list(self.root.glob("output.tmp.*")), [])

    def test_write_if_changed_restat_prunes_only_unchanged_downstream_work(self):
        (self.root / "input").write_text("one")
        self.makefile(".PHONY: all force\nall: output\n.KATI_RESTAT: generated\n"
                      "generated: force input\n"
                      "\t@$(MAKE) --write-if-changed generated -- cat input\n"
                      "output: generated\n\t@cp generated output\n")
        self.run_tool("--ninja")
        before = {name: (self.root / name).stat().st_mtime_ns for name in ("generated", "output")}
        self.run_tool("--ninja")
        self.assertEqual(before, {name: (self.root / name).stat().st_mtime_ns for name in before})
        (self.root / "input").write_text("two")
        self.run_tool("--ninja")
        for name in before:
            self.assertEqual((self.root / name).read_text(), "two")
            self.assertNotEqual((self.root / name).stat().st_mtime_ns, before[name])

    def test_compact_rules_preserve_expanded_commands(self):
        self.makefile(".PHONY: all\nall: a b\na:\n\t@printf 'a $$HOME' > a\n"
                      "b:\n\t@printf 'b $$HOME' > b\n")
        self.run_tool("--emit-ninja=.", "--internal-graph-optimizations=off")
        plain = subprocess.check_output(["ninja", "-t", "commands"], cwd=self.root)
        self.run_tool("--emit-ninja=.", "--internal-graph-optimizations=default")
        compact = subprocess.check_output(["ninja", "-t", "commands"], cwd=self.root)
        # Profiles are carried by immutable environment snapshots. The
        # serialization comparison excludes only that content-selected path.
        normalize = lambda value: re.sub(rb"/env-[0-9]+(?:\.[0-9]+)?", b"/env-SNAPSHOT", value)
        self.assertEqual(normalize(plain), normalize(compact))
        graph = (self.root / "build.ninja").read_text()
        self.assertEqual(graph.count("\nrule "), 1)
        self.assertEqual(graph.count(" --internal-run-recipe "), 1)
        self.assertNotIn("--internal-run-recipe", "\n".join(
            line for line in graph.splitlines() if line.startswith(" omktr_command =")))
        subprocess.run(["sh", "ninja.sh"], cwd=self.root, check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual((self.root / "a").read_text(), "a $HOME")

    def test_write_if_changed_interruption_preserves_existing_output(self):
        (self.root / "output").write_text("original")
        command = [str(BINARY), "--write-if-changed", "output", "--", "sh", "-c",
                   "printf partial; : > started; sleep 30"]
        process = subprocess.Popen(command, cwd=self.root, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True)
        try:
            deadline = time.monotonic() + 5
            while not (self.root / "started").exists():
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            process.send_signal(signal.SIGTERM)
            process.communicate(timeout=5)
            self.assertEqual(process.returncode, 128 + signal.SIGTERM)
            self.assertEqual((self.root / "output").read_text(), "original")
            self.assertEqual(list(self.root.glob("*.tmp.*")), [])
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate()

    def test_monitor_overflow_requires_ordinary_validation(self):
        limit = Path("/proc/sys/fs/inotify/max_queued_events")
        if not limit.exists() or int(limit.read_text()) > 65536:
            self.skipTest("bounded Linux inotify overflow injection unavailable")
        self.addCleanup(lambda: self.run_tool("--monitor", "stop", check=False))
        self.run_tool("--monitor", "start")
        status = self.run_tool("--monitor", "status").stdout
        pid = int(re.search(r"pid=(\d+)", status)[1])
        os.kill(pid, signal.SIGSTOP)
        try:
            for index in range(int(limit.read_text()) + 128):
                (self.root / f"event-{index}").touch()
        finally:
            os.kill(pid, signal.SIGCONT)
        self.assertIn("fallback", self.run_tool("--monitor", "status").stdout)
        self.makefile("all:\n\t@printf correct > result\n")
        self.run_tool("--ninja", *ALL_FEATURES)
        self.assertEqual((self.root / "result").read_text(), "correct")

    def test_persistent_evaluation_handles_dynamic_state_and_effects(self):
        self.makefile("include config.mk\nNAME := X\nX = first\nX += $(EXTRA)\n"
                      "value = $(sort $($(NAME)))\n"
                      "define emit\n$(1) := $(2)\nendef\n"
                      "$(eval $(call emit,DYNAMIC,$(value)))\n"
                      "ifeq ($(SELECT),one)\nBRANCH := one\nelse\nBRANCH := two\nendif\n"
                      "WORDS := $(foreach x,b a,$(sort $(x) c))\n"
                      "$(info visible)\n$(file >>effects,once)\n"
                      ".PHONY: all\nall:\n"
                      "\t@printf '%s' '$(DYNAMIC)|$(BRANCH)|$(WORDS)' > result\n")
        for index, (extra, select) in enumerate((("z", "one"), ("z", "two"), ("a", "one"), ("a", "one"))):
            (self.root / "config.mk").write_text(f"EXTRA := {extra}\nSELECT := {select}\n")
            result = self.run_tool("--ninja", *ALL_FEATURES, "--kati-stats")
            self.assertEqual(result.stdout.count("visible"), 1)
            expected = " ".join(sorted(("first", extra)))
            self.assertEqual((self.root / "result").read_text(), f"{expected}|{select}|b c a c")
            self.assertEqual((self.root / "effects").read_text().splitlines(), ["once"] * (index + 1))
        self.assertIn("evaluation regions:", result.stdout)
        self.assertGreater(int(re.search(r"evaluation regions: (\d+) hits", result.stdout)[1]), 0)
        cache = self.root / ".openmktr/ninja/.kati_stamp.evaluation"
        self.assertTrue(cache.exists())
        cache.write_bytes(b"broken")
        self.run_tool("--ninja", *ALL_FEATURES)
        self.assertIn("first", (self.root / "result").read_text())

    def test_filesystem_queries_refresh_after_ordered_effects(self):
        source = ("BEFORE := $(wildcard *.marker)\n"
                  "FIND_BEFORE := $(shell find . -name '*.marker' -type f)\n"
                  "$(file >one.marker,one)\n"
                  "MIDDLE := $(wildcard *.marker)\n"
                  "FIND_MIDDLE := $(shell find . -name '*.marker' -type f)\n"
                  "DROP := $(shell rm -f one.marker)\n"
                  "AFTER := $(wildcard *.marker)\n"
                  "FIND_AFTER := $(shell find . -name '*.marker' -type f)\n"
                  ".PHONY: all\nall:\n"
                  "\t@printf '%s' '$(BEFORE)|$(FIND_BEFORE)|$(MIDDLE)|$(FIND_MIDDLE)|$(AFTER)|$(FIND_AFTER)' > result\n")
        for profile in ("off", "default", "features"):
            for mode in ([], ["--ninja"]):
                self.makefile(source)
                self.run_tool(*mode, *graph_flags(profile), "--use-find-emulator", "all")
                self.assertEqual((self.root / "result").read_text(), "||one.marker|./one.marker||")

    def test_include_iteration_keeps_its_snapshot_across_file_effects(self):
        for profile in ("off", "features"):
            case = self.root / profile
            (case / "inc").mkdir(parents=True)
            (case / "Makefile").write_text("include inc/*.mk\nall:\n"
                                          "\t@printf '%s' '$(A)|$(B)|$(EXTRA)|$(SEEN)' > result\n")
            (case / "inc/a.mk").write_text("A := a\n$(file >inc/extra.mk,EXTRA := unexpected)\n"
                                           "SEEN := $(wildcard inc/*.mk)\n")
            (case / "inc/b.mk").write_text("B := b\n")
            subprocess.run([str(BINARY), "--ninja", *graph_flags(profile), "all"],
                           cwd=case, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=True, timeout=30)
            self.assertEqual((case / "result").read_text(), "a|b||inc/a.mk inc/b.mk inc/extra.mk")

    def test_recursive_appends_invalidate_cached_expansions(self):
        self.makefile("X = one\nA := $(X)\nX += two\nB := $(X)\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(A)|$(B)' > result\n")
        for _ in range(2):
            self.run_tool("--ninja", *ALL_FEATURES)
            self.assertEqual((self.root / "result").read_text(), "one|one two")

    def test_assignment_replay_preserves_state_precedence_and_branch_removal(self):
        (self.root / "config.mk").write_text("INPUT := two\n")
        source = ("include config.mk\nASSIGNED := $(sort $(INPUT) one)\n"
                  "COPY := $(ASSIGNED) tail\n"
                  "ifeq ($(KEEP),yes)\nREMOVABLE := present\nendif\n"
                  "$(info force evaluation)\n.PHONY: all\nall:\n"
                  "\t@printf '%s' '$(ASSIGNED)|$(COPY)|$(origin ASSIGNED)|$(REMOVABLE)' > result\n")
        self.makefile(source)
        options = ("--ninja", *ALL_FEATURES, "--kati-stats", "KEEP=yes")
        self.run_tool(*options)
        second = self.run_tool(*options)
        self.assertGreater(int(re.search(r"assignment region replays: (\d+)", second.stdout)[1]), 0)
        self.assertEqual((self.root / "result").read_text(), "one two|one two tail|file|present")
        self.run_tool("--ninja", *ALL_FEATURES, "KEEP=no", "ASSIGNED=override")
        self.assertEqual((self.root / "result").read_text(), "override|override tail|command line|")
        (self.root / "config.mk").write_text("INPUT := three\n")
        self.run_tool("--ninja", *ALL_FEATURES, "KEEP=no")
        self.assertEqual((self.root / "result").read_text(), "one three|one three tail|file|")

    def test_undefined_read_replay_preserves_symbol_observations_and_invalidation(self):
        definitions = "".join(f"KEEP_{i} := value\nLOOK_{i} := dyn_missing_{i}\n" for i in range(200))
        expression = "".join(f"x$($(LOOK_{i}))" for i in reversed(range(200)))
        self.makefile("include config.mk\n" + definitions +
                      f"RESULT := {expression}x$($(zz_selector))\n" +
                      "$(info SYMBOLS=$(filter KEEP_%,$(.KATI_SYMBOLS)))\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(RESULT)' > result\n")
        for selector in ("dyn_missing_old", "dyn_missing_new"):
            (self.root / "config.mk").write_text(f"zz_selector := {selector}\n")
            ordinary = self.run_tool("--ninja", "--internal-graph-optimizations=off")
            expected = next(line for line in ordinary.stdout.splitlines() if line.startswith("SYMBOLS="))
            for _ in range(2):
                cached = self.run_tool("--ninja", *ALL_FEATURES, "--kati-stats")
                observed = next(line for line in cached.stdout.splitlines() if line.startswith("SYMBOLS="))
                self.assertEqual(observed, expected)
                self.assertEqual((self.root / "result").read_text(), "x" * 201)
            self.assertGreater(int(re.search(r"assignment region replays: (\d+)", cached.stdout)[1]), 0)

    def test_pattern_scope_index_preserves_late_eval_and_append_order(self):
        source = ("FLAG := global\ndefine ADD_PATTERN\na%.o: FLAG += late\nendef\n"
                  ".SECONDEXPANSION:\n.PHONY: all trigger\n"
                  "all: trigger ab.o\ntrigger: $$(eval $$(ADD_PATTERN))\n"
                  "%.o: FLAG += broad\nab.o: FLAG += explicit\n"
                  "%.o:\n\t@printf '%s' '$(FLAG)' > $@\n")
        expected = None
        for profile in ("off", "default", "features"):
            for mode in ("direct", "ninja"):
                case = self.root / f"{profile}-{mode}"
                case.mkdir()
                (case / "Makefile").write_text(source)
                command = [str(BINARY)] + (["--ninja"] if mode == "ninja" else [])
                subprocess.run([*command, *graph_flags(profile), "all"],
                               cwd=case, check=True, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=30)
                value = (case / "ab.o").read_text()
                if expected is None:
                    expected = value
                self.assertEqual(value, expected)
                self.assertIn("late", value)

    def test_general_state_program_replays_mutations_in_fresh_invocations(self):
        source = ("include config.mk\n"
                  "fn = $(strip $(1))-$(SUFFIX)\n"
                  "LIST := $(foreach item,$(ITEMS),$(call fn,$(item)))\n"
                  "NAME := CHOICE\n$(NAME) = $(SUFFIX) deferred\nCHOICE += more\n"
                  "export CHOICE\nTEMP = obsolete\nundefine TEMP\n"
                  "vpath %.src source\n.SECONDEXPANSION:\n"
                  "ifeq ($(KEEP),yes)\nKEPT = present\nendif\n"
                  "define DECL\ndyn_$(TARGET):\n"
                  "\t@printf '%s' '$(TARGET)' > dynamic-result\nendef\n"
                  "$(eval $(DECL))\n.PHONY: all selected dyn_$(TARGET)\n"
                  "all: selected dyn_$(TARGET)\n"
                  "selected: export LOCAL := $(sort $(ITEMS))\n"
                  "selected: $$(AFTER)\n"
                  "\t@printf '%s' '$(LIST)|$(CHOICE)|$(origin CHOICE)|$(flavor CHOICE)|$(TEMP)|$(KEPT)|$(LOCAL)|$@' > result\n"
                  "\t@printf '%s' \"$$CHOICE|$$LOCAL\" > environment\n"
                  "AFTER = input.src\n$(file >>effects,x)\n")
        cases = []
        for mode, profile in (("direct", "off"), ("ninja", "off"),
                              ("ninja", "features")):
            directory = self.root / f"{mode}-{profile}"
            directory.mkdir()
            (directory / "source").mkdir()
            (directory / "source/input.src").write_text("input\n")
            (directory / "Makefile").write_text(source)
            cases.append((directory, mode, profile))
        invocations = 0
        for suffix, items, keep, target in (("first", "c a", "yes", "one"),
                                            ("second", "d b", "no", "two")):
            for directory, _, _ in cases:
                (directory / "config.mk").write_text(
                    f"SUFFIX := {suffix}\nITEMS := {items}\nKEEP := {keep}\nTARGET := {target}\n")
            for repeat in range(2):
                invocations += 1
                expected = None
                for directory, mode, profile in cases:
                    command = [str(BINARY), *(["--ninja"] if mode == "ninja" else []),
                               *graph_flags(profile), "--kati-stats", "-j8", "all"]
                    result = subprocess.run(command, cwd=directory, check=True, text=True,
                                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                            timeout=30)
                    outputs = [(directory / name).read_bytes()
                               for name in ("result", "environment", "dynamic-result")]
                    if expected is None:
                        expected = outputs
                    self.assertEqual(outputs, expected)
                    self.assertEqual((directory / "effects").read_text(), "x\n" * invocations)
                    if profile == "features" and repeat:
                        for kind in ("assign", "rule", "conditional", "export",
                                     "undefine", "vpath", "command", "include"):
                            match = re.search(rf"state operation replays \({kind}\): (\d+)", result.stdout)
                            self.assertIsNotNone(match, result.stdout)
                            self.assertGreater(int(match[1]), 0)

    def test_call_foreach_reuse_preserves_local_symbol_observations(self):
        self.makefile("include config.mk\nfn = $(0):$(1):$(OUTER)\n"
                      "ifeq ($(FIRST),yes)\nEARLY := $(call fn,early)\nendif\n"
                      "RESULT := $(foreach $(ITER),$(ITEMS),$(call fn,$($(ITER))))\n"
                      "$(info LOCALS=$(sort $(filter 0 1 2 3 4 5 6 7 8 9 iter_%,$(.KATI_SYMBOLS))))\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(RESULT)' > result\n")
        for first, iterator, items in (("yes", "iter_old", "a b"),
                                       ("no", "iter_new", "c d")):
            (self.root / "config.mk").write_text(
                f"FIRST := {first}\nITER := {iterator}\nITEMS := {items}\nOUTER := global\n")
            ordinary = self.run_tool("--ninja", "--internal-graph-optimizations=off")
            expected = (self.root / "result").read_text()
            symbols = next(line for line in ordinary.stdout.splitlines() if line.startswith("LOCALS="))
            for _ in range(3):
                cached = self.run_tool("--ninja", *ALL_FEATURES, "--kati-stats", "--regen-debug")
                self.assertEqual((self.root / "result").read_text(), expected)
                self.assertEqual(next(line for line in cached.stdout.splitlines()
                                      if line.startswith("LOCALS=")), symbols)
            self.assertGreater(int(re.search(r"assignment region replays: (\d+)", cached.stdout)[1]), 0)
            self.assertRegex(cached.stdout, r"state replay: Makefile:6 assign")

    def test_state_replay_reuses_downstream_status_without_repeating_effects(self):
        self.makefile("IGNORED := $(shell printf x >>effects; exit $(RET))\n"
                      "STATUS := $(.SHELLSTATUS)\n.PHONY: all\nall:\n"
                      "\t@printf '%s' '$(STATUS)' > result\n")
        invocations = 0
        for status in ("0", "1"):
            for repeat in range(2):
                invocations += 1
                result = self.run_tool("--ninja", *ALL_FEATURES,
                                       "--kati-stats", "--regen-debug", f"RET={status}")
                self.assertEqual((self.root / "result").read_text(), status)
                self.assertEqual((self.root / "effects").read_text(), "x" * invocations)
                if repeat:
                    self.assertIn("No need to regenerate ninja file", result.stdout)

    def test_eval_assignment_to_call_parameter_retains_the_live_binding(self):
        self.makefile("1 := outer\n"
                      "define inner\n$(eval 1 := discarded)$(1)\nendef\n"
                      ".PHONY: all\nall:\n"
                      "\t@printf '%s' '$(call inner,argument)|$(1)' > result\n")
        for profile in ("off", "default", "features"):
            for _ in range(2):
                self.run_tool("--ninja", *graph_flags(profile))
                self.assertEqual((self.root / "result").read_text(), "argument|outer")

    def test_native_file_and_wildcard_replay_tracks_negative_dependencies(self):
        (self.root / "files").mkdir()
        (self.root / "value").write_text("one\n")
        self.makefile("include config.mk\n"
                      "VALUE := $(file <value)|$(file <absent)\n"
                      "FILES := $(wildcard files/*.src files/new/*.src)\n"
                      "$(file >>effects,x)\n.PHONY: all\nall:\n"
                      "\t@printf '%s' '$(VALUE)|$(FILES)' > result\n")
        effects = 0
        for change in range(5):
            if change == 1:
                old = (self.root / "value").stat()
                (self.root / "value").write_text("two\n")
                os.utime(self.root / "value", ns=(old.st_atime_ns, old.st_mtime_ns))
            elif change == 2:
                (self.root / "absent").write_text("created\n")
                (self.root / "files/new").mkdir()
                (self.root / "files/new/a.src").write_text("source")
            elif change == 3:
                (self.root / "absent").unlink()
                (self.root / "files/new/a.src").unlink()
            (self.root / "config.mk").write_text(f"UNRELATED := {change}\n")
            expected = None
            for profile in ("off", "features", "features"):
                effects += 1
                result = self.run_tool("--ninja", *graph_flags(profile),
                                       "--regen-debug", "--kati-stats")
                value = (self.root / "result").read_text()
                if expected is None:
                    expected = value
                self.assertEqual(value, expected)
                self.assertEqual((self.root / "effects").read_text(), "x\n" * effects)
            self.assertRegex(result.stdout, r"state replay: Makefile:2 assign")
            self.assertRegex(result.stdout, r"state replay: Makefile:3 assign")
            self.assertRegex(result.stdout, r"native observations: [1-9]\d* validated")

    def test_native_find_replay_and_validation_track_search_membership(self):
        self.makefile("FAILED := $(shell exit 1)\n"
                      "FOUND := $(shell find . -name '*.src')\n"
                      "STATUS := $(.SHELLSTATUS)\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(FOUND)|$(STATUS)' > result\n")
        for change in range(4):
            if change == 1:
                before = self.root.stat()
                (self.root / "top.src").write_text("one")
                os.utime(self.root, ns=(before.st_atime_ns, before.st_mtime_ns))
            elif change == 2:
                (self.root / "new").mkdir()
                (self.root / "new/child.src").write_text("two")
            elif change == 3:
                (self.root / "top.src").unlink()
            expected = None
            for profile in ("off", "features", "features"):
                result = self.run_tool("--ninja", *graph_flags(profile),
                                       "--use-find-emulator", "--regen-debug", "--kati-stats")
                value = (self.root / "result").read_text()
                if expected is None:
                    expected = value
                self.assertEqual(value, expected)
                self.assertTrue(value.endswith("|0"))
            self.assertIn("No need to regenerate ninja file", result.stdout)
        # Without arbitrary effects, the stamp checker must also find a new
        # top-level result even when the directory mtime was preserved.
        self.makefile("FOUND := $(shell find . -name '*.src')\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(FOUND)' > result\n")
        self.run_tool("--ninja", "--use-find-emulator")
        before = self.root.stat()
        (self.root / "late.src").write_text("late")
        os.utime(self.root, ns=(before.st_atime_ns, before.st_mtime_ns))
        self.run_tool("--ninja", "--use-find-emulator")
        self.assertIn("late.src", (self.root / "result").read_text())

    def test_include_certificate_tracks_vpath_directory_membership(self):
        (self.root / "search").mkdir()
        (self.root / "input").write_text("local")
        self.makefile("VPATH := search\n"
                      "include generated.mk\n"
                      "generated.mk:\n\t@printf 'VALUE := ready\\n' > $@\n"
                      ".PHONY: all\nall: output\n"
                      "output: input\n\t@cat $< > $@\n")
        self.run_tool("--ninja", "-j8", *ALL_FEATURES, "all")
        self.assertEqual((self.root / "output").read_text(), "local")
        noop = self.run_tool("--ninja", "-j8", *ALL_FEATURES,
                             "--regen-debug", "all")
        self.assertIn("ninja: no work to do.", noop.stdout)

        (self.root / "input").unlink()
        (self.root / "search/input").write_text("vpath")
        result = self.run_tool("--ninja", "-j8", *ALL_FEATURES,
                               "--regen-debug", "all")
        self.assertEqual((self.root / "output").read_text(), "vpath")
        self.assertNotIn("No need to regenerate ninja file", result.stdout)

    def test_include_certificate_ignores_makefile_timestamp_only_changes(self):
        self.makefile("VALUE := first\n.PHONY: all\nall:\n"
                      "\t@printf '%s' '$(VALUE)' > result\n")
        makefile = self.root / "Makefile"
        self.run_tool("--ninja", *ALL_FEATURES)
        before = makefile.stat()
        os.utime(makefile, ns=(before.st_atime_ns,
                               before.st_mtime_ns + 2_000_000_000))
        noop = self.run_tool("--ninja", *ALL_FEATURES)
        self.assertIn("No need to regenerate ninja file", noop.stdout)
        self.assertEqual((self.root / "result").read_text(), "first")

        makefile.write_text("VALUE := second\n.PHONY: all\nall:\n"
                            "\t@printf '%s' '$(VALUE)' > result\n")
        changed = self.run_tool("--ninja", *ALL_FEATURES)
        self.assertNotIn("No need to regenerate ninja file", changed.stdout)
        self.assertEqual((self.root / "result").read_text(), "second")

    def test_makeflags_job_count_does_not_regenerate_but_other_flags_do(self):
        self.makefile("ifeq ($(filter -s,$(MAKEFLAGS)),-s)\n"
                      "all: quiet\nelse\nall: normal\nendif\n"
                      "quiet normal:\n\t@:\n")
        self.run_tool("--ninja", "-j8", "all",
                      env={**os.environ, "MAKEFLAGS": "-j8"})
        output = self.run_tool("--ninja", "-j8", "all",
                               env={**os.environ, "MAKEFLAGS": ""}).stdout
        self.assertIn("No need to regenerate ninja file", output)
        output = self.run_tool("--ninja", "-j8", "all",
                               env={**os.environ, "MAKEFLAGS": "-s"}).stdout
        self.assertNotIn("No need to regenerate ninja file", output)

    def test_inherited_job_count_changes_observed_makeflags(self):
        self.makefile("ifeq ($(filter -j2,$(MAKEFLAGS)),-j2)\n"
                      "VALUE := two\nelse\nVALUE := other\nendif\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(VALUE)' > result\n")
        for jobs, expected in ((2, "two"), (3, "other")):
            self.run_tool("--ninja", "all", env={**os.environ, "MAKEFLAGS": f"-j{jobs}"})
            self.assertEqual((self.root / "result").read_text(), expected)

    def test_native_find_missing_parents_symlinks_and_diagnostics(self):
        self.makefile("FOUND := $(shell if [ -d absent ]; then find absent -name '*.src'; fi)\n"
                      "LINKED := $(shell find -L links -name '*.src')\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(FOUND)|$(LINKED)' > result\n")
        (self.root / "links").mkdir()
        (self.root / "one").mkdir()
        (self.root / "two").mkdir()
        (self.root / "one/first.src").write_text("one")
        (self.root / "two/second.src").write_text("two")
        (self.root / "links/target").symlink_to("../one")
        for change in range(3):
            if change == 1:
                (self.root / "absent").mkdir()
                (self.root / "absent/created.src").write_text("created")
                (self.root / "links/target").unlink()
                (self.root / "links/target").symlink_to("../two")
            elif change == 2:
                (self.root / "absent/created.src").unlink()
                (self.root / "absent").rmdir()
            expected = None
            for profile in ("off", "features", "features"):
                self.run_tool("--ninja", "--use-find-emulator", *graph_flags(profile))
                value = (self.root / "result").read_text()
                if expected is None:
                    expected = value
                self.assertEqual(value, expected)
        self.makefile("FOUND := $(shell find missing -name '*.src')\n"
                      ".PHONY: all\nall:\n\t@:\n")
        for _ in range(3):
            result = self.run_tool("--ninja", "--use-find-emulator", *ALL_FEATURES)
            self.assertEqual(result.stdout.count("FindEmulator: find:"), 1, result.stdout)

    def test_recipe_metadata_epochs_reuse_pure_checks_and_invalidate_commands(self):
        self.makefile(".NOTPARALLEL:\n.PHONY: all FORCE mutate\n"
                      "all: first warm mutate second\n"
                      "first warm: seed FORCE\n"
                      "\t@$(if $(filter seed,$?),cp seed $@,:)\n"
                      "mutate: first warm\n"
                      "\t@printf new > seed; printf x >>effects\n"
                      "second: seed mutate FORCE\n"
                      "\t@$(if $(filter seed,$?),cp seed $@,:)\n")
        for profile in ("off", "default", "features"):
            old = time.time_ns() - 30_000_000_000
            (self.root / "seed").write_text("old")
            os.utime(self.root / "seed", ns=(old, old))
            for name in ("first", "warm", "second"):
                (self.root / name).write_text("settled")
                os.utime(self.root / name, ns=(old + 10_000_000_000,
                                              old + 10_000_000_000))
            (self.root / "effects").write_text("")
            result = self.run_tool(*graph_flags(profile), "--kati-stats", "-j8")
            self.assertEqual((self.root / "second").read_text(), "new")
            self.assertEqual((self.root / "first").read_text(), "settled")
            self.assertEqual((self.root / "warm").read_text(), "settled")
            self.assertEqual((self.root / "effects").read_text(), "x")
            if profile != "off":
                self.assertRegex(result.stdout, r"recipe metadata probes: [1-9]\d* hits")

    def test_metadata_regions_overlapping_effects_use_ordinary_probes(self):
        self.makefile(".PHONY: all busy finish\nall: busy finish\n"
                      "busy:\n\t@printf new > input; touch ready; "
                      "while [ ! -f finished ]; do sleep .01; done\n"
                      "ready:\n\t@while [ ! -f ready ]; do sleep .01; done\n"
                      "check: ready input\n\t@printf '%s' '$(filter input,$?)' > seen\n"
                      "finish: check\n\t@touch finished\n")
        for enabled in (False, True):
            for name in ("ready", "finished", "seen"):
                (self.root / name).unlink(missing_ok=True)
            old = time.time_ns() - 30_000_000_000
            (self.root / "input").write_text("initial")
            os.utime(self.root / "input", ns=(old, old))
            (self.root / "check").write_text("settled")
            os.utime(self.root / "check", ns=(old + 10_000_000_000,
                                             old + 10_000_000_000))
            options = [] if enabled else ["--internal-disable-graph-optimization=evaluation"]
            result = self.run_tool("-j2", "--kati-stats", *options)
            self.assertEqual((self.root / "input").read_text(), "new")
            self.assertEqual((self.root / "seen").read_text(), "input")
            if enabled:
                self.assertRegex(result.stdout, r"recipe metadata expansion bypasses: [1-9]\d*")

    def test_shell_effects_execute_once_on_invalidation(self):
        (self.root / "value").write_text("one")
        self.makefile("VALUE := $(shell printf x >> effects; cat value)\n"
                      ".PHONY: all\nall:\n\t@printf '%s' '$(sort $(VALUE))' > result\n")
        effects = 0
        for profile in ("default", "features"):
            for value in ("one", "two", "two"):
                (self.root / "value").write_text(value)
                self.run_tool("--ninja", *graph_flags(profile))
                effects += 1
                self.assertEqual((self.root / "effects").read_text(), "x" * effects)
                self.assertEqual((self.root / "result").read_text(), value)

    def test_file_reads_track_preserved_timestamps_and_empty_content(self):
        value = self.root / "value"
        value.write_text("one")
        self.makefile("VALUE := $(file <value)\n.PHONY: all\nall:\n"
                      "\t@printf '%s' '$(VALUE)' > result\n")
        for content in ("one", "two", ""):
            before = value.stat()
            value.write_text(content)
            os.utime(value, ns=(before.st_atime_ns, before.st_mtime_ns))
            self.run_tool("--ninja")
            self.assertEqual((self.root / "result").read_text(), content)

    def test_content_replay_separates_payload_and_freshness(self):
        value = self.root / "value"
        freshness = self.root / "fresh.in"
        value.write_text("one\n")
        freshness.write_text("input")
        self.makefile("include config.mk\n"
                      "VALUE := $(file <value)\n"
                      ".PHONY: all show\nall: show fresh.out\n"
                      "show:\n\t@printf '%s' '$(VALUE)' > result\n"
                      "fresh.out: fresh.in\n"
                      "\t@printf '%s\\n' '$?' >> actions; cp $< $@\n")
        observations = self.root / "content-statistics.jsonl"
        options = (*ALL_FEATURES, "--regen-debug",
                   f"--stats-json={observations}", "-j1", "all")

        def build(step):
            observations.unlink(missing_ok=True)
            (self.root / "config.mk").write_text(f"UNUSED := {step}\n")
            self.run_tool("--ninja", *options)
            rows = [json.loads(line)["counters"]
                    for line in observations.read_text().splitlines()]
            return {key: sum(row.get(key, 0) for row in rows)
                    for key in {key for row in rows for key in row}}

        for step in range(3):
            current = build(step)
        self.assertGreater(current.get("capsule.content.external_reads", 0), 0,
                           current)
        self.assertEqual((self.root / "actions").read_text(), "fresh.in\n")
        before = value.stat()
        os.utime(value, ns=(before.st_atime_ns, before.st_mtime_ns + 1_000_000))
        target = (self.root / "fresh.out").stat().st_mtime_ns
        os.utime(freshness, ns=(target + 1_000_000, target + 1_000_000))
        build(3)
        self.assertEqual((self.root / "result").read_text(), "one")
        self.assertEqual((self.root / "actions").read_text(), "fresh.in\n" * 2)

        before = value.stat()
        value.write_text("two\n")
        os.utime(value, ns=(before.st_atime_ns, before.st_mtime_ns))
        # Move the prerequisite into the past before the content-only step.
        os.utime(freshness, ns=(target - 1_000_000, target - 1_000_000))
        build(4)
        self.assertEqual((self.root / "result").read_text(), "two")
        self.assertEqual((self.root / "actions").read_text(), "fresh.in\n" * 2)
        (self.root / "result").unlink()
        self.run_tool("--internal-graph-optimizations=off", "-j1", "all")
        self.assertEqual((self.root / "result").read_text(), "two")
        self.assertEqual((self.root / "actions").read_text(), "fresh.in\n" * 2)

    def test_reuse_dynamic_recipe_after_quiet_include_pass(self):
        self.makefile("include config.mk\nconfig.mk: | marker\nmarker:\n"
                      "selected = message\nmessage = $(MODE)-$(EXTERNAL)\n"
                      "all: out\nout: seed\n\t@echo $(call $(selected)) > $@\n")
        (self.root / "config.mk").write_text("MODE := initial\n")
        (self.root / "seed").touch()

        def build(label, reuse):
            run = self.run_tool("--ninja", "all", env=dict(os.environ, EXTERNAL=label))
            self.assertEqual("No need to regenerate" in run.stdout, reuse)
            self.assertEqual((self.root / "out").read_text(), "initial-" + label + "\n")

        build("one", False)
        build("one", True)
        (self.root / "marker").touch()
        build("one", False)
        build("two", False)
        build("two", True)
        (self.root / "out").unlink()
        build("two", True)

    def test_bootstrap_empty_recipe_rechecks_missing_input(self):
        self.makefile("-include generated.mk\n"
                      "generated.mk: | marker\n"
                      "\t@$(if $(wildcard seed),cp seed $@)\n"
                      "marker:\nall:\n\t@echo '$(MODE)' > output\n")
        self.run_tool("--ninja", "all")
        self.assertFalse((self.root / "generated.mk").exists())
        self.assertIn("No need to regenerate", self.run_tool("--ninja", "all").stdout)
        (self.root / "seed").write_text("MODE := created\n")
        self.assertNotIn("No need to regenerate", self.run_tool("--ninja", "all").stdout)
        self.assertEqual((self.root / "output").read_text(), "created\n")

    def test_reuse_refreshed_include_checks_order_and_contents(self):
        self.makefile("include config.mk\nconfig.mk: generated helper\n"
                      "\t@cp generated $@; echo made >> calls\n"
                      "generated: | marker\n\t@echo 'MODE := regenerated' > $@\n"
                      "helper: source\n\t@touch $@\n"
                      "marker:\nall:\n\t@echo $(MODE) > output\n")
        seed, config = self.root / "generated", self.root / "config.mk"
        for f in [seed, config]:
            f.write_text("MODE := initial\n")
        for name in ("source", "helper"):
            (self.root / name).touch()
            os.utime(self.root / name, (90, 90))
        os.utime(seed, (100, 100))
        os.utime(config, (200, 200))
        self.run_tool("--ninja", "all")
        os.utime(seed, (300, 300))
        os.utime(config, (400, 400))
        self.assertIn("No need to regenerate", self.run_tool("--ninja", "all").stdout)
        os.utime(seed, ns=(400000000001,) * 2)
        self.assertNotIn("No need to regenerate", self.run_tool("--ninja", "all").stdout)
        self.assertEqual((self.root / "calls").read_text(), "made\n")
        config.write_text("MODE := changed\n")
        self.run_tool("--ninja", "all")
        self.assertEqual((self.root / "output").read_text(), "changed\n")
        seed.unlink()
        self.run_tool("--ninja", "all")
        self.assertEqual((self.root / "output").read_text(), "regenerated\n")

    def test_explicit_generated_include_certificate_invalidates(self):
        (self.root / "seed").write_text("MODE := one\n")
        self.makefile("include config.mk\n.PHONY: all\nall: result\n"
                      "config.mk: seed\n\t@cp seed config.mk\nresult: config.mk\n"
                      "\t@printf '%s' '$(MODE)' > result\n")
        self.run_tool("--ninja")
        self.run_tool("--ninja")
        graph = self.root / ".openmktr/ninja/build.ninja"
        before = graph.stat().st_mtime_ns
        self.run_tool("--ninja")
        self.assertEqual(before, graph.stat().st_mtime_ns)
        original = (self.root / "seed").stat()
        (self.root / "seed").write_text("MODE := two\n")
        os.utime(self.root / "seed", ns=(original.st_atime_ns, original.st_mtime_ns))
        # Metadata changes invalidate the certificate even with a preserved mtime;
        # ordinary Make freshness still determines whether the include is remade.
        self.run_tool("--ninja")
        self.assertNotEqual(before, graph.stat().st_mtime_ns)
        os.utime(self.root / "seed", None)
        self.run_tool("--ninja")
        self.assertEqual((self.root / "result").read_text(), "two")

    def _recursive_fanout(self, count=8):
        names = [f"pkg{i}" for i in range(count)]
        for name in names:
            child = self.root / name
            child.mkdir()
            (child / "input").write_text(name)
            (child / "Makefile").write_text(
                ".PHONY: all\nall: output\noutput: input\n"
                "\t@printf '%s' '$(LABEL):$(MAKELEVEL):' > output && cat input >> output\n")
        self.makefile("export LABEL := ok\n.PHONY: all " + " ".join(names) +
                      "\nall: " + " ".join(names) + "\n" +
                      "".join(f"{name}:\n\t@$(MAKE) -C {name} all\n" for name in names))
        return self.root / ".openmktr/ninja/build.ninja"

    def test_default_recursive_import_learns_only_successful_fanout(self):
        graph = self._recursive_fanout()
        source = self.root / "pkg1/input"
        source.unlink()
        result = self.run_tool("--ninja", "-j4", check=False)
        self.assertNotEqual(result.returncode, 0)
        source.write_text("restored")
        for _ in range(3):
            self.run_tool("--ninja", "-j4")
            self.assertNotIn("subninja ", graph.read_text())

        def stamps():
            return [(self.root / f"pkg{i}/output").stat().st_mtime_ns for i in range(8)]

        before_import = stamps()
        self.run_tool("--ninja", "-j4")
        self.assertEqual(graph.read_text().count("subninja "), 8)
        self.assertEqual(stamps(), before_import, "import reran a Direct submake recipe")
        other = self.root / "pkg0/output"
        before = other.stat().st_mtime_ns
        source.write_text("changed")
        self.run_tool("--ninja", "-j4")
        self.assertEqual((source.parent / "output").read_text(), "ok:1:changed")
        self.assertEqual(other.stat().st_mtime_ns, before)
        (source.parent / "Makefile").write_text(
            ".PHONY: all\nall: output\noutput: input\n\t@printf new > output\n")
        (source.parent / "output").unlink()
        self.run_tool("--ninja", "-j4")
        self.assertEqual((source.parent / "output").read_text(), "new")

    def test_forced_import_respects_adoption_policy(self):
        graph = self._recursive_fanout(2)
        out = self.root / "pkg0/output"
        out.write_text("prebuilt")
        args = ("--ninja", "-j4", "--internal-enable-graph-optimization=recursive")
        self.run_tool(*args, "--adopt-current")
        self.assertEqual(graph.read_text().count("subninja "), 2)
        self.assertEqual(out.read_text(), "prebuilt")
        self.run_tool(*args)
        self.assertEqual(graph.read_text().count("subninja "), 2)
        self.assertEqual(out.read_text(), "ok:1:pkg0")

    def test_default_recursive_import_requires_repeated_same_generation(self):
        graph = self._recursive_fanout()
        for _ in range(2):
            self.run_tool("--ninja", "-j4")
        self.run_tool("--ninja", "-j3")
        self.run_tool("--ninja", "-j3")
        self.assertNotIn("subninja ", graph.read_text())
        for _ in range(4):
            self.run_tool("--ninja", "--internal-disable-graph-optimization=recursive")
            self.assertNotIn("subninja ", graph.read_text())

    def test_small_recursive_graph_stays_opaque_unless_requested(self):
        graph = self._recursive_fanout(2)
        for _ in range(4):
            self.run_tool("--ninja")
            self.assertNotIn("subninja ", graph.read_text())
        self.run_tool("--ninja", "--internal-enable-graph-optimization=recursive")
        self.assertEqual(graph.read_text().count("subninja "), 2)

    def test_warm_recursive_fanout_still_checks_child_effects(self):
        graph = self._recursive_fanout()
        for _ in range(3):
            self.run_tool("--ninja", "-j4")
        child = self.root / "pkg7"
        (child / "Makefile").write_text("$(file >>effects,once)\nall:\n\t@:\n")
        self.run_tool("--ninja", "-j4")
        self.assertNotIn("subninja ", graph.read_text())
        self.assertEqual((child / "effects").read_text().splitlines(), ["once"])

    def test_recursive_import_preserves_exports_and_working_directory(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text(".PHONY: all\nall: output\noutput: input\n"
                                        "\t@printf '%s' '$(LABEL):$(MAKELEVEL)' > output\n")
        (child / "input").write_text("input")
        self.makefile("export LABEL := inherited\n.PHONY: all child\nall: child\n"
                      "child:\n\t@$(MAKE) -C child all\n")
        result = self.run_tool("--ninja", *ALL_FEATURES, "--kati-stats", "-j8")
        self.assertIn("imported child graph:", result.stdout)
        self.assertIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        self.assertEqual((child / "output").read_text(), "inherited:1")
        before = (child / "output").stat().st_mtime_ns
        graph_before = (self.root / ".openmktr/ninja/build.ninja").stat().st_mtime_ns
        self.run_tool("--ninja", *ALL_FEATURES, "--kati-stats", "-j8")
        self.assertEqual(before, (child / "output").stat().st_mtime_ns)
        self.assertEqual(graph_before, (self.root / ".openmktr/ninja/build.ninja").stat().st_mtime_ns)
        (child / "Makefile").write_text((child / "Makefile").read_text().replace("inherited", "different").replace("$(LABEL):", "changed:"))
        self.run_tool("--ninja", *ALL_FEATURES, "--kati-stats", "-j8")
        # Make-style existing-output guards remain in effect; deleting the
        # output must execute the updated imported recipe.
        (child / "output").unlink()
        self.run_tool("--ninja", *ALL_FEATURES, "--kati-stats", "-j8")
        self.assertEqual((child / "output").read_text(), "changed:1")

    def test_recursive_effectful_child_falls_back_without_discovery_effects(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text("$(file >>effects,once)\nall:\n\t@printf done > output\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        self.run_tool("--ninja", *ALL_FEATURES)
        self.assertEqual((child / "effects").read_text().splitlines(), ["once"])
        self.assertNotIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        self.makefile("export LABEL = $(shell pwd)\n.PHONY: all\nall: ready\n"
                      "\t@$(MAKE) -C child all\nready:\n\t@touch ready\n")
        (child / "Makefile").write_text("all: captured\ncaptured:\n"
                                        "\t@printf '%s' '$(LABEL)' > captured\n")
        self.run_tool("--ninja", *ALL_FEATURES)
        self.assertNotIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        self.assertEqual((child / "captured").read_text(), str(self.root))

    def test_mixed_recursive_children_keep_the_shared_budget_and_effects(self):
        self.makefile(".PHONY: all a b\nall: a b\na:\n\t@$(MAKE) -C a all\n"
                      "b:\n\t@$(MAKE) -C b all\n")
        for name in ("a", "b"):
            (self.root / name).mkdir()
        (self.root / "a/Makefile").write_text("all: output\noutput:\n\t@printf a > output\n")
        (self.root / "b/Makefile").write_text("$(file >>effects,once)\n"
                                              "all: output\noutput:\n\t@printf b > output\n")
        for index, jobs in enumerate((1, 8, 16), 1):
            self.run_tool("--emit-ninja=.", *ALL_FEATURES, f"-j{jobs}")
            self.assertNotIn("subninja ", (self.root / "build.ninja").read_text())
            self.assertEqual((self.root / "b/effects").read_text() if index > 1 else "",
                             "once\n" * (index - 1))
            subprocess.run(["sh", "ninja.sh", f"-j{jobs}"], cwd=self.root, check=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
            self.assertEqual((self.root / "a/output").read_text(), "a")
            self.assertEqual((self.root / "b/output").read_text(), "b")
            self.assertEqual((self.root / "b/effects").read_text(), "once\n" * index)
        (self.root / "a/Makefile").write_text(".NOTPARALLEL:\nall: output\n"
                                              "output:\n\t@printf a > output\n")
        (self.root / "b/Makefile").write_text("all: output\noutput:\n\t@printf b > output\n")
        self.run_tool("--ninja", *ALL_FEATURES, "-j16")
        self.assertNotIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())

    def test_recursive_import_propagates_feature_ablations(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text("all: output\noutput:\n\t@printf done > output\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        self.run_tool("--ninja", *ALL_FEATURES,
                      "--internal-disable-graph-optimization=compact")
        self.assertIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        graphs = list({path.resolve() for path in (self.root / ".openmktr/ninja/.imports").rglob("build.ninja")})
        self.assertEqual(len(graphs), 1)
        self.assertNotIn("omktr_command", graphs[0].read_text())

    def test_recursive_discovery_does_not_duplicate_diagnostics(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text("all: output\noutput:\n\t@printf old > output\n"
                                        "output:\n\t@printf new > output\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        result = self.run_tool("--ninja", *ALL_FEATURES)
        self.assertEqual(result.stdout.count("warning: overriding commands"), 1)
        self.assertNotIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        self.assertEqual((child / "output").read_text(), "new")

    def test_recursive_import_retains_depfile_pool_and_wait_boundaries(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text("all: output\noutput:\n\t@printf done > output\n")
        for declaration, extra in (("all: .KATI_DEPFILE := child.d\n", []),
                                   ("all: .KATI_NINJA_POOL := console\n", []),
                                   ("all: MAKEFLAGS := -j2\n", []),
                                   ("all: MAKEFLAGS := -n\n", []),
                                   ("all: first .WAIT second\nfirst second:\n\t@:\n", [])):
            self.makefile(".PHONY: all first second\nall:\n\t@$(MAKE) -C child all\n" + declaration)
            self.run_tool("--emit-ninja=.", *ALL_FEATURES, "-j8", *extra)
            self.assertNotIn("subninja ", (self.root / "build.ninja").read_text())
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        for declaration in (".PRECIOUS: output\n", ".IGNORE: output\n"):
            (child / "Makefile").write_text("all: output\n" + declaration +
                                            "output:\n\t@printf done > output\n")
            self.run_tool("--emit-ninja=.", *ALL_FEATURES)
            self.assertNotIn("subninja ", (self.root / "build.ninja").read_text())

    def test_recursive_import_rejects_shared_output_ownership(self):
        self.makefile(".PHONY: all a b\nall: a b\na:\n\t@$(MAKE) -C a all\n"
                      "b:\n\t@$(MAKE) -C b all\n")
        for name in ("a", "b"):
            child = self.root / name
            child.mkdir()
            (child / "Makefile").write_text(".PHONY: all\nall: ../shared\n"
                                            "../shared:\n\t@printf result > ../shared\n")
        self.run_tool("--emit-ninja=.", *ALL_FEATURES)
        self.assertNotIn("subninja ", (self.root / "build.ninja").read_text())
        self.assertFalse((self.root / "shared").exists())
        subprocess.run(["sh", "ninja.sh", "-j8"], cwd=self.root, check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual((self.root / "shared").read_text(), "result")

    def test_imported_children_wait_for_parent_prerequisites(self):
        self.makefile(".PHONY: all child\nall: child\nchild: ready\n"
                      "\t@$(MAKE) -C child all\nready:\n\t@printf ready > ready\n")
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text(".PHONY: all\nall: output\noutput:\n"
                                        "\t@test -f ../ready && printf done > output\n")
        for jobs in (1, 8, 16):
            self.run_tool("--ninja", *ALL_FEATURES, f"-j{jobs}")
            self.assertEqual((child / "output").read_text(), "done")
            (self.root / "ready").unlink()
            (child / "output").unlink()

    def test_recursive_import_rejects_ambiguous_output_aliases(self):
        (self.root / "alias").symlink_to(".", target_is_directory=True)
        self.makefile(".PHONY: all a b\nall: a b\na:\n\t@$(MAKE) -C a all\n"
                      "b:\n\t@$(MAKE) -C b all\n")
        for name, output in (("a", "../shared"), ("b", "../alias/shared")):
            child = self.root / name
            child.mkdir()
            (child / "Makefile").write_text(f"all: {output}\n{output}:\n\t@printf value > {output}\n")
        self.run_tool("--emit-ninja=.", *ALL_FEATURES)
        self.assertNotIn("subninja ", (self.root / "build.ninja").read_text())
        self.assertFalse((self.root / "shared").exists())

    def test_imported_recipe_failure_cleans_output(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text(".DELETE_ON_ERROR:\nall: output\noutput:\n"
                                        "\t@printf partial > output; exit 7\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        failed = self.run_tool("--ninja", *ALL_FEATURES, "-j8", check=False)
        self.assertNotEqual(failed.returncode, 0)
        self.assertIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
        self.assertFalse((child / "output").exists())

    def test_imported_recipe_interruption_cleans_output_and_releases_budget(self):
        child = self.root / "child"
        child.mkdir()
        (child / "Makefile").write_text("all: output\noutput:\n"
                                        "\t@printf partial > output; touch ready; sleep 30\n")
        self.makefile(".PHONY: all\nall:\n\t@$(MAKE) -C child all\n")
        command = [str(BINARY), "--ninja", *ALL_FEATURES, "-j16"]
        process = subprocess.Popen(command, cwd=self.root, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 10
            while not (child / "ready").exists() and process.poll() is None:
                if time.monotonic() > deadline:
                    self.fail("imported recipe did not start")
                time.sleep(0.01)
            process.send_signal(signal.SIGINT)
            process.communicate(timeout=10)
            self.assertNotEqual(process.returncode, 0)
            self.assertIn("subninja ", (self.root / ".openmktr/ninja/build.ninja").read_text())
            self.assertFalse((child / "output").exists())
            (child / "Makefile").write_text("all: output\noutput:\n\t@printf recovered > output\n")
            self.run_tool(*command[1:])
            self.assertEqual((child / "output").read_text(), "recovered")
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=10)

    def test_include_proof_corruption_is_a_cache_miss(self):
        (self.root / "seed").write_text("MODE := one\n")
        self.makefile("include config.mk\nall: config.mk\nconfig.mk: seed\n\t@cp seed config.mk\n")
        self.run_tool("--ninja")
        self.run_tool("--ninja")
        proof = self.root / ".openmktr/ninja/.kati_stamp.includes"
        self.assertTrue(proof.exists())
        proof.write_bytes(b"corrupt")
        self.run_tool("--ninja")
        self.assertNotEqual(proof.read_bytes(), b"corrupt")

    def test_monitor_lifecycle_and_changed_input(self):
        self.addCleanup(lambda: self.run_tool("--monitor", "stop", check=False))
        self.makefile("all: output\noutput: input\n\t@cp input output\n")
        (self.root / "input").write_text("one")
        self.assertIn("ready", self.run_tool("--monitor", "start").stdout)
        self.assertIn("ready", self.run_tool("--monitor", "status").stdout)
        self.run_tool("--ninja", *ALL_FEATURES)
        self.run_tool("--ninja", *ALL_FEATURES, "--regen-debug")
        (self.root / "input").write_text("two")
        self.run_tool("--ninja", *ALL_FEATURES)
        self.assertEqual((self.root / "output").read_text(), "two")
        self.run_tool("--monitor", "stop")
        self.assertNotEqual(self.run_tool("--monitor", "status", check=False).returncode, 0)
        self.run_tool("--ninja", *ALL_FEATURES)

    def test_corrupt_evaluation_records_fall_back_to_ordinary_evaluation(self):
        self.makefile("VALUE := $(sort z b a z)\nall:\n\t@printf '$(VALUE)' > result\n")
        for damaged in (b"corrupt", b"OMKTR_GRAPH0", b"OMKTR_GRAPH1" + b"\xff" * 32):
            self.run_tool("--emit-ninja=.", "--no-cache", *ALL_FEATURES)
            cache = self.root / ".kati_stamp.evaluation"
            self.assertTrue(cache.is_file())
            cache.write_bytes(damaged)
            self.run_tool("--emit-ninja=.", "--no-cache", *ALL_FEATURES)
            self.assertNotEqual(cache.read_bytes(), damaged)
            subprocess.run(["sh", "ninja.sh"], cwd=self.root, check=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            self.assertEqual((self.root / "result").read_text(), "a b z")

    def test_missing_native_read_does_not_hide_a_later_path_error(self):
        for profile in ("off", "default", "features"):
            for force_evaluation in (False, True):
                slot = self.root / "slot"
                if slot.exists():
                    slot.unlink()
                self.makefile("VALUE := $(file <slot/value)\n" +
                              ("$(file >>effects,x)\n" if force_evaluation else "") +
                              ".PHONY: all\nall:\n\t@printf '%s' '$(VALUE)' > result\n")
                self.run_tool("--ninja", *graph_flags(profile))
                slot.write_text("not a directory")
                ordinary = self.run_tool("--internal-graph-optimizations=off", check=False)
                cached = self.run_tool("--ninja", *graph_flags(profile), check=False)
                self.assertEqual(cached.returncode, ordinary.returncode)
                self.assertNotEqual(cached.returncode, 0)
                self.assertIn("*** open failed", cached.stdout)

    def test_large_literal_glob_batch_preserves_order_and_effects(self):
        names = " ".join(f"f{i}" for i in range(3000))
        self.makefile(
            f"files := $(wildcard {names} *.key)\n"
            "seen := $(shell echo '$(files)' >> seen)\n"
            ".PHONY: all\nall:\n\t@printf '%s' '$(files)' > result\n")
        (self.root / "f2999").touch()
        (self.root / "x.key").touch()
        expected = []
        for change, value in [(None, "f2999 x.key"), (None, "f2999 x.key"),
                              ("add", "f0 f2999 x.key"), ("remove", "f0 x.key"),
                              ("pattern", "f0")]:
            if change == "add":
                (self.root / "f0").touch()
            elif change == "remove":
                (self.root / "f2999").unlink()
            elif change == "pattern":
                (self.root / "x.key").unlink()
            self.run_tool("--ninja", "-j4")
            expected.append(value)
            self.assertEqual((self.root / "result").read_text(), value)
            self.assertEqual((self.root / "seen").read_text().splitlines(), expected)

    def test_stamp_replaced_during_validation_is_not_refreshed(self):
        self.makefile("VALUE := $(shell python3 observe.py)\nall:\n\t@:\n")
        (self.root / "observe.py").write_text(
            "from pathlib import Path\n"
            "with open('calls', 'a') as f: print('x', file=f)\n"
            "if Path('replace').exists():\n"
            "    stamp = Path('.kati_stamp').resolve()\n"
            "    new = stamp.with_name('replacement')\n"
            "    new.write_bytes(stamp.read_bytes())\n"
            "    new.replace(stamp)\n")
        command = ("--emit-ninja=.",)
        self.run_tool(*command)
        self.assertIn("No need to regenerate", self.run_tool(*command).stdout)
        (self.root / "replace").touch()
        self.assertNotIn("No need to regenerate", self.run_tool(*command).stdout)
        self.assertEqual((self.root / "calls").read_text(), "x\nx\nx\n")

    def test_stamp_integrity_rejects_flag_corruption_and_tampered_graphs(self):
        self.makefile("$(file >>effects,x)\n.PHONY: all\nall:\n\t@printf correct > result\n")
        self.run_tool("--ninja")
        stamp = self.root / ".openmktr/ninja/.kati_stamp"
        original = stamp.read_bytes()
        damaged = bytearray(original)
        damaged[12:16] = bytes(4)
        stamp.write_bytes(damaged)
        self.run_tool("--ninja")
        self.assertEqual((self.root / "effects").read_text(), "x\nx\n")
        self.assertNotEqual(stamp.read_bytes(), damaged)
        self.makefile(".PHONY: all\nall:\n\t@printf correct > result\n")
        self.run_tool("--ninja")
        graph = self.root / ".openmktr/ninja/build.ninja"
        graph.write_text(graph.read_text().replace("printf correct", "printf wrong"))
        self.run_tool("--ninja")
        self.assertEqual((self.root / "result").read_text(), "correct")
        dumped = self.run_tool("--internal-dump-stamp", "--files", str(stamp))
        self.assertIn("Makefile", dumped.stdout)
        self.assertNotIn(".openmktr/ninja/build.ninja", dumped.stdout)
        # The mutable checkpoint is deliberately excluded from the structural
        # seal; an ordinary no-op refresh must retain a valid stamp.
        self.run_tool("--ninja")
        self.run_tool("--internal-dump-stamp", "--files", str(stamp))

    def test_nonregular_cache_files_are_nonblocking_misses(self):
        self.makefile("VALUE := $(sort c b a)\n.PHONY: all\nall:\n"
                      "\t@printf '%s' '$(VALUE)' > result\n")
        self.run_tool("--emit-ninja=.", "--no-cache", *ALL_FEATURES)
        cache = self.root / ".kati_stamp.evaluation"
        cache.unlink()
        os.mkfifo(cache)
        subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", *ALL_FEATURES],
                       cwd=self.root, check=True, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=5)
        self.assertTrue(cache.is_file())
        self.run_tool("--ninja")
        stamp = self.root / ".openmktr/ninja/.kati_stamp"
        stamp.unlink()
        os.mkfifo(stamp)
        subprocess.run([str(BINARY), "--ninja"], cwd=self.root, check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=5)
        self.assertTrue(stamp.is_file())
        self.assertEqual((self.root / "result").read_text(), "a b c")
        stamp.unlink()
        stamp.mkdir()
        (stamp / "sentinel").write_text("preserved")
        self.run_tool("--ninja")
        self.assertEqual((stamp / "sentinel").read_text(), "preserved")
        (stamp / "sentinel").unlink()
        stamp.rmdir()
        sentinel = self.root / "sentinel"
        sentinel.write_text("preserved")
        stamp.symlink_to(sentinel)
        self.run_tool("--ninja")
        self.assertEqual(sentinel.read_text(), "preserved")
        self.assertNotEqual(stamp.resolve(), sentinel)
        self.assertIn(".omktr-generations", str(stamp.resolve()))

    def test_monitor_tracks_include_rename_delete_recreate_and_symlinks(self):
        if not Path("/dev/shm").is_dir():
            self.skipTest("Linux tmpfs unavailable")
        with tempfile.TemporaryDirectory(prefix="omktr-monitor-paths-", dir="/dev/shm") as temp:
            original_root, self.root = self.root, Path(temp)
            try:
                self.makefile("-include config/value.mk\nVALUE ?= absent\n"
                              ".PHONY: all\nall:\n\t@printf '$(VALUE)' > result\n")
                directory = self.root / "config"
                directory.mkdir()
                include = directory / "value.mk"
                include.write_text("VALUE := one\n")
                self.run_tool("--monitor", "start")

                def check(value):
                    self.run_tool("--ninja", *ALL_FEATURES)
                    self.assertEqual((self.root / "result").read_text(), value)

                check("one")
                include.rename(directory / "previous.mk")
                include.write_text("VALUE := two\n")
                check("two")
                include.unlink()
                check("absent")
                include.write_text("VALUE := three\n")
                check("three")
                for value in ("four", "five"):
                    target = self.root / (value + ".mk")
                    target.write_text(f"VALUE := {value}\n")
                    include.unlink()
                    include.symlink_to(target)
                    check(value)
                directory.rename(self.root / "previous-directory")
                directory.mkdir()
                include.write_text("VALUE := six\n")
                check("six")
            finally:
                self.run_tool("--monitor", "stop", check=False)
                self.root = original_root

    def test_monitor_checkpoints_cover_validation_and_restart(self):
        # tmpfs exercises monitor acceleration even when the container's normal
        # temporary directory uses an unsupported overlay filesystem.
        if not Path("/dev/shm").is_dir():
            self.skipTest("Linux tmpfs unavailable")
        with tempfile.TemporaryDirectory(prefix="omktr-checkpoint-", dir="/dev/shm") as temp:
            original_root, self.root = self.root, Path(temp)
            try:
                self.makefile("all:\n\t@:\n")
                self.run_tool("--monitor", "start")

                def request(payload):
                    with socket.socket(socket.AF_UNIX) as client:
                        client.settimeout(5)
                        client.connect(str(self.root / ".openmktr/monitor.sock"))
                        client.sendall(struct.pack("=I", len(payload)) + payload)

                        def receive(length):
                            result = b""
                            while len(result) < length:
                                part = client.recv(length - len(result))
                                if not part:
                                    raise AssertionError("incomplete monitor response")
                                result += part
                            return result

                        return receive(struct.unpack("=I", receive(4))[0])

                path = b"Makefile"
                snapshot = request(struct.pack("<Q", len(path)) + path)
                length = struct.unpack("<Q", snapshot[:8])[0]
                self.assertEqual(snapshot[8:8 + length], b"snapshot2")
                snapshot = snapshot[8 + length:]
                length = struct.unpack("<Q", snapshot[:8])[0]
                checkpoint = b"checkpoint:" + snapshot[8:8 + length]
                self.assertEqual(request(checkpoint), b"stable")
                (self.root / "new-directory").mkdir()
                self.assertEqual(request(checkpoint), b"fallback")
                self.run_tool("--monitor", "stop")
                self.run_tool("--monitor", "start")
                self.assertEqual(request(checkpoint), b"fallback")
            finally:
                self.run_tool("--monitor", "stop", check=False)
                self.root = original_root

    def test_ninja_fifo_creation_reports_errors_and_preserves_collisions(self):
        self.makefile(".PHONY: all\nall:\n\t@:\n")
        self.run_tool("--emit-ninja=.", "-j1")
        temporary = self.root / "temporary"
        temporary.mkdir()
        blocked = self.root / "not-a-directory"
        blocked.write_text("keep")
        env = dict(os.environ, TMPDIR=str(blocked), KATI_JOBS="1")
        env.pop("KATI_JOBSERVER_FIFO", None)

        def launch(collide=False):
            def occupy_name():
                if collide:
                    path = temporary / f"kati-jobserver-{os.getpid()}"
                    path.symlink_to("missing-collision-target")
                    (self.root / "fifo-collision").write_text(str(path))
            child = subprocess.Popen(["sh", "./ninja.sh", "-j1"], cwd=self.root,
                                     env=env, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, text=True, start_new_session=True,
                                     preexec_fn=occupy_name)
            try:
                output, _ = child.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(child.pid, signal.SIGKILL)
                output, _ = child.communicate()
                self.fail("FIFO creation did not terminate: " + output)
            return child.returncode, output

        status, output = launch()
        self.assertNotEqual(status, 0)
        self.assertIn("cannot create jobserver FIFO", output)
        self.assertEqual(blocked.read_text(), "keep")
        self.assertEqual(list(temporary.iterdir()), [])
        env["TMPDIR"] = str(temporary)
        status, output = launch(collide=True)
        self.assertEqual(status, 0, output)
        collision = Path((self.root / "fifo-collision").read_text())
        self.assertTrue(collision.is_symlink())
        self.assertEqual(os.readlink(collision), "missing-collision-target")
        self.assertEqual(list(temporary.iterdir()), [collision])

    def test_opaque_recursion_inherits_profiles_and_feature_ablations(self):
        (self.root / "child/grand").mkdir(parents=True)
        self.makefile(".EXPORT_ALL_VARIABLES:\n"
                      "export KATI_GRAPH_SETTINGS := invalid-make-export\n"
                      "all:\n\t@$(MAKE) --kati-stats -C child all\n")
        (self.root / "child/Makefile").write_text(
            ".NOTPARALLEL:\nall:\n\t@$(MAKE) --kati-stats -C grand all\n")
        (self.root / "child/grand/Makefile").write_text(
            "all:\n\t@printf '%s\\n' \"$$KATI_GRAPH_SETTINGS\" "
            "'$(origin KATI_GRAPH_SETTINGS)' '$(MAKE)' > result\n")
        default = ("evaluation=1 includes=1 recursive=0 compact=1 monitor=1 "
                "depfiles=1 full=0 pinned_recipes=0 adaptive_recursive=1 pattern_index=1 resolution=1")
        cases = [
            ([], "v1:default", default),
            (["--internal-graph-optimizations=default"], "v1:default", default),
            (["--internal-graph-optimizations=off"], "v1:off",
             "evaluation=0 includes=0 recursive=0 compact=0 monitor=0 depfiles=0 full=0 pinned_recipes=0 adaptive_recursive=0 pattern_index=0 resolution=0"),
            ([*ALL_FEATURES, "--internal-disable-graph-optimization=evaluation",
              "--internal-disable-graph-optimization=compact"], "v1:default:evaluation:+recursive:compact:+statement_replay:+pinned_recipes",
             "evaluation=0 includes=1 recursive=1 compact=0 monitor=1 depfiles=1 full=1 pinned_recipes=1 adaptive_recursive=0 pattern_index=1 resolution=1"),
            ([*ALL_FEATURES, "--internal-disable-graph-optimization=pattern_index"],
             "v1:default:pattern_index:+recursive:+statement_replay:+pinned_recipes",
             "evaluation=1 includes=1 recursive=1 compact=1 monitor=1 depfiles=1 full=1 pinned_recipes=1 adaptive_recursive=0 pattern_index=0 resolution=1"),
        ]
        cases.append((["--internal-graph-optimizations=default", "--internal-disable-graph-optimization=resolution"],
                      "v1:default:resolution",
                      "evaluation=1 includes=1 recursive=0 compact=1 monitor=1 depfiles=1 full=0 pinned_recipes=0 adaptive_recursive=1 pattern_index=1 resolution=0"))
        cases.append(([*ALL_FEATURES, "--internal-disable-graph-optimization=depfiles"],
                      "v1:default:+recursive:depfiles:+statement_replay:+pinned_recipes",
                      "evaluation=1 includes=1 recursive=1 compact=1 monitor=1 depfiles=0 full=1 pinned_recipes=1 adaptive_recursive=0 pattern_index=1 resolution=1"))
        for jobs in (1, 8, 16):
            for options, transport, settings in cases:
                for ninja in (False, True):
                    with self.subTest(jobs=jobs, options=options, ninja=ninja):
                        arguments = ["--kati-stats", f"-j{jobs}", *options, "all"]
                        if ninja:
                            output = self.run_tool("--emit-ninja=.", *arguments).stdout
                            output += subprocess.run(
                                ["sh", "./ninja.sh", f"-j{jobs}"], cwd=self.root,
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=30, check=True).stdout
                        else:
                            output = self.run_tool(*arguments).stdout
                        observations = [line for line in output.splitlines()
                                        if "graph optimization settings:" in line]
                        self.assertEqual(len(observations), 3, output)
                        self.assertTrue(all(line.endswith(settings + " emission=off recipe_preparation=off") for line in observations), output)
                        self.assertEqual((self.root / "child/grand/result").read_text().splitlines(),
                                         [transport, "undefined", str(BINARY)])

    def test_invalid_inherited_graph_controls_fall_back_and_cli_profile_wins(self):
        self.makefile("all:\n\t@:\n")
        env = dict(os.environ, KATI_GRAPH_SETTINGS="v99:default:unknown")
        output = self.run_tool("--kati-stats", env=env).stdout
        self.assertIn("ignored invalid inherited graph controls", output)
        self.assertIn("evaluation=0 includes=0 recursive=0 compact=0 monitor=0 depfiles=0 full=0", output)
        output = self.run_tool("--kati-stats", "--internal-graph-optimizations=default", *ALL_FEATURES, env=env).stdout
        self.assertIn("evaluation=1 includes=1 recursive=1 compact=1 monitor=1 depfiles=1 full=1", output)

    def test_default_and_individual_feature_precedence(self):
        self.makefile("all:\n\t@:\n")
        def settings(*options):
            output = self.run_tool("--kati-stats", *options).stdout
            return next(line for line in output.splitlines()
                        if "graph optimization settings:" in line)
        default = settings()
        self.assertEqual(default, settings("--internal-graph-optimizations=default"))
        self.assertIn("adaptive_recursive=1", default)
        for feature in ("monitor", "depfiles", "statement_replay", "pinned_recipes", "recursive"):
            enable = "--internal-enable-graph-optimization=" + feature
            disable = "--internal-disable-graph-optimization=" + feature
            key = "full" if feature == "statement_replay" else feature
            with self.subTest(feature=feature):
                self.assertIn(key + "=1", settings(disable, enable, enable))
                self.assertIn(key + "=0", settings(enable, disable))
                self.assertIn(key + "=0", settings("--internal-graph-optimizations=off", enable))
                if feature != "recursive":
                    self.assertIn("adaptive_recursive=1", settings(enable))
        self.assertIn("adaptive_recursive=0", settings("--internal-disable-graph-optimization=recursive"))

    def test_profile_and_ablation_validation(self):
        self.makefile("all:\n\t@:\n")
        for option in ("--internal-graph-optimizations=unknown", "--internal-graph-optimizations=safe",
                       "--internal-graph-optimizations=aggressive", "--internal-enable-graph-optimization=unknown",
                       "--internal-disable-graph-optimization=unknown"):
            self.assertNotEqual(self.run_tool(option, check=False).returncode, 0)
        result = self.run_tool("--ninja", *ALL_FEATURES,
                               "--internal-disable-graph-optimization=compact", "--kati-stats")
        self.assertIn("graph validation and generation time:", result.stdout)
        self.assertIn("Ninja execution time:", result.stdout)
        self.assertNotIn("omktr_command", (self.root / ".openmktr/ninja/build.ninja").read_text())


if __name__ == "__main__":
    unittest.main()

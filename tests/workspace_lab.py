#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Portable workspace experiment controls. Optional tracers and caches stay external."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
TOOL = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()
LAB = ROOT / "tools/workspace_lab.py"
sys.path.insert(0, str(ROOT / "tools"))
import workspace_lab


class Experiments(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="workspace-lab-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.source = self.root / "input"
        self.source.mkdir()
        (self.source / "Makefile").write_text("all: result\nresult: seed\n\t@cat seed >result\n")
        self.seed = self.source / "seed"
        self.seed.write_text("initial\n")

    def command(self, action, *args, expected=0, source=None):
        result = subprocess.run([sys.executable, LAB, action, "--source", source or self.source,
                                 "--omktr", TOOL, *args], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, expected, result.stderr)
        if expected != 2:
            return json.loads(result.stdout)

    def test_content_verification_on_coarse_and_copied_inputs(self):
        state = self.root / "snapshot"
        stamp = 1600000000
        os.utime(self.seed, (stamp, stamp))
        first = self.command("verify", "--state", state, "--record")
        self.assertEqual(first["hashed_bytes"], 8)
        self.assertGreater(first["cpu_ns"], 0)
        self.command("verify", "--state", state, "--record", expected=2)
        copied = shutil.copytree(self.source, self.root / "restored")
        path = copied / "seed"
        path.write_text("initial\n")
        same = self.command("verify", "--state", state, source=copied)
        self.assertEqual(same["unchanged_with_new_mtime"], ["seed"])
        self.assertEqual(same["changed"], [])
        path.write_text("altered\n")
        os.utime(path, (stamp, stamp))
        changed = self.command("verify", "--state", state, expected=1, source=copied)
        self.assertEqual(changed["changed_at_same_mtime"], ["seed"])
        self.assertFalse((copied / "result").exists())
        self.command("verify", "--state", self.source / "snapshot", "--record", expected=2)

    def test_declared_same_timestamp_fixture_exposes_stale_outputs(self):
        state = self.root / "snapshot"
        self.command("verify", "--state", state, "--record")
        for mode in ([], ["--ninja"]):
            tree = shutil.copytree(self.source, self.root / ("managed" if mode else "direct"))
            command = [TOOL, *mode, "all"]
            subprocess.run(command, cwd=tree, check=True, capture_output=True)
            path = tree / "seed"
            stamp = path.stat().st_mtime_ns
            path.write_text("altered\n")
            os.utime(path, ns=(stamp, stamp))
            self.command("verify", "--state", state, source=tree, expected=1)
            subprocess.run(command, cwd=tree, check=True, capture_output=True)
            if (tree / "result").read_text() != "altered\n":
                subprocess.run([TOOL, "-B", "all"], cwd=tree, check=True, capture_output=True)
            self.assertEqual((tree / "result").read_text(), "altered\n")

    def test_local_fd_reads_only(self):
        trace = self.root / "trace"
        (self.root / "trace.1").write_text(
            f'read(3<{self.source}/one>, ""..., 32) = 2\n'
            f'copy_file_range(3<{self.source}/two>, NULL, 1<{self.source}/output>, NULL, 16, 0) = 2\n'
            f'sendfile(1<{self.source}/output>, 3<{self.source}/three>, NULL, 16) = 2\n'
            f'read(3<{self.source}/.openmktr/ninja/build.ninja>, ""..., 32) = 32\n'
            f'read(3<{self.source}/empty>, ""..., 32) = 0\n'
            'read(3</usr/lib/system.so>, ""..., 64) = 4\n')
        self.assertEqual(workspace_lab.observed(trace, self.source), ({"one", "two", "three"}, 0))

    @unittest.skipUnless(os.environ.get("OMKTR_TEST_STRACE"), "optional Linux strace pass")
    def test_audit_read_commands_without_system_noise(self):
        (self.source / "hidden").write_text("other")
        for options in ([], ["--managed"]):
            for listed in (False, True):
                deps = "seed hidden" if listed else "seed"
                (self.source / "Makefile").write_text(f"all: result\nresult: {deps}\n\t@cat seed hidden >result\n")
                run = self.command("audit", "--artifact=result", *options)
                self.assertEqual(run["candidates"], [] if listed else ["hidden"])
                self.assertTrue(run["identical_artifacts"])
                self.assertGreater(run["observed_ns"], 0)
                self.assertFalse((self.source / "result").exists())

    @unittest.skipUnless(Path("/dev/shm").is_dir(), "Linux tmpfs required")
    def test_bounded_edit_loop_and_recovery(self):
        (self.source / "Makefile").write_text(
            "all: result\n-include cfg\nresult: seed $(wildcard cfg)\n"
            "\t@echo $(A) $(LAB_VALUE) >result; cat seed >>result\n")
        (self.source / "cfg").write_text("A=first\n")
        edits = [{}, {}, {"write": {"seed": "change", "cfg": "A=second\n"}, "event": "overflow"},
                 {"event": "loss", "delete": ["cfg"], "environment": {"LAB_VALUE": "new"},
                  "write": {"seed": "second"}}, {"event": "restart"},
                 {"event": "interrupt", "write": {"seed": "third"}}]
        plan = self.root / "edits.json"
        plan.write_text(json.dumps(edits))
        report = self.command("session", "--artifact=result", "--steps", plan, "--temporary=/dev/shm")
        self.assertEqual(len(report["steps"]), len(edits))
        self.assertGreater(report["monitor_lifecycle_ns"], 0)
        self.assertTrue(report["identical_artifacts"])
        self.assertIn("monitored_interrupted_exit", report["steps"][-1])
        self.assertEqual(self.seed.read_text(), "initial\n")
        self.assertFalse((self.source / "result").exists())

    def test_paths_and_steps_are_scoped_to_the_temporary_tree(self):
        with self.assertRaises(ValueError):
            workspace_lab.resolve_file(self.root, "/etc/a")
        with self.assertRaises(ValueError):
            workspace_lab.resolve_file(self.root, "../elsewhere")
        (self.root / "escape").symlink_to(self.root.parent)
        with self.assertRaises(ValueError):
            workspace_lab.resolve_file(self.root, "escape/other")
        with self.assertRaises(ValueError):
            workspace_lab.session(self.root, self.source, [], [], [{}]*257)

    @unittest.skipUnless(os.environ.get("OMKTR_TEST_CCACHE"), "optional ccache pass")
    def test_ccache_relocation_and_upgrade(self):
        old = self.root / "old/src"
        old.mkdir(parents=True)
        for name in ("unchanged", "edit"):
            (old / (name + ".cc")).write_text("int x = 1;\n")
        new = shutil.copytree(old, self.root / "new/src")
        (new / "edit.cc").write_text("int x = 2;\n")
        data = json.loads(subprocess.check_output(
            [sys.executable, ROOT / "tools/workspace_reuse.py", old.parent, new.parent,
             "--unit=unchanged", "--unit=edit"], timeout=60))
        self.assertTrue(all(x["identical_outputs"] for x in data["trials"].values()))
        self.assertGreater(data["trials"]["same_version"]["cached"]["counters"]["direct_cache_hit"], 0)
        self.assertGreater(data["trials"]["upgrade"]["cached"]["counters"]["cache_miss"], 0)


if __name__ == "__main__":
    unittest.main()

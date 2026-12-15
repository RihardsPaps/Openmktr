#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Check VPATH regeneration proofs and conservative reevaluation."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class VpathKindRegeneration(unittest.TestCase):
    def test_provider_changes_between_file_and_directory(self):
        with tempfile.TemporaryDirectory(prefix="omktr-vpath-kind-") as directory:
            root = Path(directory)
            (root / "src").mkdir()
            provider = root / "src/input"
            provider.write_text("input")
            (root / "Makefile").write_text(
                ".SUFFIXES:\nVPATH = src\n.PHONY: all\n"
                "all: output\noutput: input\n\t@cp $< $@\n")

            def generate(sequence):
                stats = root / f"stats-{sequence}.jsonl"
                result = subprocess.run(
                    [str(BINARY), "--ninja", "--regen", "-j1",
                     f"--stats_json={stats}", "all"], cwd=root, text=True,
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout)
                counters = {}
                for line in stats.read_text().splitlines():
                    counters.update(json.loads(line).get("counters", {}))
                return counters

            generate(1)
            provider.unlink()
            provider.mkdir()
            self.assertGreater(generate(2).get("regen.vpath_proof_refusals", 0), 0)
            provider.rmdir()
            provider.write_text("input")
            self.assertGreater(generate(3).get("regen.vpath_proof_refusals", 0), 0)

    def test_compact_proof_tracks_earlier_providers_and_links(self):
        with tempfile.TemporaryDirectory(prefix="omktr-vpath-many-") as directory:
            root = Path(directory)
            (root / "early").mkdir()
            (root / "later").mkdir()
            (root / "later/input.src").write_text("late\n")
            # Many short paths fit the same budget when each spelling and
            # namespace is stored once. Keep the long-path overflow case below.
            search = " ".join(f"d{i}" for i in range(100))
            inputs = " ".join(f"p{i}.h" for i in range(400))
            (root / "Makefile").write_text(
                f".SUFFIXES:\nvpath %.h {search}\nvpath %.src early later\n"
                f".PHONY: all probe\nall: probe output\nprobe: {inputs}\n"
                "output: input.src\n\t@cp $< $@\n")

            def run(*command):
                result = subprocess.run(command, cwd=root, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout)

            def generate(changed, first=False):
                stats = root / "stats.jsonl"
                run(str(BINARY), "--ninja", "--regen", "-j1",
                    f"--stats_json={stats}", "all")
                counters = {}
                for line in stats.read_text().splitlines():
                    counters.update(json.loads(line).get("counters", {}))
                stats.unlink()
                self.assertEqual(counters.get("converter.completed_ninja_generations", 0),
                                 int(changed))
                self.assertEqual(counters.get("regen.vpath_proof_publications", 0),
                                 int(changed))
                if not first:
                    self.assertEqual(counters.get("regen.vpath_proof_refusals", 0),
                                     int(changed))
                if not changed:
                    self.assertEqual(counters.get("regen.vpath_proof_validations", 0), 1)
                proof = (root / "build.ninja").resolve().with_name(".kati_stamp.vpath")
                self.assertIn(b"vpath-regen-proof-v2", proof.read_bytes())

            generate(True, first=True)
            generate(False)
            run("ninja", "-f", "build.ninja", "-j1", "output")
            self.assertEqual((root / "output").read_text(), "late\n")
            early = root / "early/input.src"
            early.write_text("early\n")
            os.utime(early, (1, 1))
            generate(True)
            run("ninja", "-f", "build.ninja", "-j1", "output")
            self.assertEqual((root / "output").read_text(), "early\n")
            local = root / "input.src"
            local.symlink_to("later/input.src")
            generate(True)
            generate(False)
            local.unlink()
            local.symlink_to("early/input.src")
            generate(True)
            (root / "d99").mkdir()
            last = root / "d99/p399.h"
            last.write_text("new\n")
            os.utime(last, (1, 1))
            generate(True)

    def test_proof_overflow_keeps_later_live_provider_selection(self):
        with tempfile.TemporaryDirectory(prefix="omktr-vpath-budget-") as directory:
            root = Path(directory)
            (root / "early").mkdir()
            (root / "later").mkdir()
            (root / "later/input.src").write_text("late\n")
            # A separate graph goal issues enough unique negative probes to
            # exhaust the normal proof budget before resolving output.
            search = " ".join(f"missing-{i:03d}-" + "x" * 100 for i in range(120))
            inputs = " ".join(f"probe-{i:03d}.h" for i in range(400))
            (root / "Makefile").write_text(
                f".SUFFIXES:\nvpath %.h {search}\nvpath %.src early later\n"
                f".PHONY: all probe\nall: probe output\nprobe: {inputs}\n"
                "output: input.src\n\t@cp $< $@\n")
            stats = root / "stats.jsonl"

            def run(*command):
                result = subprocess.run(command, cwd=root, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout)
                return result.stdout

            def generate():
                run(str(BINARY), "--ninja", "--regen", "-j1",
                    f"--stats_json={stats}", "all")
                counters = {}
                for line in stats.read_text().splitlines():
                    counters.update(json.loads(line).get("counters", {}))
                self.assertEqual(counters.get("converter.completed_ninja_generations", 0), 1)
                self.assertEqual(counters.get("regen.vpath_proof_budget_refusals", 0), 1)
                self.assertEqual(counters.get("regen.vpath_proof_refusals", 0), 1)
                self.assertEqual(counters.get("regen.vpath_proof_publications", 0), 0)
                self.assertFalse((root / ".kati_stamp.vpath").exists())
                stats.unlink()

            generate()
            generate()
            run("ninja", "-f", "build.ninja", "-j1", "output")
            self.assertEqual((root / "output").read_text(), "late\n")
            early = root / "early/input.src"
            early.write_text("early\n")
            os.utime(early, (1, 1))
            generate()
            run("ninja", "-f", "build.ninja", "-j1", "output")
            self.assertEqual((root / "output").read_text(), "early\n")


if __name__ == "__main__":
    unittest.main()

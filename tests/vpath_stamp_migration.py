#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Exercise VPATH regeneration when migrating obsolete stamp formats."""

import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()


class VpathStampMigration(unittest.TestCase):
    def test_obsolete_stamp_regenerates_when_binary_is_ignored(self):
        for mode, obsolete in (("off", b"KAT7"), ("reuse", b"KAT8")):
            with self.subTest(mode=mode, obsolete=obsolete), tempfile.TemporaryDirectory(
                    prefix="omktr-vpath-migration-") as directory:
                root = Path(directory)
                (root / "first").mkdir()
                (root / "second").mkdir()
                (root / "second/input").write_text("second")
                (root / "Makefile").write_text(
                    ".SUFFIXES:\nVPATH = first second\n.PHONY: all\n"
                    "all: output\noutput: input\n\t@cat $< > $@\n")
                command = [str(BINARY), "--ninja", f"--internal-graph-capsules={mode}",
                           "--internal-capsule-engine=arena",
                           "--regen-ignoring-kati-binary", "-j1", "all"]

                def invoke():
                    result = subprocess.run(command, cwd=root, text=True,
                                            stdout=subprocess.PIPE,
                                            stderr=subprocess.STDOUT,
                                            timeout=180)
                    self.assertEqual(result.returncode, 0, result.stdout)
                    return result.stdout

                invoke()
                self.assertEqual((root / "output").read_text(), "second")
                stamp = (root / ".openmktr/ninja/.kati_stamp").resolve(strict=True)
                data = bytearray(stamp.read_bytes())
                offset = struct.calcsize("d")
                self.assertEqual(data[offset:offset + 4], b"KAT9")
                data[offset:offset + 4] = obsolete
                stamp.write_bytes(data)
                invoke()
                current = (root / ".openmktr/ninja/.kati_stamp").resolve(strict=True)
                self.assertEqual(current.read_bytes()[offset:offset + 4], b"KAT9")
                self.assertEqual((root / "output").read_text(), "second")
                previous_mtime = (root / "output").stat().st_mtime_ns
                (root / "first/input").write_text("first")
                os.utime(root / "first/input",
                         ns=(previous_mtime + 2_000_000_000,) * 2)
                invoke()
                current = (root / ".openmktr/ninja/.kati_stamp").resolve(strict=True)
                self.assertEqual(current.read_bytes()[offset:offset + 4], b"KAT9")
                self.assertEqual((root / "output").read_text(), "first")


    def test_shell_effect_rechecks_provider_without_repeating_effect(self):
        with tempfile.TemporaryDirectory(prefix="omktr-vpath-effects-") as directory:
            root = Path(directory)
            (root / "first").mkdir()
            (root / "second").mkdir()
            (root / "second/input").write_text("second")
            (root / "Makefile").write_text(
                ".SUFFIXES:\nVPATH = first second\n"
                "PROBE := $(shell printf x >> effects; "
                "if test -f arm; then printf first > first/input; fi; printf same)\n"
                ".PHONY: all\nall: output\noutput: input\n\t@cat $< > $@\n")
            command = [str(BINARY), "--ninja", "--internal-graph-capsules=off", "-j1", "all"]

            def invoke():
                result = subprocess.run(command, cwd=root, text=True,
                                        stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, timeout=180)
                self.assertEqual(result.returncode, 0, result.stdout)

            invoke()
            self.assertEqual((root / "output").read_text(), "second")
            # Settle output observations before the independent shell effect.
            invoke()
            (root / "arm").write_text("")
            invoke()
            self.assertEqual((root / "output").read_text(), "first")
            self.assertEqual((root / "effects").read_text(), "xxx")

    def test_symlinked_ninja_directory_validates_provider(self):
        with tempfile.TemporaryDirectory(prefix="omktr-vpath-link-") as directory:
            root = Path(directory)
            for name in ("first", "second", "actual"):
                (root / name).mkdir()
            (root / "link").symlink_to("actual", target_is_directory=True)
            (root / "second/input").write_text("second")
            (root / "Makefile").write_text(
                ".SUFFIXES:\nVPATH = first second\n.PHONY: all\n"
                "all: output\noutput: input\n\t@cat $< > $@\n")
            command = [str(BINARY), "--ninja", "--output-dir=link", "-j1", "all"]

            def invoke():
                result = subprocess.run(command, cwd=root, text=True,
                                        stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, timeout=180)
                self.assertEqual(result.returncode, 0, result.stdout)

            invoke()
            self.assertEqual((root / "output").read_text(), "second")
            stamp = (root / "output").stat().st_mtime_ns
            (root / "first/input").write_text("first")
            os.utime(root / "first/input", ns=(stamp + 2_000_000_000,) * 2)
            invoke()
            self.assertEqual((root / "output").read_text(), "first")


if __name__ == "__main__":
    unittest.main()

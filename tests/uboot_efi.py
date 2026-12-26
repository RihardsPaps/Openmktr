#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check scoped Kbuild command metadata without requiring a cross compiler."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()


class EfiMetadata(unittest.TestCase):
    def test_missing_existing_and_preloaded_records(self):
        for ninja in (False, True):
            with self.subTest(ninja=ninja), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                shutil.copyfile(ROOT / "tools/uboot-efi.mk", root / "extra.mk")
                (root / "Makefile").write_text(
                    "all:\n\t@$(MAKE) -f kbuild.mk -f extra.mk obj=lib/efi_selftest check\n"
                    "\t@$(MAKE) -f kbuild.mk -f extra.mk obj=other check\n")
                (root / "kbuild.mk").write_text(
                    "cmd_files := $(wildcard $(obj)/.efi_selftest_miniapp_exit.o.cmd)\n"
                    "include $(cmd_files)\n"
                    ".PHONY: check\ncheck:\n\t@echo '$(obj) $(loaded)' >> log\n")
                directory = root / "lib/efi_selftest"
                directory.mkdir(parents=True)
                (root / "other").mkdir()
                name = ".efi_selftest_miniapp_return.o.cmd"
                (root / "other" / name).write_text("loaded += unexpected\n")
                (directory / ".efi_selftest_miniapp_exit.o.cmd").write_text(
                    "loaded += preloaded\n")
                env = dict(os.environ)
                for key in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "loaded"):
                    env.pop(key, None)
                for value in ("", "one", "two", ""):
                    if value:
                        (directory / name).write_text(f"loaded += {value}\n")
                    else:
                        (directory / name).unlink(missing_ok=True)
                    result = subprocess.run(
                        [str(BINARY)] + (["--ninja"] if ninja else []) + ["-j4", "all"],
                        cwd=root, env=env, text=True, stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT, timeout=20)
                    self.assertEqual(result.returncode, 0, result.stdout)
                    self.assertEqual((root / "log").read_text().split(),
                                     ["lib/efi_selftest", "preloaded"] +
                                     ([value] if value else []) + ["other"])
                    (root / "log").unlink()


if __name__ == "__main__":
    unittest.main()

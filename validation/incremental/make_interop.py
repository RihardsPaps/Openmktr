#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Run only in the external reference image with GNU Make 4.4 or later."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


OMKTR = str(Path(__file__).resolve().parents[2] / "omktr")


class MakeInterop(unittest.TestCase):
    def setUp(self):
        self.env = {key: value for key, value in os.environ.items()
                    if not key.startswith(("KATI_", "MAKE", "OMKTR_"))}

    def test_literal_goals_and_status(self):
        fixture = ("all: a b c\n\t@echo '$^ $<' >>log\n"
                   "a b c:\n\t@echo $@ >>log\n"
                   "build workspace run monitor status write-if-changed:\n"
                   "\t@echo $@ >>log\nout: in\n\t@cp in out\nbroken:\n\t@false\n"
                   "sub:\n\t@$(MAKE) workspace run\n")

        def run(engine, args):
            with tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "Makefile").write_text(fixture)
                (root / "in").write_text("x")
                proc = subprocess.run([*engine, *args.split()], env=self.env,
                                      cwd=root, timeout=10, capture_output=True)
                self.assertGreaterEqual(proc.returncode, 0, proc)
                effects = {p.name: p.read_bytes() for p in root.iterdir()
                           if p.name not in ("in", "Makefile") and p.is_file()}
                return proc.returncode, effects

        for args in ("all", "build", "monitor status", "workspace run",
                     "write-if-changed a b", "sub", "-q out", "-q in", "-q absent",
                     "-n broken", "broken", "-k broken a", "-i broken a", "-kS broken a",
                     "--shuffle=reverse all", "--shuffle=reverse a b c",
                     "--shuffle=none all", "--unknown-option"):
            with self.subTest(args=args):
                self.assertEqual(run((OMKTR, "-j1"), args), run(("gmake",), args))

    def test_recursive_budget(self):
        for parent, child in (((OMKTR,), "gmake"),
                              (("gmake",), OMKTR), ((OMKTR,), OMKTR)):
            for style in ("fifo", "pipe"):
                with self.subTest(parent=parent, child=child, style=style), \
                        tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    (root / "Makefile").write_text(
                        "all: left right\nleft right:\n"
                        f"\t+@{child} -f child.mk SIDE=$@\n")
                    (root / "child.mk").write_text(
                        "all: a b c\na b c:\n\t@python3 work.py $(SIDE)-$@\n")
                    (root / "work.py").write_text(
                        "from pathlib import Path\nimport sys, time\n"
                        "start = time.monotonic_ns()\ntime.sleep(.15)\n"
                        "Path('log-' + sys.argv[1]).write_text("
                        "f'{start} {time.monotonic_ns()}')\n")
                    result = subprocess.run(
                        [*parent, f"--jobserver-style={style}", "-j2"],
                        cwd=root, env=self.env, timeout=20, capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result)
                    self.assertNotIn("jobserver unavailable", result.stderr)
                    intervals = [tuple(map(int, p.read_text().split()))
                                 for p in root.glob("log-*")]
                    self.assertEqual(len(intervals), 6)
                    peak = max(sum(a <= t < b for a, b in intervals)
                               for t, _ in intervals)
                    self.assertEqual(peak, 2, (intervals, result))


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Relink the current production object graph against static musl and LLVM."""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
lines = (root / "build.ninja").read_text().splitlines()
link, = [line for line in lines if line.startswith("build omktr: link ")]
graph = root / "build.static.ninja"
graph.write_text("include build.ninja\n" + link.replace("build omktr:", "build omktr-static:") +
                 "\n  runtime_flags = -static -lc++abi\n")
subprocess.run(["ninja", "-f", graph.name, "-j4", "omktr-static"], cwd=root, check=True)

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Time clean and unchanged builds of synthetic ordered source manifests.

Pass paths to the executables to compare, e.g. /usr/bin/gmake ./old ./omktr.
Each tool gets two warmups. Setup and byte-for-byte checks are outside timing.
"""

import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import tempfile
import time


def manifests(size):
    modules = [f"m{i}" for i in range(size)]
    files = [f"{m}/{name}.c" for name in ("b", "a") for m in modules]
    paths = "sources := " + " ".join(files) + "\n"
    yield ("group_by_directory", paths + "modules := " + " ".join(modules) +
           "\nresult := $(foreach m,$(modules),$(filter $(m)/%,$(sources)))\n",
           [f"{m}/{name}.c" for m in modules for name in ("b", "a")])
    positions = range(len(files), 0, -1)
    yield ("by_position", paths + "positions := " + " ".join(map(str, positions)) +
           "\nresult := $(foreach i,$(positions),$(word $(i),$(sources)))\n",
           files[::-1])
    yield ("exclude_files", paths + "skip := " + " ".join(files[::2]) +
           "\nresult := $(filter-out $(skip),$(sources))\n", files[1::2])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executables", type=Path, nargs="+")
    parser.add_argument("--size", type=int, default=5000, help="number of modules")
    parser.add_argument("--repeats", type=int, default=7)
    args = parser.parse_args()
    if args.repeats < 1 or not 1 <= args.size <= 5000:
        parser.error("use positive counts and at most 5000 modules for the shell argument")
    tools = [str(path.resolve()) for path in args.executables]
    if len(set(tools)) != len(tools):
        parser.error("supply distinct executables")
    env = {k: v for k, v in os.environ.items() if not k.startswith("KATI_")
           and k not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES")}
    for name, definitions, expected in manifests(args.size):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "Makefile").write_text(
                definitions + "manifest: Makefile\n\t@printf '%s\\n' '$(result)' > $@\n")
            output = root / "manifest"
            contents = (" ".join(expected) + "\n").encode()
            samples = {phase: {tool: [] for tool in tools}
                       for phase in ("clean", "unchanged")}
            for i in range(args.repeats + 2):
                start = i % len(tools)
                for tool in tools[start:] + tools[:start]:
                    output.unlink(missing_ok=True)
                    stamp = None
                    for phase, results in samples.items():
                        before = time.perf_counter_ns()
                        subprocess.run([tool, "-j4", "manifest"], cwd=root, env=env,
                                       check=True, stdout=subprocess.DEVNULL)
                        elapsed = time.perf_counter_ns() - before
                        if output.read_bytes() != contents:
                            raise RuntimeError(f"{name}: wrong manifest from {tool}")
                        modified = output.stat().st_mtime_ns
                        if stamp is not None and modified != stamp:
                            raise RuntimeError(f"{name}: {tool} rewrote unchanged output")
                        stamp = modified
                        if i >= 2:
                            results[tool].append(elapsed / 1e6)
            for phase, results in samples.items():
                print(json.dumps({"workload": name, "modules": args.size, "phase": phase,
                                  "samples_ms": results,
                                  "median_ms": {k: statistics.median(v)
                                                for k, v in results.items()}}), flush=True)


if __name__ == "__main__":
    main()

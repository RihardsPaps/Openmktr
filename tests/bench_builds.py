#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Alternate two builds on independent trees. Time only the build invocation."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(command, tree):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("KATI_", "OMKTR_", "MAKE", "MFLAGS"))}
    start = time.perf_counter_ns()
    result = subprocess.run(command, cwd=tree, env=env, capture_output=True, timeout=180)
    elapsed = (time.perf_counter_ns() - start) / 1e6
    if result.returncode:
        raise RuntimeError((command, tree, result.stdout[-2048:], result.stderr[-2048:]))
    return elapsed, (result.stdout + result.stderr).decode(errors="replace")


def timestamp(path, value):
    path.write_text("old\n")
    os.utime(path, (value, value))


def wide(tree, count):
    names = [f"o{i}" for i in range(count)]
    (tree / "Makefile").write_text(
        ".PHONY: all\nall: " + " ".join(names) + "\n" +
        "".join(f"{name}: {'one' if i == 0 else 'shared'}\n\t@cp $< $@\n"
                for i, name in enumerate(names)))
    for name in ("one", "shared"):
        timestamp(tree / name, 1600000000)
    for name in names:
        timestamp(tree / name, 1600000005)


def recursive(tree):
    dirs = [f"part{i}" for i in range(32)]
    names = " ".join(dirs)
    (tree / "Makefile").write_text(
        f".PHONY: all {names}\nall: {names}\n{names}:\n\t@$(MAKE) -C $@ all\n")
    for name in dirs:
        child = tree / name
        child.mkdir()
        (child / "Makefile").write_text("all: obj\nobj: src\n\t@cp $< $@\n")
        timestamp(child / "src", 1600000000)
        timestamp(child / "obj", 1600000005)


def compiler(tree):
    (tree / "Makefile").write_text(
        "include cfg.mk\n.PHONY: all\nall: " +
        " ".join(f"u{i}.o" for i in range(32)) + "\n"
        "%.o: %.c common.h cfg.mk\n"
        "\t@clang -O0 -DOPT=$(OPT) -MMD -MP -MF $*.d -c $< -o $@\n"
        "-include $(wildcard *.d)\n")
    (tree / "cfg.mk").write_text("OPT := 1\n")
    (tree / "common.h").write_text("#define COMMON 1\n")
    for i in range(32):
        (tree / f"u{i}.c").write_text(
            f'#include "common.h"\nint u{i}(void) {{return OPT+COMMON+{i};}}\n')


def objects(tree):
    values = {p.name: (p.stat().st_mtime_ns, digest(p)) for p in tree.glob("*.o")}
    assert len(values) == 32
    for i in range(32):
        record = (tree / f"u{i}.d").read_text()
        assert f"u{i}.o:" in record and "common.h:" in record
    return values


def benchmark(args):
    binaries = {"baseline": args.baseline.resolve(), "candidate": args.binary.resolve()}
    report = {"binaries": {label: digest(path) for label, path in binaries.items()},
              "jobs": args.jobs, "width": args.width, "samples_ms": {}, "profiles": {}}
    samples = report["samples_ms"]
    for mode in ("direct", "managed"):
        commands = {k: [str(v), *(["build"] if mode == "managed" else []),
                        f"-j{args.jobs}", "all"] for k, v in binaries.items()}

        def pair(test, paths, index):
            times = {}
            order = list(commands)
            if index % 2:
                order.reverse()
            for label in order:
                times[label] = run(commands[label], paths[label])[0]
            if index >= 0:
                samples.setdefault(mode + "/" + test, []).append(times)
            return times

        def setup(raw, factory, *options):
            paths = {label: Path(raw) / label for label in binaries}
            for tree in paths.values():
                tree.mkdir()
                factory(tree, *options)
            return paths

        with tempfile.TemporaryDirectory() as root:
            paths = setup(root, wide, args.width)
            for i in range(-2, args.repeats):
                pair("wide-current", paths, i)
            for label, tree in paths.items():
                assert all(p.stat().st_mtime == 1600000005 for p in tree.glob("o[0-9]*"))
                profile = report["profiles"].setdefault(mode + "/" + label, {})
                profile["current"] = run([*commands[label], "--profile"], tree)[1]
                if mode == "managed":
                    graph = ".openmktr/build.ninja"
                    profile["bytes"] = (tree / graph).stat().st_size
                    profile["ninja"] = run(["ninja", "-n", "-d", "stats", "-f", graph], tree)[1]
            for i in range(args.repeats):
                for tree in paths.values():
                    (tree / "o0").unlink()
                pair("wide-missing", paths, i)
                for tree in paths.values():
                    output = tree / "o0"
                    assert output.read_bytes() == (tree / "one").read_bytes()
                    (tree / "one").write_text(f"{i}\n")
                    os.utime(output, (1, 1))
                pair("wide-edited", paths, i + 1)
                for tree in paths.values():
                    assert (tree / "o0").read_text() == f"{i}\n"
            for tree in paths.values():
                assert all((tree / f"o{i}").stat().st_mtime == 1600000005
                           for i in range(1, args.width))

        for i in range(-1, args.repeats):
            with tempfile.TemporaryDirectory() as root:
                paths = setup(root, compiler)
                previous = {}
                for step, scenario in enumerate(("clean", "quiet", "config", "repeat")):
                    if scenario == "config":
                        time.sleep(.005)
                        for tree in paths.values():
                            (tree / "cfg.mk").write_text("OPT := 2\n")
                    pair("clang-" + scenario, paths, i if i < 0 else i + step)
                    outputs = {label: objects(tree) for label, tree in paths.items()}
                    hashes = {label: {k: v[1] for k, v in values.items()}
                              for label, values in outputs.items()}
                    assert hashes["baseline"] == hashes["candidate"], (mode, scenario)
                    if scenario == "config":
                        for label, values in outputs.items():
                            assert all(values[k][1] != previous[label][k][1] for k in values)
                    elif scenario != "clean":
                        assert outputs == previous, (mode, scenario, "unnecessary compilation")
                    previous = outputs
                if i == 0:
                    for label, tree in paths.items():
                        (tree / "cfg.mk").write_text("OPT := 3\n")
                        profile = report["profiles"][mode + "/" + label]
                        profile["config"] = run([*commands[label], "--profile"], tree)[1]

        if mode == "managed":
            for i in range(args.repeats):
                with tempfile.TemporaryDirectory() as root:
                    paths = setup(root, recursive)
                    totals = dict.fromkeys(paths, 0.0)
                    for n in range(1, 11):
                        for label, ms in pair(f"recursive-{n}", paths, i + n).items():
                            totals[label] += ms
                    samples.setdefault("managed/recursive-total", []).append(totals)
                    for tree in paths.values():
                        outputs = list(tree.glob("part*/obj"))
                        assert len(outputs) == 32
                        assert all(p.stat().st_mtime == 1600000005 for p in outputs)
        print(f"Verified {mode} outputs", file=sys.stderr, flush=True)

    report["medians_ms"] = {
        name: {label: round(statistics.median(row[label] for row in rows), 3)
               for label in binaries}
        for name, rows in samples.items()}
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--repeats", type=int, default=7)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--width", type=int, default=10000)
    options = parser.parse_args()
    if min(options.width, options.repeats, options.jobs) <= 0:
        parser.error("width, repeats and jobs must be positive")
    print(json.dumps(benchmark(options), indent=2))

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Optional local ccache comparison with the existing campaign compiler recorder."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


RECORDER = Path(__file__).resolve().parents[1] / "validation/compatibility/cache_compiler.py"
UNITS = ("command eval exec expr file file_cache fileutil find flags freshness func incremental_eval "
         "io jobserver strutil log main parser process rule stats stmt timeutil var").split()


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def inventory(source):
    start = time.monotonic()
    files = {str(p.relative_to(source)): digest(p) for p in sorted(source.rglob("*"))
             if p.is_file() and not p.is_symlink()}
    return dict(files=len(files), sha256=hashlib.sha256(json.dumps(files).encode()).hexdigest(),
                seconds=time.monotonic() - start)


def cache_stats(tool, config):
    env = {k: v for k, v in os.environ.items() if not k.startswith("CCACHE_")}
    raw = subprocess.check_output([tool, "--print-stats"], text=True,
                                  env=env | {"CCACHE_CONFIGPATH": str(config)})
    return {key: int(value) for key, value in (row.split() for row in raw.splitlines())}


def compile_batch(control, directory, units, flags, enabled):
    """Compile to a private out directory. Compare object and depfile bytes."""
    cfg = control.parent
    journal = cfg / "commands"
    if journal.exists():
        shutil.rmtree(journal)
    result = directory / "out"
    result.mkdir(exist_ok=True)
    control_data = json.loads(control.read_text())
    control_data["cache_state"] = "upgrade" if enabled else "disabled"
    control.write_text(json.dumps(control_data))
    stats = lambda: cache_stats(control_data["ccache"], control_data["config"])
    before = stats()
    hashes = {}
    start = time.monotonic()
    for unit in units:
        output = f"out/{unit}.o"
        depfile = output + ".d"
        for name in (output, depfile):
            (directory / name).unlink(missing_ok=True)
        subprocess.run([sys.executable, RECORDER, control, "cxx", *flags, "-MMD", "-MF", depfile,
                        "-c", f"src/{unit}.cc", "-o", output], check=True, cwd=directory)
        for name in (output, depfile):
            hashes[name] = digest(directory / name)
    elapsed = time.monotonic() - start
    after = stats()
    delta = {k: after[k] - before[k] for k in ("direct_cache_hit", "preprocessed_cache_hit",
             "cache_miss", "cleanups_performed", "local_storage_write", "remote_storage_write")}
    records = [json.loads(p.read_text()) for p in journal.glob("*.json")]
    if len(records) != len(units) or any(not r["compile"] or r["cached"] != enabled for r in records):
        raise RuntimeError("incomplete compiler instrumentation")
    if enabled and delta["direct_cache_hit"] + delta["preprocessed_cache_hit"] + delta["cache_miss"] != len(units):
        raise RuntimeError("ccache did not account for the requested units")
    return hashes, dict(elapsed_seconds=elapsed, compiler_seconds=sum(r["seconds"] for r in records),
                        cpu_seconds=sum(r["cpu_seconds"] for r in records), counters=delta,
                        cache_kib=after["cache_size_kibibyte"])


def trial(old, new, root, units, flags, size):
    tools = {name: shutil.which(name) for name in ("clang++", "ccache")}
    if not all(tools.values()):
        raise RuntimeError("install Clang and ccache in a disposable validation environment")
    snapshot = {}
    for kind, source in (("old", old), ("relocated", old), ("new", new)):
        src = source / "src"
        if src.is_symlink() or root.is_relative_to(src.resolve()) or any(p.is_symlink() for p in src.rglob("*")):
            raise RuntimeError("source snapshots must contain regular files and directories")
        copied = root / kind / "src"
        shutil.copytree(src, copied)
        snapshot[kind] = inventory(copied)
    compiler, cache = tools["clang++"], tools["ccache"]
    config = root / "ccache.conf"
    active = root / "cache"
    seed = root / "seed"
    config.write_text(f"cache_dir = {active}\nmax_size = {size}M\ncompiler_check = content\n")
    control = root / "control.json"
    control.write_text(json.dumps(dict(cxx=compiler, ccache=cache, config=str(config), journal=str(root / "commands"),
                                       profile="conservative")))
    report = dict(inputs=snapshot, units=units, flags=flags, cache_limit_mb=size, trials={},
                  tools={k: subprocess.check_output([v, "--version"], text=True).splitlines()[0]
                         for k, v in tools.items()})
    def batch(kind, on):
        return compile_batch(control, root / kind, units, flags, on)
    old_bytes, baseline = batch("old", False)
    seed_bytes, report["seed"] = batch("old", True)
    if old_bytes != seed_bytes:
        raise RuntimeError("cache seed changed the outputs")
    active.rename(seed)
    for label, kind in (("same_version", "old"), ("relocation", "relocated"), ("upgrade", "new")):
        if active.exists():
            shutil.rmtree(active)
        start = time.monotonic()
        shutil.copytree(seed, active)
        transfer = time.monotonic() - start
        expected, plain = (old_bytes, baseline) if kind == "old" else batch(kind, False)
        actual, cached = batch(kind, True)
        if expected != actual:
            raise RuntimeError(f"{label} differs from the uncached control")
        report["trials"][label] = dict(uncached=plain, cached=cached, restore_seconds=transfer,
                                        compiler_seconds_saved=plain["compiler_seconds"] - cached["compiler_seconds"],
                                        identical_outputs=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("old", type=Path, help="first unmodified project snapshot containing src/")
    parser.add_argument("new", type=Path, help="second unmodified project snapshot containing src/")
    parser.add_argument("--unit", action="append", help="basename in src/ without .cc, repeatable")
    parser.add_argument("--flag", action="append", help="replace default C++ flags, repeatable")
    parser.add_argument("--size-mb", type=int, default=256)
    args = parser.parse_args()
    units = args.unit or UNITS
    if len(set(units)) != len(units) or any(not u or u in (".", "..") or "/" in u for u in units):
        parser.error("choose distinct source basenames")
    if args.size_mb < 1:
        parser.error("--size-mb must be positive")
    flags = args.flag or ["-std=c++17", "-stdlib=libc++", "-DNOLOG", "-pthread", "-O0"]
    with tempfile.TemporaryDirectory(prefix="omktr-reuse-") as tmp:
        print(json.dumps(trial(args.old, args.new, Path(tmp), units, flags, args.size_mb), indent=2))


if __name__ == "__main__":
    main()

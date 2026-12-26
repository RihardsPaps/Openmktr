#!/usr/bin/env python3
"""Witness refusal of a mismatched helper argument with a valid publication."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="agg-tamper-") as name:
    root = Path(name)
    sources = [f"input-{i:04d}" for i in range(10)]
    for source in sources:
        (root / source).write_text(source + "\n")
    (root / "output").write_text("old\n")
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: " + " ".join(sources)
        + "\n\t@cp input-0000 output\n")
    env = os.environ.copy()
    env["r"] = str(root)
    # Occupy the default manifest path so the captured helper uses a suffix.
    # Restoring the original path then makes the stored argument stale even
    # though the published manifest it points to is still intact.
    subprocess.run([str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse", "all"],
                   cwd=root, env=env, check=True)
    manifest, = (root / ".kati-inputs").iterdir()
    original = manifest.read_bytes()
    manifest.write_bytes(b"occupied")
    alternate = manifest.with_name(manifest.name + ".1")
    for sequence in (1, 2):
        os.utime(root / "output", (1, 1))
        stats = root / f"stats-{sequence}.jsonl"
        subprocess.run([str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse",
                        "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                        f"--stats-json={stats}", "all"], cwd=root, env=env, check=True)
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        assert (root / "output").read_text() == "input-0000\n"
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(sequence, json.dumps(counters, sort_keys=True), flush=True)
        if sequence == 1:
            assert counters.get("capsule.paged.aggregate_capture_nodes", 0) == 12
            assert alternate.read_bytes() == original
            assert alternate.name in (root / "build.ninja").read_text()
            manifest.write_bytes(original)
        else:
            assert counters.get("capsule.paged.loaded_roots", 0) == 1
            assert counters.get("capsule.aggregate.admission_proof", 0) == 1
            assert counters.get("capsule.aggregate.admission_emission", 0) == 0
            assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 0
            assert counters.get("dependency.authoritative_node_constructions", 0) == 12
            assert alternate.name not in (root / "build.ninja").read_text()

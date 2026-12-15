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
    for sequence in (1, 2):
        os.utime(root / "output", (1, 1))
        stats = root / f"stats-{sequence}.jsonl"
        subprocess.run([str(binary), "--ninja", "--graph_capsules=reuse",
                        "--capsule_engine=arena", "--capsule_recipe_identity=full",
                        f"--stats_json={stats}", "all"], cwd=root, env=env, check=True)
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        assert (root / "output").read_text() == "input-0000\n"
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(sequence, json.dumps(counters, sort_keys=True), flush=True)
        if sequence == 1:
            assert counters.get("capsule.paged.aggregate_capture_nodes", 0) == 12
        else:
            assert counters.get("capsule.paged.loaded_roots", 0) == 1
            assert counters.get("capsule.aggregate.admission_proof", 0) == 1
            assert counters.get("capsule.aggregate.admission_emission", 0) == 0
            assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 0
            assert counters.get("dependency.authoritative_node_constructions", 0) == 12

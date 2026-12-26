#!/usr/bin/env python3
"""Real-Make structural aggregate diagnostic; does not assert replay reuse."""

import json
import os
from pathlib import Path
import subprocess
import tempfile


binary = Path(os.environ["OMKTR_BINARY"]).resolve()
env = os.environ.copy()
env.pop("r", None)


def check_graph(makefile, roots, nodes, action=False):
    with tempfile.TemporaryDirectory(prefix="omktr-aggregate-") as name:
        root = Path(name)
        (root / "Makefile").write_text(".SUFFIXES:\n" + makefile)
        if action:
            (root / "source").write_text("input")
        for sequence in (1, 2):
            stats = root / f"stats-{sequence}.jsonl"
            subprocess.run(
                [str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse",
                 "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                 f"--stats-json={stats}", *roots],
                cwd=root, env=env, check=True,
            )
            subprocess.run(["ninja", "-j1", *roots], cwd=root, env=env, check=True)
            counters = {}
            for line in stats.read_text().splitlines():
                counters.update(json.loads(line).get("counters", {}))
            assert counters["capsule.paged.aggregate_capture_nodes"] == nodes
            assert counters["capsule.paged.aggregate_structure_nodes_encoded"] == nodes
            if sequence == 1:
                assert counters["capsule.paged.staged_nodes"] == nodes
            else:
                # Streamed captures report their root count when reopened.
                assert counters["capsule.paged.loaded_roots"] == len(roots)
                assert counters["capsule.paged.loaded_nodes"] == nodes
            if action:
                assert (root / "output").read_text() == "payload"
                assert counters["capsule.paged.aggregate_capture_actions"] == 1
                assert counters["capsule.paged.aggregate_structure_action_encoded"] == 1
                assert counters["capsule.paged.aggregate_action_emitted"] == 1


for size in (1000, 10000):
    targets = " ".join(f"target-{i:05d}" for i in range(size))
    check_graph(f".PHONY: all {targets}\nall: {targets}\n", ["all"], size + 1)

roots = [f"target-{i:05d}" for i in range(5000)]
check_graph(".PHONY: " + " ".join(roots) + "\n", roots, len(roots))
check_graph(".PHONY: all\nall: output\noutput: source\n\t@printf payload > output\n",
            ["all"], 3, action=True)

#!/usr/bin/env python3
"""Refuse retained helpers whose Ninja text contains unsafe dollar paths."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="agg-dollar-") as name:
    base = Path(name)
    cases = (("plain", "omktr-plain", None, 10, True),
             ("executable", "omktr$dollar", None, 10, False),
             ("directory", "omktr-plain", ".ninja$dollar", 1, False))
    for label, executable, ninja_dir, count, accepted in cases:
        root = base / label
        root.mkdir()
        copy = root / executable
        shutil.copy2(binary, copy)
        sources = [f"input-{i:04d}" for i in range(count)]
        for source in sources:
            (root / source).write_text(source + "\n")
        (root / "output").write_text("old\n")
        (root / "Makefile").write_text(
            ".SUFFIXES:\n.PHONY: all\nall: output\noutput: " + " ".join(sources)
            + "\n\t@cp input-0000 output\n")
        env = os.environ.copy()
        env["r"] = str(root)
        output = ninja_dir or "."
        for sequence in (1, 2):
            stats = root / f"stats-{sequence}.jsonl"
            subprocess.run([str(copy), f"--emit-ninja={output}", "--no-cache", "--internal-graph-capsules=reuse",
                            "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                            f"--stats-json={stats}", "all"],
                           cwd=root, env=env, check=True)
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(label, json.dumps(counters, sort_keys=True), flush=True)
        assert counters.get("capsule.aggregate.admission_proof", 0) == 1
        assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == accepted
        if not accepted:
            assert counters.get("capsule.aggregate.admission_emission", 0) == 0
            assert counters.get("dependency.authoritative_node_constructions", 0) == count + 2

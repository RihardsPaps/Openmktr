#!/usr/bin/env python3
"""Record ordinary fallback for a real 100k demand and a later root."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="aggregate-100k-") as name:
    root = Path(name)
    targets = [f"target-{i:06d}" for i in range(100000)]
    last = targets[-1]
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all " + " ".join(targets) + "\nall: "
        + " ".join(targets) + "\n" + last + ":\n\t@printf done > result\n")
    env = os.environ.copy()
    env.pop("r", None)
    def run(label, target):
        stats = root / (label + ".jsonl")
        subprocess.run([str(binary), "--emit-ninja=.", "-j1", "--internal-graph-capsules=reuse",
                        "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                        f"--stats-json={stats}", target], cwd=root, env=env,
                       check=True, timeout=600)
        subprocess.run(["ninja", "-j1", target], cwd=root, env=env,
                       check=True, timeout=600)
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(label, json.dumps(counters, sort_keys=True), flush=True)
        assert (root / "result").read_text() == "done"
        return counters
    for label in ("first", "repeat"):
        counters = run(label, "all")
        assert counters.get("capsule.paged.aggregate_capture_nodes", 0) == 0
        assert counters.get("capsule.paged.aggregate_consumed_nodes", 0) == 0
        assert counters.get("dependency.authoritative_node_constructions", 0) == 100001
    (root / "result").unlink()
    later = run("later-root", last)
    assert later.get("dependency.authoritative_node_constructions", 0) == 1

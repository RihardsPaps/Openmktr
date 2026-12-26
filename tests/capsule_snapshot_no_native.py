#!/usr/bin/env python3
"""Diagnostic: one checked aggregate action using direct component pages."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="omktr-snapshot-action-") as directory:
    root = Path(directory)
    (root / "Makefile").write_text(".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n\t@cp source output\n")
    (root / "source").write_text("first\n")
    (root / "output").write_text("old\n")
    os.utime(root / "output", (1, 1))
    env = os.environ.copy()
    env.pop("r", None)
    for sequence in (1, 2, 3):
        if sequence > 1:
            (root / "source").write_text(("", "", "second\n", "third\n")[sequence])
            os.utime(root / "output", (1, 1))
        stats = root / f"stats-{sequence}.jsonl"
        subprocess.run([str(binary), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                        "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                        f"--stats-json={stats}",
                        "all"], cwd=root, env=env, check=True)
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        assert (root / "output").read_text() == ("first\n", "second\n", "third\n")[sequence - 1]
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(sequence, json.dumps(counters, sort_keys=True), flush=True)
        if sequence > 1:
            assert counters.get("capsule.snapshot.aggregate_emitted", 0) == 1
            assert counters.get("capsule.component.direct_roots", 0) == 1
            assert counters.get("capsule.component.loaded_pages", 0) == 1
            assert counters.get("capsule.paged.aggregate_restage_roots", 0) == 1
            assert counters.get("capsule.component.reference_staged", 0) == 1
            for counter in ("capsule.snapshot.native_graph_pages",
                            "capsule.snapshot.legacy_record_decodes",
                            "capsule.root_facades",
                            "dependency.authoritative_node_constructions"):
                assert counters.get(counter, 0) == 0, (counter, counters)

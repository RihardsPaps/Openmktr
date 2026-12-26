#!/usr/bin/env python3
"""Diagnostic for a real aggregate action with many ordered source leaves."""

import json
import os
from pathlib import Path
import subprocess
import tempfile


binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="agg-") as name:
    root = Path(name)
    sources = [f"input-{i:04d}" for i in range(1000)]
    for source in sources:
        (root / source).write_text(source + "\n")
    (root / "output").write_text("old\n")
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: " + " ".join(sources)
        + "\n\t@cp input-0000 output\n"
    )
    env = os.environ.copy()
    env["r"] = str(root)
    for sequence in (1, 2, 3):
        if sequence > 1:
            (root / sources[0]).write_text(f"payload-{sequence}\n")
        os.utime(root / "output", (1, 1))
        stats = root / f"stats-{sequence}.jsonl"
        subprocess.run(
            [str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse",
             "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
             f"--stats-json={stats}", "all"],
            cwd=root, env=env, check=True,
        )
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        expected = "input-0000\n" if sequence == 1 else f"payload-{sequence}\n"
        assert (root / "output").read_text() == expected
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(sequence, json.dumps(counters, sort_keys=True), flush=True)
        if sequence == 1:
            assert counters.get("capsule.paged.aggregate_capture_nodes", 0) == 1002
            assert counters.get("capsule.aggregate.stream_records", 0) == 6004
        else:
            assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 1
            assert counters.get("capsule.paged.aggregate_consumed_nodes", 0) == 1002
            for counter in ("dependency.authoritative_node_constructions",
                            "recipe_preparation.constructor_entries",
                            "capsule.root_facades", "capsule.store.loaded_records"):
                assert counters.get(counter, 0) == 0, (counter, counters)

    def rejected(label):
        stats = root / f"{label}.jsonl"
        subprocess.run(
            [str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse",
             "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
             f"--stats-json={stats}", "all"],
            cwd=root, env=env, check=True,
        )
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(label, json.dumps(counters, sort_keys=True), flush=True)
        if label == "reorder":
            # A new Makefile invalidates the observation before any root loads.
            assert counters.get("capsule.admission.observation_rejected", 0) == 1
            assert counters.get("capsule.paged.loaded_roots", 0) == 0
        else:
            assert counters.get("capsule.paged.loaded_roots", 0) == 1
        assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 0
        assert counters.get("dependency.authoritative_node_constructions", 0) == 1002
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        assert (root / "output").read_text() == "payload-3\n"
        return counters

    manifests = list((root / ".kati-inputs").iterdir())
    assert len(manifests) == 1, manifests
    manifests[0].write_bytes(b"corrupt")
    os.utime(root / "output", (1, 1))
    damaged = rejected("corrupt_manifest")
    assert damaged.get("capsule.aggregate.admission_proof", 0) == 1
    assert damaged.get("capsule.aggregate.admission_emission", 0) == 0

    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: "
        + " ".join(reversed(sources)) + "\n\t@cp input-0000 output\n"
    )
    os.utime(root / "output", (1, 1))
    rejected("reorder")
    edge = next(line for line in (root / "build.ninja").read_text().splitlines()
                if line.startswith("build output:"))
    assert edge.index(sources[-1]) < edge.index(sources[0])
    (root / (sources[0] + ".c")).write_text("candidate\n")
    os.utime(root / "output", (1, 1))
    assert rejected("candidate").get("capsule.aggregate.trace_changed_fact", 0) == 1

with tempfile.TemporaryDirectory(prefix="agg-shared-") as name:
    root = Path(name)
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: left right\n"
        "\t@cp left output\n"
    )
    (root / "left").write_text("payload\n")
    (root / "right").write_text("other\n")
    (root / "output").write_text("old\n")
    env = os.environ.copy()
    env["r"] = str(root)
    for sequence in (1, 2, 3):
        if sequence == 3:
            (root / "right").unlink()
            os.link(root / "left", root / "right")
        os.utime(root / "output", (1, 1))
        stats = root / f"stats-{sequence}.jsonl"
        subprocess.run(
            [str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse",
             "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
             f"--stats-json={stats}", "all"],
            cwd=root, env=env, check=True,
        )
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print("shared", sequence, json.dumps(counters, sort_keys=True), flush=True)
        if sequence == 2:
            assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 1
        if sequence == 3:
            assert counters.get("capsule.paged.loaded_roots", 0) == 1
            assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 0
            assert counters.get("dependency.authoritative_node_constructions", 0) == 4
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        assert (root / "output").read_text() == "payload\n"

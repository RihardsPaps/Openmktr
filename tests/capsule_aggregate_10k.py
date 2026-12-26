#!/usr/bin/env python3
"""Exercise the compact trace with a real 10,000-source Ninja demand."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="aggregate-10k-") as name:
    root = Path(name)
    sources = [f"input-{i:05d}" for i in range(10000)]
    for source in sources:
        (root / source).write_text(source + "\n")
    (root / "output").write_text("old\n")
    makefile = (".SUFFIXES:\n.PHONY: all\nall: output\noutput: "
                + " ".join(sources) + "\n\t@cp $< output\n"
                + "late-output: input-09999\n\t@cp $< late-output\n")
    (root / "Makefile").write_text(makefile)
    env = os.environ.copy()
    env["r"] = str(root)
    def generate(label, targets=("all",)):
        stats = root / (label + ".jsonl")
        os.utime(root / "output", (1, 1))
        subprocess.run([str(binary), "--emit-ninja=.", "-j1", "--internal-graph-capsules=reuse",
                        "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                        "--internal-capsule-validation=scan", "--internal-capsule-refresh=restart",
                        "--internal-capsule-admission=forced",
                        f"--stats-json={stats}", *targets], cwd=root, env=env, check=True)
        subprocess.run(["ninja", "-j1", *targets], cwd=root, env=env, check=True)
        result = {}
        for line in stats.read_text().splitlines():
            result.update(json.loads(line).get("counters", {}))
        print(label, json.dumps(result, sort_keys=True), flush=True)
        return result
    first = generate("capture")
    assert first.get("capsule.paged.aggregate_capture_nodes", 0) == 10002
    node_pages = first.get("capsule.paged.capture_node_draft_pages", 0)
    edge_pages = first.get("capsule.paged.capture_edge_draft_pages", 0)
    assert node_pages > 1 and edge_pages > 1
    # The root index, graph manifest and launch environment share the stream.
    assert first.get("capsule.paged.streamed_stage_pages", 0) == node_pages + edge_pages + 3
    assert first.get("reuse.bytes.streamed_stage", 0) > 0
    assert first.get("capsule.paged.writer_scratch_mapped_bytes", 0) > 0
    assert first.get("capsule.paged.publish_refused", 0) == 0
    assert first.get("capsule.aggregate.compact_stream_records", 0) == 60004
    assert first.get("capsule.admission.summary_checked_capture", 0) == 1
    assert first.get("capsule.admission.graph_nodes", 0) == 10002
    assert (root / "output").read_text() == "input-00000\n"
    (root / sources[0]).write_text("changed\n")
    warm = generate("warm")
    assert (root / "output").read_text() == "changed\n"
    assert warm.get("capsule.paged.aggregate_consumed_nodes", 0) == 10002
    assert warm.get("capsule.paged.bounded_reference_staged", 0) == 1
    assert warm.get("capsule.paged.streamed_stage_pages", 0) == 0
    assert warm.get("capsule.admission.summary_checked_capture", 0) == 1
    assert warm.get("capsule.admission.graph_nodes", 0) == 10002
    assert warm.get("capsule.paged.publish_refused", 0) == 0
    for counter in ("dependency.authoritative_node_constructions", "capsule.root_facades",
                    "recipe_preparation.constructor_entries", "capsule.store.loaded_records"):
        assert warm.get(counter, 0) == 0, (counter, warm)
    (root / sources[0]).write_text("changed again\n")
    warm_again = generate("warm-again")
    assert (root / "output").read_text() == "changed again\n"
    assert warm_again.get("capsule.paged.aggregate_consumed_nodes", 0) == 10002
    assert warm_again.get("capsule.paged.bounded_reference_staged", 0) == 1
    assert warm_again.get("capsule.paged.streamed_stage_pages", 0) == 0
    assert warm_again.get("capsule.admission.summary_checked_capture", 0) == 1
    assert warm_again.get("capsule.admission.graph_nodes", 0) == 10002
    assert warm_again.get("capsule.paged.publish_refused", 0) == 0
    (root / (sources[0] + ".c")).write_text("candidate\n")
    rejected = generate("candidate")
    assert rejected.get("capsule.paged.aggregate_consumed_roots", 0) == 0
    assert (root / "output").read_text() == "changed again\n"
    (root / (sources[0] + ".c")).unlink()
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: "
        + " ".join(reversed(sources)) + "\n\t@cp $< output\n"
        + "late-output: input-09999\n\t@cp $< late-output\n")
    reordered = generate("reordered")
    assert reordered.get("capsule.paged.aggregate_consumed_roots", 0) == 0
    edge = next(line for line in (root / "build.ninja").read_text().splitlines()
                if line.startswith("build output:"))
    assert edge.index(sources[-1]) < edge.index(sources[0])
    assert (root / "output").read_text() == sources[-1] + "\n"

    (root / "extra-input").write_text("extra\n")
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: "
        + " ".join(reversed(sources)) + " extra-input\n\t@cp $< output\n"
        + "late-output: input-09999\n\t@cp $< late-output\n")
    added = generate("edge-added")
    assert added.get("capsule.paged.aggregate_consumed_roots", 0) == 0
    edge = next(line for line in (root / "build.ninja").read_text().splitlines()
                if line.startswith("build output:"))
    assert "extra-input" in edge
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: "
        + " ".join(reversed(sources[1:])) + "\n\t@cp $< output\n"
        + "late-output: input-09999\n\t@cp $< late-output\n")
    removed = generate("edge-removed")
    assert removed.get("capsule.paged.aggregate_consumed_roots", 0) == 0
    edge = next(line for line in (root / "build.ninja").read_text().splitlines()
                if line.startswith("build output:"))
    assert "extra-input" not in edge and sources[0] not in edge

    # The later goal shares a source with all; changing goal order must not
    # reuse the old single-root aggregate as authority for the combined demand.
    changed_goals = generate("shared-goals", ("late-output", "all"))
    assert changed_goals.get("capsule.paged.aggregate_consumed_roots", 0) == 0
    assert (root / "late-output").read_text() == sources[-1] + "\n"

    # A later independent goal must not inherit the aggregate's ownership.
    stats = root / "later-root.jsonl"
    subprocess.run([str(binary), "--emit-ninja=.", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                    f"--stats-json={stats}", "late-output"],
                   cwd=root, env=env, check=True)
    later = {}
    for line in stats.read_text().splitlines():
        later.update(json.loads(line).get("counters", {}))
    print("later-root", json.dumps(later, sort_keys=True), flush=True)
    assert later.get("capsule.paged.aggregate_consumed_roots", 0) == 0
    assert later.get("dependency.authoritative_node_constructions", 0) >= 1
    subprocess.run(["ninja", "-j1", "late-output"], cwd=root, env=env, check=True)
    assert (root / "late-output").read_text() == sources[-1] + "\n"

#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Reject a same-demand target-scope change from a checked partial pair."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="capsule-scope-class-") as directory:
    root = Path(directory)
    # Use the compact trace. A 1,000-source ordinary trace can exceed its
    # byte budget depending on the length of the temporary directory path.
    sources = [f"input-{i:05d}" for i in range(2048)]
    for source in sources:
        (root / source).write_text(source + "\n")
    makefile = (".SUFFIXES:\n.PHONY: all\nall: output\noutput: " +
                " ".join(sources) + "\n\t@cp $< output\n")
    (root / "Makefile").write_text(makefile)
    (root / "output").write_text("old\n")
    env = dict(os.environ, r=str(root))

    def generate(label, admission):
        stats = root / (label + ".jsonl")
        os.utime(root / "output", (1, 1))
        subprocess.run([str(binary), "--emit-ninja=.", "-j1", "--internal-graph-capsules=reuse",
                        "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                        "--internal-capsule-validation=scan", "--internal-capsule-refresh=restart",
                        "--internal-capsule-admission=" + admission,
                        f"--stats-json={stats}", "all"], cwd=root, env=env, check=True)
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        row = json.loads(stats.read_text())
        route = row["converter_route"]
        assert (route["schema"], route["role"], route["validation"], route["monitor"]) == (
            "capsule-converter-route-v4", "external", "scan", "not-selected"), route
        assert route["parent_pid"] == route["request"] == 0, route
        assert row["counters"]["converter.completed_ninja_generations"] == 1, row
        assert route["fact_census"]["by_kind"]["exists"]["unique"] > 0, route
        counters = row["counters"]
        print(label, json.dumps(counters, sort_keys=True), flush=True)
        print(json.dumps({"scope_cost_phase": label, "converter": row}, sort_keys=True),
              flush=True)
        return counters

    seed = generate("seed", "auto")
    assert seed.get("capsule.admission.ordinary_sample_clean") == 1, seed
    capture = generate("capture", "forced")
    assert capture.get("capsule.aggregate.compact_stream_records") == 4 + 6 * len(sources)
    assert capture.get("capsule.admission.clean_seed_class_matched") == 1, capture
    generate("retained", "forced")
    paired = generate("paired", "forced")
    assert paired.get("capsule.admission.partial_pair_bound") == 1, paired
    assert paired.get("capsule.admission.empty_target_scope_class") == 1, paired
    assert paired["capsule.admission.partial_pool_accepted_reserved_bytes"] > 0, paired
    for marker in ("snapshot", "sidecars_unmeasured", "unregistered_unmeasured",
                   "model_unmeasured"):
        assert paired["capsule.admission.partial_pool_" + marker] == 1, paired
    (root / "Makefile").write_text(makefile + "output: LOCAL_SCOPE := changed\n")
    scoped = generate("scope-changed", "forced")
    assert scoped.get("capsule.admission.changed_demand", 0) == 0, scoped
    assert scoped.get("capsule.admission.empty_target_scope_class", 0) == 0, scoped
    assert scoped.get("capsule.admission.partial_pair_bound", 0) == 0, scoped
    assert scoped.get("capsule.admission.cost_candidate_matched", 0) == 0, scoped
    assert scoped.get("capsule.admission.cost_candidate_profitable", 0) == 0, scoped
    assert (root / "output").read_text() == sources[0] + "\n"

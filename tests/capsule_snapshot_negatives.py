#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Diagnostic for the bounded graph-only aggregate action consumer."""

import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile


binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="omktr-aggregate-action-direct-") as name:
    root = Path(name)
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
        "\t@cp source output\n"
    )
    (root / "source").write_text("first\n")
    (root / "output").write_text("old\n")
    os.utime(root / "output", (1, 1))
    env = os.environ.copy()
    env["r"] = str(root)
    for sequence in (1, 2, 3):
        if sequence == 2:
            (root / "source").write_text("second\n")
            os.utime(root / "output", (1, 1))
        if sequence == 3:
            (root / "source").write_text("third\n")
            os.utime(root / "output", (1, 1))
        stats = root / f"stats-{sequence}.jsonl"
        subprocess.run(
            [str(binary), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
             "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena", "--internal-capsule-recipe-identity=full",
             f"--stats-json={stats}", "all"],
            cwd=root, env=env, check=True,
        )
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        assert (root / "output").read_text() == (
            ("first\n", "second\n", "third\n")[sequence - 1]
        )
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line).get("counters", {}))
        print(sequence, json.dumps(counters, sort_keys=True), flush=True)
        if sequence == 1:
            assert counters.get("capsule.paged.aggregate_capture_actions", 0) == 1
            assert counters.get("capsule.admission.ordinary_materialization_ns", 0) > 0
            assert counters.get("capsule.admission.sunk_capture_ns", 0) > 0
            assert counters.get("capsule.admission.ordinary_sample_clean", 0) == 0
        else:
            assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 1
            assert counters.get("capsule.paged.aggregate_consumed_nodes", 0) == 3
            assert counters.get("capsule.snapshot.aggregate_emitted", 0) == 1
            assert counters.get("capsule.component.direct_roots", 0) == 1
            assert counters.get("capsule.component.loaded_pages", 0) == 1
            assert counters.get("capsule.component.index_entries", 0) == 3
            assert counters.get("capsule.component.checked_nodes", 0) == 3
            assert counters.get("capsule.snapshot.native_graph_pages", 0) == 0
            assert counters.get("capsule.snapshot.legacy_record_decodes", 0) == 0
            for counter in ("dependency.authoritative_node_constructions",
                            "recipe_preparation.constructor_entries",
                            "capsule.root_facades", "capsule.store.loaded_records"):
                assert counters.get(counter, 0) == 0, (counter, counters)
            assert counters.get("capsule.paged.aggregate_restage_roots", 0) == 1
            assert counters.get("capsule.admission.final_whole_reuse", 0) == 1
            assert counters.get("capsule.admission.observed_materialization_ns", 0) > 0
            assert counters.get("capsule.admission.recurring_capture_ns", 0) > 0
            assert counters.get("capsule.admission.sunk_capture_ns", 0) == 0
            assert counters.get("capsule.admission.cost_candidate_matched", 0) == 0
        assert counters.get("capsule.admission.summary_checked_capture", 0) == 1
        assert counters.get("capsule.admission.graph_nodes", 0) == 3
        assert counters.get("capsule.admission.graph_edges", 0) == 2
        assert counters.get("capsule.admission.graph_actions", 0) == 1
        assert counters.get("capsule.admission.graph_observations", 0) == 10
        assert counters.get("capsule.admission.record_wire_bytes", 0) == 0
    retained_builds = [line for line in (root / "build.ninja").read_text().splitlines()
                       if line.startswith("build ")]
    subprocess.run(
        [str(binary), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=off",
         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena", "--internal-capsule-recipe-identity=full", "all"],
        cwd=root, env=env, check=True,
    )
    ordinary_builds = [line for line in (root / "build.ninja").read_text().splitlines()
                       if line.startswith("build ")]
    for lines in (retained_builds, ordinary_builds):
        assert lines[0] == "build _kati_always_build_: phony"
        assert lines[1] == "build all: phony _kati_always_build_ output"
        assert len(lines) == 3
        assert lines[2].startswith("build output: ")
        assert " source || " in lines[2]


def negative_case(mode):
    with tempfile.TemporaryDirectory(prefix="omktr-aggregate-refusal-") as name:
        root = Path(name)
        makefile = (
            ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
            "\t@cp source output\n"
        )
        (root / "Makefile").write_text(makefile)
        (root / "source").write_text("payload\n")
        (root / "output").write_text("old\n")
        os.utime(root / "output", (1, 1))
        env = os.environ.copy()
        env["r"] = str(root)

        def convert(label, capsules="reuse"):
            stats = root / f"{label}.jsonl"
            subprocess.run(
                [str(binary), "--emit-ninja=.", "--no-cache", f"--internal-graph-capsules={capsules}",
                 "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena", "--internal-capsule-recipe-identity=full",
                 f"--stats-json={stats}", "all"],
                cwd=root, env=env, check=True,
            )
            counters = {}
            for line in stats.read_text().splitlines():
                counters.update(json.loads(line).get("counters", {}))
            return counters

        convert("seed")
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        warm = convert("warm")
        assert warm.get("capsule.paged.aggregate_consumed_roots", 0) == 1
        if mode == "observer":
            (root / "Makefile").write_text(makefile +
                "\t@printf '%s' '$(.VARIABLES)' > observer\n")
        elif mode == "shape":
            (root / "extra").write_text("extra\n")
            (root / "Makefile").write_text(makefile.replace("all: output", "all: output extra"))
        elif mode == "corrupt":
            packs = list((root / ".kati_recipes").glob(".pack-*"))
            assert len(packs) == 1, packs
            # Published packs are read-only. Allow the fixture's owner to
            # corrupt the bytes, then restore the mode before validation.
            pack = packs[0]
            original_mode = stat.S_IMODE(pack.stat().st_mode)
            pack.chmod(original_mode | stat.S_IWUSR)
            try:
                pack.write_bytes(b"corrupt")
            finally:
                pack.chmod(original_mode)
        elif mode == "candidate":
            (root / "source.c").write_text("new candidate\n")
        elif mode == "candidate_rule":
            (root / "Makefile").write_text(makefile + "source.c:\n")
        elif mode == "scope":
            (root / "Makefile").write_text(makefile + "output: PRIVATE = value\n")
        elif mode == "namespace":
            env["r"] = str(root) + "-changed"
        os.utime(root / "output", (1, 1))
        refused = convert("refused")
        print(mode, json.dumps(refused, sort_keys=True), flush=True)
        assert refused.get("capsule.paged.aggregate_consumed_roots", 0) == 0
        assert refused.get("dependency.authoritative_node_constructions", 0) >= 3
        assert refused.get("capsule.snapshot.aggregate_emitted", 0) == 0
        if mode == "corrupt":
            assert refused.get("capsule.aggregate.admission_proof", 0) == 1
            assert refused.get("capsule.aggregate.admission_emission", 0) == 0
        if mode == "candidate":
            assert refused.get("capsule.aggregate.trace_changed_fact", 0) == 1
            assert refused.get("capsule.snapshot.reference_activated", 0) == 1
            assert refused.get("capsule.snapshot.reference_rolled_back", 0) == 1
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        assert (root / "output").read_text() == "payload\n"
        if mode == "observer":
            observed = (root / "observer").read_bytes()
            assert observed
            os.utime(root / "output", (1, 1))
            convert("ordinary", "off")
            subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
            assert (root / "observer").read_bytes() == observed


for case in ("observer", "shape", "corrupt", "namespace", "candidate",
             "candidate_rule", "scope"):
    negative_case(case)


def dollar_path_case(label):
    with tempfile.TemporaryDirectory(prefix=f"omktr-snapshot-{label}-") as name:
        root = Path(name)
        if label == "dollar":
            tool = root / "omktr$literal"
            shutil.copy2(binary, tool)
            command = [str(tool), "--emit-ninja=.", "--no-cache"]
        else:
            build = root / "build$literal"
            build.mkdir()
            command = [str(binary), f"--emit-ninja={build}", "--no-cache"]
        (root / "Makefile").write_text(
            ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
            "\t@cp source output\n"
        )
        (root / "source").write_text("payload\n")
        (root / "output").write_text("old\n")
        env = dict(os.environ, r=str(root))
        for sequence in (1, 2):
            os.utime(root / "output", (1, 1))
            stats = root / f"{label}-{sequence}.jsonl"
            subprocess.run(
                [*command, "--internal-graph-capsules=reuse",
                 "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                 "--internal-capsule-recipe-identity=full", f"--stats-json={stats}", "all"],
                cwd=root, env=env, check=True,
            )
            counters = {}
            for line in stats.read_text().splitlines():
                counters.update(json.loads(line).get("counters", {}))
            if sequence == 1:
                assert counters.get("capsule.paged.aggregate_capture_actions", 0) == 1
            else:
                assert counters.get("capsule.aggregate.admission_proof", 0) == 1
                assert counters.get("capsule.aggregate.admission_emission", 0) == 0
                assert counters.get("capsule.paged.aggregate_consumed_roots", 0) == 0


dollar_path_case("dollar")
dollar_path_case("dollar-dir")

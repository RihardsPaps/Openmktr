#!/usr/bin/env python3
"""Check packet reuse and fallback when a tagged single root is ineligible."""

import json
import os
from pathlib import Path
import subprocess
import tempfile


def run_case(binary, mode):
    with tempfile.TemporaryDirectory(prefix="omktr-retained-preflight-") as name:
        root = Path(name)
        (root / "source").write_text("payload")
        makefile = (
            ".SUFFIXES:\nroot.cap: source\n\t@printf payload > root.cap\n"
            "other.cap: source\n\t@printf old > $@\n"
        )
        if mode == "observer":
            makefile = makefile.replace(
                "@printf payload > root.cap",
                "@printf payload > root.cap\n\t@printf '%s' '$(.VARIABLES)' > observer",
            )
        (root / "Makefile").write_text(makefile)
        env = os.environ.copy()
        env.pop("r", None)
        if mode == "preset":
            env["r"] = str(root)
        for sequence in range(1, 5 if mode in ("warm", "preset") else 4):
            if sequence == 3:
                if mode == "corrupt":
                    packs = list((root / ".kati_recipes").glob(".pack-*"))
                    assert len(packs) == 1, packs
                    packs[0].write_bytes(b"corrupt")
                (root / "Makefile").write_text(
                    makefile.replace("printf old", "printf new")
                )
            stats = root / f"stats-{sequence}.jsonl"
            args = [
                str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse",
                "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                f"--stats-json={stats}", "root.cap",
            ]
            if mode == "ninja_stats":
                args.insert(2, "--ninja-stats")
            subprocess.run(args, cwd=root, env=env, check=True)
            subprocess.run(["ninja", "-j1", "root.cap"], cwd=root, env=env,
                           check=True)
            assert (root / "root.cap").read_text() == "payload"
            if mode == "observer":
                assert (root / "observer").read_text()
            counters = {}
            events = {}
            for line in stats.read_text().splitlines():
                report = json.loads(line)
                counters.update(report.get("counters", {}))
                events.update(report.get("converter_route", {}).get("events", {}))
            if sequence >= 3:
                print(mode, sequence, json.dumps(counters, sort_keys=True),
                      flush=True)
                assert counters.get("capsule.paged.tagged_roots_admitted", 0) == 0
                assert events["capsule.paged.tagged_roots_consumed"] == 0
                assert events["capsule.paged.tagged_nodes_consumed"] == 0
                if mode in ("warm", "preset", "ninja_stats"):
                    assert counters.get("capsule.paged.reference_staged", 0) == 0
                    assert counters["capsule.root_facades"] == 1
                    assert counters["capsule.accepted_packets"] == 1
                    assert counters["capsule.consumer_entries"] == 1
                    assert counters.get("dependency.authoritative_node_constructions", 0) == 0
                    assert counters.get("recipe_preparation.constructor_entries", 0) == 0
                elif mode == "corrupt":
                    assert counters.get("capsule.invalidated_emission_publication", 0) == 1
                    assert counters.get("recipe_preparation.constructor_entries", 0) == 1
                elif mode == "observer":
                    assert counters.get("dependency.authoritative_node_constructions", 0) > 0


if __name__ == "__main__":
    binary = Path(os.environ["OMKTR_BINARY"]).resolve()
    for case in ("warm", "preset", "ninja_stats", "corrupt", "observer"):
        run_case(binary, case)

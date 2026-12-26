#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Reject a self-consistent replacement of an independently pinned seed."""
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

binary = Path(os.environ["OMKTR_BINARY"]).resolve()
with tempfile.TemporaryDirectory(prefix="capsule-history-") as name:
    root = Path(name)
    sources = [f"input-{i:05d}" for i in range(10000)]
    for source in sources:
        (root / source).write_text(source + "\n")
    (root / "output").write_text("old\n")
    (root / "Makefile").write_text(
        ".SUFFIXES:\n.PHONY: all\nall: output\noutput: " +
        " ".join(sources) + "\n\t@cp $< output\n")
    env = dict(os.environ, r=str(root))

    def generate(label, admission):
        stats = root / (label + ".jsonl")
        os.utime(root / "output", (1, 1))
        subprocess.run([str(binary), "--emit-ninja=.", "-j1", "--internal-graph-capsules=reuse",
                        "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                        "--internal-capsule-validation=scan", "--internal-capsule-refresh=restart",
                        "--internal-capsule-admission=" + admission,
                        f"--stats-json={stats}", "all"],
                       cwd=root, env=env, check=True)
        subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env, check=True)
        counters = {}
        for line in stats.read_text().splitlines():
            counters.update(json.loads(line)["counters"])
        print(label, json.dumps(counters, sort_keys=True), flush=True)
        return counters

    seed_result = generate("seed", "auto")
    assert seed_result.get("capsule.admission.observation_written") == 1
    pointer = next((root / ".omktr-generations").glob("*/current"))
    seed = pointer.resolve()
    capture = generate("capture", "forced")
    assert capture.get("capsule.admission.clean_seed_class_matched") == 1, capture
    receipt_path = pointer.parent / ".admission-observation-v1"
    receipt = bytearray(receipt_path.read_bytes())
    manifest = seed / "manifest"
    old = manifest.stat()
    replacement = seed / "manifest-replacement"
    replacement.write_bytes(manifest.read_bytes())
    os.replace(replacement, manifest)
    st = manifest.stat()
    assert st.st_ino != old.st_ino
    identity = (st.st_dev, st.st_ino, st.st_mode, st.st_size,
                st.st_mtime_ns // 1_000_000_000, st.st_mtime_ns % 1_000_000_000,
                st.st_ctime_ns // 1_000_000_000, st.st_ctime_ns % 1_000_000_000)
    struct.pack_into("=8Q", receipt, 32 + 4096 + 80, *identity)
    digest = 14695981039346656037
    for byte in receipt[:-8]:
        digest = ((digest ^ byte) * 1099511628211) & ((1 << 64) - 1)
    struct.pack_into("=Q", receipt, len(receipt) - 8, digest)
    receipt_path.write_bytes(receipt)
    (root / sources[0]).write_text("changed\n")
    result = generate("replaced", "forced")
    assert result.get("capsule.admission.observation_rejected") == 1, result
    assert result.get("capsule.admission.observation_matched", 0) == 0, result
    assert result.get("capsule.admission.cost_candidate_matched", 0) == 0, result
    assert result.get("capsule.admission.partial_pair_bound", 0) == 0, result
    assert (root / "output").read_text() == "changed\n"

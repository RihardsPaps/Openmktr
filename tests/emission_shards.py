#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Real Ninja generation and mixed immutable/changed emission controls."""

import fcntl
import json
import os
import re
import struct
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

from graph_features import ALL_FEATURES


BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class EmissionShards(unittest.TestCase):
    @unittest.skipUnless(Path("/proc/self/fd").exists(), "Linux fault interposition")
    def test_parallel_script_sync_failure_preserves_generation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            library = root / "faults.so"
            subprocess.run(["clang", "-std=c17", "-shared", "-fPIC",
                            str(Path(__file__).with_name("generation_faults.c")),
                            "-ldl", "-o", str(library)], check=True)
            command = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j8", "--stats-json=stats", "all"]
            makefile = root / "Makefile"
            makefile.write_text("all: ; @true\n")
            subprocess.run(command, cwd=root, check=True, capture_output=True)
            graph = root / "build.ninja"
            old = graph.resolve()
            targets = " ".join(f"out{i}" for i in range(96))
            makefile.write_text(f"all: {targets}\n{targets}:\n"
                                "\t@printf '%s' '" + "x" * 4200 + "' > $@\n")
            failed = subprocess.run(command, cwd=root, capture_output=True,
                                    env=dict(os.environ, LD_PRELOAD=str(library),
                                             OMKTR_TEST_GENERATION_FAULT="script-sync"))
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(b"cannot sync immutable graph object", failed.stderr)
            self.assertEqual(graph.resolve(), old)
            subprocess.run(command, cwd=root, check=True, capture_output=True)
            self.assertNotEqual(graph.resolve(), old)
            self.assertTrue(any(json.loads(line)["counters"].get(
                "generation.parallel_object_syncs", 0) >= 96
                for line in (root / "stats").read_text().splitlines()))

    def test_regular_wrapper_keeps_eager_generation_validation(self):
        with tempfile.TemporaryDirectory(prefix="omktr-wrapper-eager-") as tmp:
            root = Path(tmp)
            (root / "Makefile").write_text(
                ".PHONY: all\nall: output\noutput:\n\t@printf generated > output\n")
            subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-emission-shards=force", "all"],
                           cwd=root, check=True, capture_output=True, timeout=120)
            public = root / "build.ninja"
            generation = public.resolve().parent
            public.unlink()
            public.write_text("rule write\n  command = printf wrapper > output\n"
                              "build output: write\ndefault output\n")
            subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root,
                           check=True, capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "wrapper")
            (root / "output").unlink()
            next(generation.glob(".omktr-emission-leaf-*")).unlink()
            result = subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root,
                                    capture_output=True, text=True, timeout=120)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse((root / "output").exists())

    def test_owned_launcher_refuses_missing_or_malformed_shard(self):
        for missing in (True, False):
            with self.subTest(missing=missing), tempfile.TemporaryDirectory(
                    prefix="omktr-owned-invalid-") as tmp:
                root = Path(tmp)
                (root / "Makefile").write_text(
                    ".PHONY: all\nall: output\noutput:\n\t@printf correct > output\n")
                subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-emission-shards=force", "all"],
                               cwd=root, check=True, capture_output=True, timeout=120)
                generation = (root / "build.ninja").resolve().parent
                leaf = next(generation.glob(".omktr-emission-leaf-*"))
                if missing:
                    leaf.unlink()
                else:
                    leaf.chmod(0o600)
                    leaf.write_text("invalid generated shard\n")
                    leaf.chmod(0o400)
                result = subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root,
                                        capture_output=True, text=True, timeout=120)
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertFalse((root / "output").exists())

    def test_owned_budget_refuses_before_publication(self):
        with tempfile.TemporaryDirectory(prefix="omktr-owned-budget-") as tmp:
            root = Path(tmp)
            makefile = root / "Makefile"
            makefile.write_text(".PHONY: all\nall: output\noutput:\n\t@printf old > output\n")
            args = [str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-emission-shards=force", "all"]
            subprocess.run(args, cwd=root, check=True, capture_output=True, timeout=120)
            first = (root / "build.ninja").resolve().parent
            self.assertTrue((first / ".omktr-shard-manifest").exists())
            makefile.write_text(".PHONY: all\nall: output\noutput:\n\t@printf new > output\n")
            env = dict(os.environ, OMKTR_TEST_OWNED_INPUT="small-budget")
            result = subprocess.run(args, cwd=root, env=env, capture_output=True,
                                    text=True, timeout=120)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("generation not published", result.stdout + result.stderr)
            self.assertEqual((root / "build.ninja").resolve().parent, first)
            subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root,
                           check=True, capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "old")

    def test_unavailable_owned_opener_uses_inline_emission(self):
        with tempfile.TemporaryDirectory(prefix="omktr-owned-inline-") as tmp:
            root = Path(tmp)
            (root / "Makefile").write_text(
                ".PHONY: all\nall: output\noutput:\n\t@printf inline > output\n")
            env = dict(os.environ, OMKTR_TEST_OWNED_INPUT="child-unavailable")
            subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-emission-shards=force", "all"],
                           cwd=root, env=env, check=True, capture_output=True, timeout=120)
            generation = (root / "build.ninja").resolve().parent
            self.assertFalse((generation / ".omktr-shard-manifest").exists())
            self.assertNotIn("include ${omktr_emission_dir}/",
                             (generation / "build.ninja").read_text())
            subprocess.run(["ninja", "-j1"], cwd=root, check=True,
                           capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "inline")
            (root / "output").unlink()
            subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root,
                           check=True, capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "inline")

    def test_shared_draft_pressure_uses_inline_emission(self):
        with tempfile.TemporaryDirectory(prefix="omktr-shard-draft-full-") as tmp:
            root = Path(tmp)
            stats = root / "stats.jsonl"
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\noutput:\n"
                "\t@printf '%s' inline > output\n")
            args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-emission-shards=force",
                    f"--stats-json={stats}", "all"]
            pressure = dict(os.environ, OMKTR_TEST_OWNED_INPUT="shared-draft-full")
            subprocess.run(args, cwd=root, env=pressure, check=True,
                           capture_output=True, timeout=120)
            counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
            self.assertEqual(counters.get("emission.shards.draft_capacity_refused"), 1)
            held = counters.get("emission.shards.test_held_draft_capacity")
            self.assertEqual(held, 16 * 1024 * 1024)
            print(json.dumps({"draft_capacity_held_at_refusal": held}), flush=True)
            generation = (root / "build.ninja").resolve().parent
            self.assertFalse((generation / ".omktr-shard-manifest").exists())
            self.assertNotIn("include ${omktr_emission_dir}/",
                             (generation / "build.ninja").read_text())
            for command in (["ninja", "-j1"], ["sh", "./ninja.sh", "-j1"],
                            [str(BINARY), "-j1", "all"]):
                subprocess.run(command, cwd=root, check=True, capture_output=True,
                               timeout=120)
                self.assertEqual((root / "output").read_text(), "inline")
                (root / "output").unlink()

    def test_shared_capacity_packed_graph_and_owned_emission(self):
        with (tempfile.TemporaryDirectory(prefix="omktr-packed-owned-shards-") as tmp,
              tempfile.TemporaryDirectory(prefix="omktr-packed-shard-controls-") as controls):
            root = Path(tmp)
            marker = Path(controls) / "draft-pressure"
            env = dict(os.environ, OMKTR_TEST_OWNED_INPUT="shared-draft-full",
                       OMKTR_TEST_OWNED_INPUT_MARKER=str(marker))
            sources = [f"input-{index:03}" for index in range(128)]
            for source in sources:
                (root / source).write_text(source + "\n")
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\noutput: " +
                " ".join(sources) + "\n\t@cp $< output\n")
            (root / "output").write_text("old\n")
            stats = root / "stats.jsonl"
            args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-emission-shards=force",
                    "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                    "--internal-capsule-recipe-identity=full", "--internal-capsule-validation=scan",
                    "--internal-capsule-refresh=restart", "--internal-capsule-admission=forced",
                    f"--stats-json={stats}", "all"]

            def generate():
                stats.unlink(missing_ok=True)
                os.utime(root / "output", (1, 1))
                subprocess.run(args, cwd=root, env=env, check=True,
                               capture_output=True, timeout=120)
                generation = (root / "build.ninja").resolve().parent
                self.assertTrue((generation / ".omktr-shard-manifest").is_file())
                subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root, env=env, check=True,
                               capture_output=True, timeout=120)
                counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
                self.assertEqual(counters.get("emission.shards.owned_publication_checks"), 1)
                graph_charge = counters.get("emission.shards.owned_budget_charged", 0)
                others = counters.get("emission.shards.other_accepted_capacity", 0)
                draft = counters.get("emission.shards.shared_draft_at_preflight", 0)
                self.assertGreater(graph_charge, 0)
                self.assertGreater(others, 0)
                self.assertLessEqual(graph_charge + others, 128 * 1024 * 1024)
                self.assertGreater(draft, 0)
                self.assertLessEqual(draft, 16 * 1024 * 1024)
                print(json.dumps(dict(generation=generation.name, counters=counters),
                                 sort_keys=True), flush=True)
                return counters

            cold = generate()
            self.assertGreater(cold.get("capsule.paged.streamed_stage_pages", 0), 0)
            self.assertEqual((root / "output").read_text(), "input-000\n")
            for value in ("updated\n", "updated again\n"):
                (root / sources[0]).write_text(value)
                warm = generate()
                self.assertEqual(warm.get("capsule.paged.aggregate_consumed_nodes"), 130)
                self.assertEqual(warm.get("capsule.paged.bounded_reference_staged"), 1)
                self.assertEqual((root / "output").read_text(), value)

            stats.unlink()
            (root / sources[0]).write_text("inline under draft pressure\n")
            os.utime(root / "output", (1, 1))
            prior = (root / "build.ninja").resolve().parent
            # Keep the exact conversion environment and invocation. Only the
            # separate test-control directory changes at this pressure step.
            marker.touch()
            subprocess.run(args, cwd=root, env=env, check=True,
                           capture_output=True, timeout=120)
            selected = (root / "build.ninja").resolve().parent
            counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
            print(json.dumps(dict(generation=selected.name, prior=prior.name,
                                  counters=counters), sort_keys=True), flush=True)
            self.assertNotEqual(selected, prior)
            self.assertTrue((prior / ".omktr-shard-manifest").is_file())
            self.assertFalse((selected / ".omktr-shard-manifest").exists())
            self.assertTrue((selected / ".omktr-recipe-descriptors").is_file())
            self.assertEqual(counters.get("emission.shards.draft_capacity_refused"), 1)
            self.assertEqual(counters.get("emission.shards.test_held_draft_capacity"),
                             16 * 1024 * 1024)
            self.assertEqual(counters.get("capsule.paged.aggregate_consumed_nodes"), 130)
            self.assertEqual(counters.get("capsule.paged.bounded_reference_staged"), 1)
            self.assertGreater(counters.get("capsule.paged.recipe_authority_draft_reserved", 0), 0)
            self.assertNotIn("capsule.admission.changed_environment", counters)
            self.assertEqual(counters.get("emission.shards.owned_publication_checks", 0), 0)
            subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root, env=env, check=True,
                           capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "inline under draft pressure\n")

            marker.write_text("also fill the draft pool before retained replay")
            stats.unlink()
            (root / sources[0]).write_text("ordinary under authority pressure\n")
            os.utime(root / "output", (1, 1))
            subprocess.run(args, cwd=root, env=env, check=True,
                           capture_output=True, timeout=120)
            selected = (root / "build.ninja").resolve().parent
            counters = json.loads(stats.read_text().splitlines()[-1])["counters"]
            print(json.dumps(dict(generation=selected.name, counters=counters),
                             sort_keys=True), flush=True)
            self.assertEqual(counters.get("capsule.paged.recipe_authority_draft_refused"), 1)
            self.assertEqual(counters.get("capsule.paged.aggregate_consumed_nodes", 0), 0)
            self.assertEqual(counters.get("dependency.authoritative_node_constructions"), 130)
            self.assertFalse((selected / ".omktr-shard-manifest").exists())
            self.assertFalse((selected / ".omktr-recipe-descriptors").exists())
            subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root, env=env, check=True,
                           capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "ordinary under authority pressure\n")

    @unittest.skipUnless(Path("/proc/self/fd").is_dir(), "requires procfs")
    def test_owned_launch_survives_next_publication(self):
        with tempfile.TemporaryDirectory(prefix="omktr-owned-launch-") as tmp:
            root = Path(tmp)
            fifo = root / "continue"
            os.mkfifo(fifo)
            makefile = root / "Makefile"
            makefile.write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\noutput:\n"
                "\t@printf ready > ready; read value < continue; "
                "printf old > output\n")
            args = [str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-emission-shards=force", "all"]
            subprocess.run(args, cwd=root, check=True, capture_output=True, timeout=120)
            first = (root / "build.ninja").resolve().parent
            self.assertTrue(list(first.glob(".omktr-emission-leaf-*")))
            native = (BINARY.parent / "out" /
                      ("sanitized" if BINARY.name.endswith("-sanitized") else "") /
                      "ninja_test")
            stats = root / "owned-reader-stats.jsonl"
            subprocess.run([str(native), "--owned-graph-check", str(first),
                            "build.ninja", str(stats)], cwd=root, check=True,
                           capture_output=True, timeout=120)
            before, after = (json.loads(row)["counters"]
                             for row in stats.read_text().splitlines())
            self.assertEqual(before.get("emission.shards.data_file_reads", 0), 0)
            self.assertEqual(after.get("emission.shards.data_file_reads", 0),
                             len(list(first.glob(".omktr-emission-*"))))
            print(json.dumps({"native_owned_reader": after}), flush=True)
            with subprocess.Popen(["sh", "./ninja.sh", "-j1"], cwd=root,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as child:
                try:
                    deadline = time.monotonic() + 30
                    while not (root / "ready").exists() and time.monotonic() < deadline:
                        self.assertIsNone(child.poll(), child.stdout.read() if child.poll() is not None else b"")
                        time.sleep(.01)
                    self.assertTrue((root / "ready").exists(), "recipe did not start")
                    pending = [child.pid]
                    owned = None
                    while pending:
                        pid = pending.pop()
                        proc = Path("/proc") / str(pid)
                        try:
                            pending.extend(int(item) for item in
                                           (proc / "task" / str(pid) / "children").read_text().split())
                            for fd in (proc / "fd").iterdir():
                                if "memfd:omktr-owned-graph" in os.readlink(fd):
                                    owned = fd
                                    break
                        except FileNotFoundError:
                            continue
                        if owned:
                            break
                    self.assertIsNotNone(owned, "launcher did not retain owned graph")
                    with owned.open("rb") as graph:
                        old_graph = graph.read()
                        seals = fcntl.fcntl(graph, fcntl.F_GET_SEALS)
                    self.assertEqual(seals & (fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW |
                                              fcntl.F_SEAL_SHRINK),
                                     fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW |
                                     fcntl.F_SEAL_SHRINK)
                    self.assertIn(b"printf old", old_graph)
                    makefile.write_text(
                        ".SUFFIXES:\n.PHONY: all\nall: output\noutput:\n"
                        "\t@printf new > output\n")
                    subprocess.run(args, cwd=root, check=True, capture_output=True, timeout=120)
                    self.assertNotEqual(first, (root / "build.ninja").resolve().parent)
                    self.assertEqual(owned.read_bytes(), old_graph)
                    with fifo.open("w") as release:
                        release.write("continue\n")
                    output, _ = child.communicate(timeout=120)
                    self.assertEqual(child.returncode, 0, output)
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.communicate()
            self.assertEqual((root / "output").read_text(), "old")
            (root / "output").unlink()
            subprocess.run(["sh", "./ninja.sh", "-j1"], cwd=root,
                           check=True, capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "new")

    def test_reuse_edit_delete_and_reopen(self):
        with tempfile.TemporaryDirectory(prefix="omktr emission shards ") as tmp:
            root = Path(tmp)
            outputs = [f"unit-{i:04}.out" for i in range(2300)]
            edited, deleted, added = outputs[1100], outputs[700], "new-unit.out"
            added_index = 720
            version = "one"
            missing = replacement = False
            steps = 0

            def command(args, check=True):
                result = subprocess.run(args, cwd=root, text=True, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, timeout=180)
                if check:
                    self.assertEqual(result.returncode, 0, result.stdout)
                else:
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                return result.stdout

            def makefile():
                demand = outputs.copy()
                if missing:
                    demand.remove(deleted)
                if replacement:
                    demand.insert(added_index, added)
                lines = [".SUFFIXES:", ".PHONY: all",
                         "all: " + " ".join(demand)]
                for output in outputs + [added]:
                    if (output == deleted and missing) or (output == added and not replacement):
                        lines.extend(("# absent target", "# absent recipe"))
                        continue
                    value = version if output == edited else "one"
                    lines.extend((
                        f"{output}:",
                        f"\t@printf '%s\\n' '{value}' > $@; printf '%s\\n' '$@' >> actions",
                    ))
                (root / "Makefile").write_text("\n".join(lines) + "\n")

            def generate(shards=True):
                nonlocal steps
                steps += 1
                stats = root / f"stats-{steps}.jsonl"
                args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", *ALL_FEATURES,
                        "--internal-incremental-emission=reuse", "--internal-resolved-subgraphs=reuse",
                        f"--stats-json={stats}", "all"]
                if shards:
                    args.insert(-1, "--internal-emission-shards=force")
                command(args)
                counters = {}
                for row in stats.read_text().splitlines():
                    for name, value in json.loads(row).get("counters", {}).items():
                        counters[name] = counters.get(name, 0) + value
                print(steps, json.dumps({k: v for k, v in counters.items()
                                         if "emission" in k}, sort_keys=True), flush=True)
                return counters, (root / "build.ninja").resolve().parent

            def targets(graph):
                result = command(["ninja", "-f", str(graph), "-t", "targets", "all"])
                return {line.split(": ", 1)[0] for line in result.splitlines()}

            def build(*names):
                command(["sh", "./ninja.sh", "-j1", *names])

            for output in outputs:
                (root / output).write_text("initial\n")
            makefile()
            initial, old = generate()
            expected = initial.get("emission.shards.leaves_written", 0)
            self.assertGreaterEqual(expected, 9, initial)
            self.assertGreaterEqual(initial.get("emission.shards.index_written", 0), 2, initial)
            self.assertIn("include ${omktr_emission_dir}/", (old / "build.ninja").read_text())
            old_targets = targets(old / "build.ninja")
            self.assertTrue(set(outputs) <= old_targets)
            for target in outputs[:3]:
                (root / target).unlink()
            build(*outputs[:3])
            self.assertEqual((root / "actions").read_text().splitlines(), outputs[:3])

            with (old / ".lease").open("a+b") as lease:
                fcntl.flock(lease, fcntl.LOCK_SH)
                warm, _ = generate()
                self.assertEqual(warm.get("emission.shards.leaves_reused", 0), expected, warm)
                self.assertEqual(warm.get("emission.shards.bytes_materialized", 0), 0, warm)
                self.assertEqual(warm.get("emission.cache.bytes_serialized", 0), 0, warm)
                self.assertGreater(warm.get("emission.cache.bytes_retained_encoded", 0), 0, warm)
                self.assertEqual(warm.get("emission.shards.files_written", 0), 0, warm)

                version = "two"
                makefile()
                edit, current = generate()
                self.assertEqual(edit.get("emission.shards.leaves_written", 0), 1, edit)
                self.assertEqual(edit.get("emission.shards.leaves_reused", 0), expected - 1, edit)
                self.assertEqual(edit.get("emission.shards.index_written", 0), 0, edit)
                self.assertEqual(targets(current / "build.ninja"), old_targets)
                (root / edited).unlink()
                build(edited)
                self.assertEqual((root / edited).read_text(), "two\n")

                missing = replacement = True
                makefile()
                changed, current = generate()
                self.assertGreaterEqual(changed.get("emission.shards.leaves_reused", 0),
                                        expected - 3, changed)
                selected = targets(current / "build.ninja")
                self.assertNotIn(deleted, selected)
                self.assertIn(added, selected)
                build(added)
                self.assertEqual((root / added).read_text(), "one\n")
                self.assertEqual((root / "actions").read_text().splitlines(),
                                 [*outputs[:3], edited, added])

                victim = next(p for p in current.glob(".omktr-emission-leaf-*")
                              if f"build {edited}:" in p.read_text())
                metadata = victim.stat()
                original = victim.read_bytes()
                damaged = original.replace(b"two", b"six", 1)
                self.assertNotEqual(damaged, original)
                self.assertEqual(len(damaged), len(original))
                victim.chmod(0o644)
                victim.write_bytes(damaged)
                victim.chmod(metadata.st_mode & 0o777)
                os.utime(victim, ns=(metadata.st_atime_ns, metadata.st_mtime_ns))
                self.assertEqual(victim.stat().st_ino, metadata.st_ino)
                output = root / edited
                output_mtime = output.stat().st_mtime_ns
                actions = [*outputs[:3], edited, added]
                action_log = root / "actions"
                refusal = "cannot own generated shard inputs; regenerate the Ninja graph"
                refused = command(["sh", "./ninja.sh", "-j1", edited], check=False)
                self.assertEqual(refused.strip(), refusal)
                self.assertEqual(output.read_bytes(), b"two\n")
                self.assertEqual(output.stat().st_mtime_ns, output_mtime)
                self.assertEqual(action_log.read_text().splitlines(), actions)

                repaired, current = generate()
                self.assertGreaterEqual(repaired.get("emission.shards.leaves_written", 0), 1)
                self.assertEqual(targets(current / "build.ninja"), selected)
                output.unlink()
                build(edited)
                actions.append(edited)
                self.assertEqual(output.read_bytes(), b"two\n")
                self.assertEqual(action_log.read_text().splitlines(), actions)

                victim = next(p for p in current.glob(".omktr-emission-index-*"))
                victim.unlink()
                output.unlink()
                refused = command(["sh", "./ninja.sh", "-j1", edited], check=False)
                self.assertEqual(refused.strip(), refusal)
                self.assertFalse(output.exists())
                self.assertEqual(action_log.read_text().splitlines(), actions)

                repaired, current = generate()
                self.assertGreaterEqual(repaired.get("emission.shards.index_written", 0), 1)
                self.assertEqual(targets(current / "build.ninja"), selected)
                build(edited)
                actions.append(edited)
                self.assertEqual(output.read_bytes(), b"two\n")
                self.assertEqual(action_log.read_text().splitlines(), actions)

                _, ordinary = generate(False)
                self.assertEqual(targets(ordinary / "build.ninja"), selected)
                self.assertEqual(targets(old / "build.ninja"), old_targets)
                self.assertIn(deleted, old_targets)
                self.assertNotIn(added, old_targets)
                (root / deleted).unlink()
                command(["sh", str(old / "ninja.sh"), "-j1", deleted])
                self.assertEqual((root / deleted).read_text(), "one\n")

    def test_bounded_ordered_index_splices(self):
        with tempfile.TemporaryDirectory(prefix="omktr-shard-splice-") as tmp:
            root = Path(tmp)
            names = [f"unit-{i:05}.out" for i in range(12288)]
            inserted = "unit-inserted.out"
            stats = root / "stats.jsonl"
            args = [str(BINARY), "--emit-ninja=.", "-j1", *ALL_FEATURES,
                    "--internal-incremental-emission=reuse", "--internal-resolved-subgraphs=reuse",
                    f"--stats-json={stats}", "all"]

            def run(*args):
                result = subprocess.run(args, cwd=root, encoding="utf-8",
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=240)
                self.assertEqual(result.returncode, 0, result.stdout)
                return result.stdout

            def generation(demand, shards=True, move_definition=None):
                lines = [".SUFFIXES:", ".PHONY: all", "all: " + " ".join(demand)]
                definitions = sorted(demand)
                if move_definition:
                    definitions.remove(move_definition)
                    definitions.insert(0, move_definition)
                for name in definitions:
                    lines.extend((f"{name}:",
                                  "\t@printf '%s\\n' '$(MSG)' > $@; printf '%s\\n' '$@' >> actions"))
                (root / "Makefile").write_text("\n".join(lines) + "\n")
                stats.unlink(missing_ok=True)
                run(*args, *(["--internal-emission-shards=force"] if shards else []))
                counters = {}
                for row in stats.read_text().splitlines():
                    for name, value in json.loads(row).get("counters", {}).items():
                        counters[name] = counters.get(name, 0) + value
                print(json.dumps({k: v for k, v in counters.items()
                                  if "emission" in k}, sort_keys=True), flush=True)
                directory = (root / "build.ninja").resolve().parent
                leaves = {item.name: item for item in directory.glob(".omktr-emission-leaf-*")}
                indexes = {item.name: item.read_bytes()
                           for item in directory.glob(".omktr-emission-index-*")}
                targets = run("ninja", "-f", str(directory / "build.ninja"),
                              "-t", "targets", "all")
                return counters, leaves, indexes, targets

            initial, old_leaves, old_indexes, old_order = generation(names)
            self.assertGreaterEqual(len(old_leaves), 48, initial)
            self.assertGreaterEqual(len(old_indexes), 7, initial)
            self.assertEqual(initial.get("emission.shards.data_file_reads"),
                             len(old_leaves) + len(old_indexes), initial)
            self.assertEqual(initial.get("emission.shards.launch_files_checked", 0),
                             0, initial)
            inserted_names = names.copy()
            inserted_names.insert(50, inserted)
            added, leaves, indexes, order = generation(inserted_names)
            added_leaves = set(leaves) - set(old_leaves)
            self.assertEqual(len(leaves), len(old_leaves) + 1)
            self.assertEqual(len(added_leaves), 1)
            self.assertLessEqual(added.get("emission.shards.index_written", 0), 3, added)
            self.assertGreaterEqual(
                sum(old_indexes.get(name) == data for name, data in indexes.items()),
                len(old_indexes) - 2)
            self.assertIn(inserted + ": ", order)
            self.assertNotIn(inserted + ": ", old_order)

            overflow = re.findall(r"^build (unit-[^: ]+):",
                                  leaves[added_leaves.pop()].read_text(), re.MULTILINE)
            self.assertEqual(len(overflow), 1, overflow)
            inserted_names.remove(overflow[0])
            removed, smaller, _, order = generation(inserted_names)
            self.assertEqual(len(smaller), len(old_leaves))
            self.assertLessEqual(removed.get("emission.shards.index_written", 0), 3, removed)
            self.assertNotIn(overflow[0] + ": ", order)
            self.assertEqual(removed.get("incremental emission rendered", 0), 0, removed)
            self.assertEqual(removed.get("emission.cache.bytes_serialized", 0), 0, removed)

            moved = names[6200]
            inserted_names.remove(moved)
            inserted_names.insert(630, moved)
            change, _, _, sharded_order = generation(inserted_names, move_definition=moved)
            self.assertEqual(change.get("incremental emission rendered", 0), 0, change)
            self.assertLessEqual(change.get("emission.shards.index_written", 0), 4, change)
            run("sh", "./ninja.sh", "-j1", inserted, moved)
            self.assertEqual((root / "actions").read_text().splitlines(), [inserted, moved])
            sharded_actions = (root / "actions").read_bytes()
            sharded_outputs = [(root / name).read_bytes() for name in (inserted, moved)]
            _, _, _, ordinary_order = generation(inserted_names, shards=False)
            self.assertEqual([line.split(": ", 1)[0] for line in sharded_order.splitlines()],
                             [line.split(": ", 1)[0] for line in ordinary_order.splitlines()])
            for name in (inserted, moved, "actions"):
                (root / name).unlink()
            run("sh", "./ninja.sh", "-j1", inserted, moved)
            self.assertEqual((root / "actions").read_bytes(), sharded_actions)
            self.assertEqual([(root / name).read_bytes() for name in (inserted, moved)],
                             sharded_outputs)


    def test_nested_ordinary_ninja_does_not_inherit_shard_authority(self):
        with tempfile.TemporaryDirectory(prefix="omktr-nested-authority-") as tmp:
            root = Path(tmp)
            child = root / "child"
            child.mkdir()
            (child / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: result\n"
                "result:\n\t@printf child > result\n")
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: parent\n"
                "parent:\n\t@ninja -C child -j1 all && printf parent > parent\n")
            env = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")

            def run(args, cwd=root):
                return subprocess.run(args, cwd=cwd, env=env, text=True,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      timeout=120)

            nested = run([str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "all"], child)
            self.assertEqual(nested.returncode, 0, nested.stdout)
            self.assertTrue(list((child / ".recipes").glob("*.packed-*")))
            parent = run([str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-emission-shards=force", "all"])
            self.assertEqual(parent.returncode, 0, parent.stdout)
            direct = run(["ninja", "-j1", "all"])
            self.assertNotEqual(direct.returncode, 0, direct.stdout)
            self.assertIn("sharded recipe requires the generation launcher", direct.stdout)
            self.assertFalse((child / "result").exists())
            launched = run(["sh", "./ninja.sh", "-j1", "all"])
            self.assertEqual(launched.returncode, 0, launched.stdout)
            self.assertEqual((root / "parent").read_text(), "parent")
            self.assertEqual((child / "result").read_text(), "child")

    def test_large_workspace_selective_recipe_authority(self):
        with tempfile.TemporaryDirectory(prefix="omktr-shard-authority-") as tmp:
            root = Path(tmp)
            names = [f"unit-{i:05}.out" for i in range(12288)]
            selected = [names[0], names[len(names) // 2], names[-1]]
            lines = [".SUFFIXES:", ".PHONY: all", "all: " + " ".join(names)]
            for name in names:
                lines.extend((f"{name}:",
                              "\t@printf '%s\\n' '$@' > $@; echo '$@' >> actions"))
            (root / "Makefile").write_text("\n".join(lines) + "\n")
            env = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")

            def run(args):
                result = subprocess.run(args, cwd=root, env=env, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=240)
                self.assertEqual(result.returncode, 0, result.stdout)
                return result.stdout

            stats = root / "stats.jsonl"
            args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-emission-shards=force",
                    *ALL_FEATURES, "--internal-incremental-emission=reuse",
                    "--internal-resolved-subgraphs=reuse", f"--stats-json={stats}", "all"]
            run(args)
            reordered = names.copy()
            reordered.insert(630, reordered.pop(6200))
            lines[2] = "all: " + " ".join(reordered)
            (root / "Makefile").write_text("\n".join(lines) + "\n")
            stats.unlink()
            run(args)
            counters = {}
            for row in stats.read_text().splitlines():
                for name, value in json.loads(row).get("counters", {}).items():
                    counters[name] = counters.get(name, 0) + value
            self.assertEqual(counters.get("incremental emission rendered", 0), 0, counters)
            self.assertEqual(counters.get("incremental emission hits", 0), len(names), counters)
            generation = (root / "build.ninja").resolve().parent
            manifest = (generation / ".omktr-recipe-descriptors").read_bytes()
            self.assertIn(b"recipe-descriptor-manifest-v3", manifest)
            descriptors = list((root / ".recipes").glob("*.packed-*"))
            self.assertEqual(len(descriptors), len(names))
            packs = {os.readlink(path).split(":")[1] for path in descriptors}
            self.assertLess(len(packs), len(descriptors))
            direct = subprocess.run(["ninja", "-j1", selected[0]], cwd=root,
                                    env=env, text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, timeout=240)
            self.assertNotEqual(direct.returncode, 0, direct.stdout)
            self.assertIn("sharded recipe requires the generation launcher", direct.stdout)
            self.assertFalse((root / "actions").exists())
            run(["sh", "./ninja.sh", "-j1", *selected])
            self.assertEqual((root / "actions").read_text().splitlines(), selected)
            for name in selected:
                self.assertEqual((root / name).read_text(), name + "\n")

            # A validly framed parent must not omit either v2 authority file.
            parent = generation / "manifest"
            original = parent.read_bytes()

            def unframe(data):
                fields = []
                while data:
                    length, = struct.unpack("<Q", data[:8])
                    fields.append(data[8:8 + length])
                    data = data[8 + length:]
                return fields

            def frame(value):
                return struct.pack("<Q", len(value)) + value

            magic, _, payload = unframe(original)
            fields = unframe(payload)
            self.assertEqual(fields[0], b"generation-v2")
            artifacts = list(zip(fields[1::2], fields[2::2]))
            required = {b".omktr-shard-manifest", b".omktr-recipe-descriptors"}
            self.assertTrue(required <= {name for name, _ in artifacts})
            for omitted in ({name} for name in required):
                altered = frame(fields[0]) + b"".join(
                    frame(name) + frame(identity) for name, identity in artifacts
                    if name not in omitted)
                digest = 14695981039346656037
                for byte in altered:
                    digest = ((digest ^ byte) * 1099511628211) & ((1 << 64) - 1)
                parent.write_bytes(frame(magic) + frame(str(digest).encode()) + frame(altered))
                failed = subprocess.run(["sh", "./ninja.sh", "-j1", selected[0]],
                                        cwd=root, env=env, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=240)
                self.assertNotEqual(failed.returncode, 0, failed.stdout)
                self.assertIn("invalid generation", failed.stdout)
            parent.write_bytes(original)

    @unittest.skipUnless(Path("/proc/self/fd").exists(), "Linux fault interposition")
    def test_publication_faults_preserve_complete_graph(self):
        with tempfile.TemporaryDirectory(prefix="omktr-shard-fault-") as tmp:
            root = Path(tmp)
            targets = [f"p{i}.out" for i in range(300)]
            library = root / "faults.so"
            source = Path(__file__).with_name("generation_faults.c")
            subprocess.run(["clang", "-std=c17", "-O2", "-shared", "-fPIC",
                            str(source), "-ldl", "-o", str(library)], check=True)
            args = [str(BINARY), "--emit-ninja=.", "-j1", "--internal-emission-shards=force",
                    *ALL_FEATURES, "--internal-incremental-emission=reuse",
                    "--internal-resolved-subgraphs=reuse", "all"]

            def convert(env=None, regen=False):
                return subprocess.run([*args, *([] if regen else ["--no-cache"])],
                                      cwd=root, env=env, text=True,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      timeout=180)

            def graph(path):
                return subprocess.run(["ninja", "-f", str(path), "-t", "targets", "all"],
                                      cwd=root, check=True, text=True,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout

            def makefile(value):
                lines = [".SUFFIXES:", ".PHONY: all", "all: " + " ".join(targets)]
                for output in targets:
                    lines.extend((f"{output}:", f"\t@printf '%s' '{value}' > $@"))
                (root / "Makefile").write_text("\n".join(lines) + "\n")

            makefile("old")
            for revision in range(4):
                with (root / "Makefile").open("a") as stream:
                    stream.write(f"# comment {revision}\n")
                result = convert(regen=True)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertNotIn("No need to regenerate", result.stdout)
            old = (root / "build.ninja").resolve()
            generations = list(old.parent.parent.glob("g-*"))
            self.assertLess(len(generations), 4, generations)
            clean = convert(regen=True)
            self.assertEqual(clean.returncode, 0, clean.stdout)
            self.assertIn("No need to regenerate", clean.stdout)
            self.assertEqual((root / "build.ninja").resolve(), old)
            marker = root / "same-input-failure"
            failed = convert(dict(os.environ, LD_PRELOAD=str(library),
                                  OMKTR_TEST_GENERATION_FAULT="manifest-rename",
                                  OMKTR_TEST_FAULT_MARKER=str(marker)))
            self.assertEqual(failed.returncode, 1, failed.stdout)
            self.assertEqual(marker.read_text(), "manifest-rename")
            clean = convert(regen=True)
            self.assertEqual(clean.returncode, 0, clean.stdout)
            self.assertIn("No need to regenerate", clean.stdout)
            self.assertEqual((root / "build.ninja").resolve(), old)
            old_graph = graph(old)
            old_leaf = {path.name: path.read_bytes()
                        for path in old.parent.glob(".omktr-emission-leaf-*")}
            self.assertGreaterEqual(len(old_leaf), 2)
            makefile("new")
            with (old.parent / ".lease").open("a+b") as lease:
                fcntl.flock(lease, fcntl.LOCK_SH)
                for phase in ("emission-leaf-sync", "emission-index-sync",
                              "emission-manifest-rename", "manifest-rename", "current-rename",
                              "post-current-rename"):
                    marker = root / phase
                    env = dict(os.environ, LD_PRELOAD=str(library),
                               OMKTR_TEST_GENERATION_FAULT=phase,
                               OMKTR_TEST_FAULT_MARKER=str(marker))
                    failed = convert(env)
                    self.assertNotEqual(failed.returncode, 0, failed.stdout)
                    self.assertEqual(marker.read_text(), phase)
                    current = (root / "build.ninja").resolve()
                    if phase == "post-current-rename":
                        self.assertNotEqual(current, old)
                        self.assertEqual(failed.returncode, 91)
                        self.assertEqual(graph(current), old_graph)
                        subprocess.run(["sh", "./ninja.sh", "-j1", targets[0]], cwd=root, check=True,
                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                        self.assertEqual((root / targets[0]).read_text(), "new")
                    else:
                        self.assertEqual(current, old)
                    self.assertEqual(graph(old), old_graph)
                    self.assertEqual({path.name: path.read_bytes()
                                      for path in old.parent.glob(".omktr-emission-leaf-*")},
                                     old_leaf)

                marker = root / "emission-link"
                env = dict(os.environ, LD_PRELOAD=str(library),
                           OMKTR_TEST_GENERATION_FAULT=marker.name,
                           OMKTR_TEST_FAULT_MARKER=str(marker))
                rebuilt = convert(env)
                self.assertEqual(rebuilt.returncode, 0, rebuilt.stdout)
                self.assertIn(marker.name, marker.read_text())
                current = (root / "build.ninja").resolve()
                self.assertEqual(graph(current), old_graph)
                original = next(current.parent.glob(".omktr-emission-leaf-*"))
                original_bytes = original.read_bytes()
                replacement = root / "replaced-leaf"
                replacement.write_bytes(original_bytes.replace(b"new", b"bad", 1))
                self.assertNotEqual(replacement.read_bytes(), original_bytes)
                replacement.chmod(0o444)
                marker = root / "emission-replace-after-read"
                env = dict(os.environ, LD_PRELOAD=str(library),
                           OMKTR_TEST_GENERATION_FAULT=marker.name,
                           OMKTR_TEST_FAULT_MARKER=str(marker),
                           OMKTR_TEST_EMISSION_SOURCE=str(original),
                           OMKTR_TEST_EMISSION_REPLACEMENT=str(replacement))
                rebuilt = convert(env)
                self.assertEqual(rebuilt.returncode, 0, rebuilt.stdout)
                self.assertEqual(marker.read_text(), marker.name)
                self.assertNotEqual(original.read_bytes(), original_bytes)
                current = (root / "build.ninja").resolve()
                self.assertEqual((current.parent / original.name).read_bytes(), original_bytes)
                self.assertEqual(graph(current), old_graph)

                old_include = next(old.parent.glob(".omktr-emission-leaf-*"))
                target = root / targets[0]
                target.unlink()
                marker = root / "emission-link-during-read"
                churn = root / "temporary-shard-alias"
                env = dict(os.environ, LD_PRELOAD=str(library),
                           OMKTR_TEST_GENERATION_FAULT=marker.name,
                           OMKTR_TEST_FAULT_MARKER=str(marker),
                           OMKTR_TEST_EMISSION_SOURCE=str(old_include),
                           OMKTR_TEST_EMISSION_ALIAS=str(churn))
                command = ["sh", str(old.parent / "ninja.sh"), "-j1", target.name]
                pinned = subprocess.run(command, cwd=root, env=env, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                self.assertEqual(marker.read_text(), marker.name)
                self.assertFalse(churn.exists())
                self.assertEqual(pinned.returncode, 0, pinned.stdout)
                self.assertEqual(target.read_text(), "old")

                target.unlink()
                saved = old_include.with_name("saved-leaf")
                old_include.rename(saved)
                broken = subprocess.run(command, cwd=root, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                self.assertEqual(broken.returncode, 1, broken.stdout)
                self.assertIn("cannot own generated shard inputs", broken.stdout)
                self.assertFalse(target.exists())
                saved.rename(old_include)
                collected = current.parent.parent / "g-collected"
                fallback = subprocess.run(
                    [str(BINARY), "--internal-launch-generation", str(collected),
                     "ninja.sh", "-j1", target.name],
                    cwd=root, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                self.assertEqual(fallback.returncode, 0, fallback.stdout)
                self.assertEqual(target.read_text(), "new")

    @unittest.skipUnless(Path("/proc/self/fd").exists(), "Linux fault interposition")
    def test_replaced_shared_recipe_pack_before_activation(self):
        for attached in (False, True):
            with self.subTest(first_descriptor_attached=attached), tempfile.TemporaryDirectory(
                    prefix="omktr-shard-pack-") as tmp:
                root = Path(tmp)
                environment = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
                args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-emission-shards=force",
                        *ALL_FEATURES, "--internal-incremental-emission=reuse",
                        "--internal-resolved-subgraphs=reuse", "all"]

                def run(args, env=environment):
                    return subprocess.run(args, cwd=root, env=env, text=True,
                                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                          timeout=180)

                library = root / "faults.so"
                source = Path(__file__).resolve().with_name("generation_faults.c")
                built = run(["clang", "-std=c17", "-O2", "-shared", "-fPIC",
                             str(source), "-ldl", "-o", str(library)])
                self.assertEqual(built.returncode, 0, built.stdout)
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: left right\n"
                    "left right:\n\t@printf '%s\\n' '$@' > $@; echo '$@' >> actions\n")
                seeded = run(args)
                self.assertEqual(seeded.returncode, 0, seeded.stdout)
                old = (root / "build.ninja").resolve()
                descriptors = list((root / ".recipes").glob("*.packed-*"))
                self.assertEqual(len(descriptors), 2, descriptors)
                ranges = [os.readlink(path).split(":") for path in descriptors]
                packs = {item[1] for item in ranges}
                self.assertEqual(len(packs), 1, packs)
                offsets = sorted(int(item[2]) for item in ranges)
                self.assertEqual(len(set(offsets)), 2, offsets)
                pack = descriptors[0].parent / packs.pop()
                expected = pack.read_bytes()
                replacement = root / "replacement"
                replacement.write_bytes(b"!" * len(expected))
                replacement.chmod(0o400)
                marker = root / "recipe-pack-replace-after-read"
                raced = run(args, dict(environment, LD_PRELOAD=str(library),
                                       OMKTR_TEST_GENERATION_FAULT=marker.name,
                                       OMKTR_TEST_FAULT_MARKER=str(marker),
                                       OMKTR_TEST_EMISSION_SOURCE=str(pack),
                                       OMKTR_TEST_EMISSION_REPLACEMENT=str(replacement),
                                       OMKTR_TEST_EMISSION_REPLACE_OFFSET=str(offsets[int(attached)])))
                self.assertTrue(marker.is_file(), raced.stdout)
                self.assertEqual(marker.read_text(), marker.name)
                self.assertNotEqual(pack.read_bytes(), expected)
                self.assertFalse((root / "actions").exists())
                if not attached:
                    self.assertEqual(raced.returncode, 0, raced.stdout)
                    self.assertNotEqual((root / "build.ninja").resolve(), old)
                else:
                    self.assertEqual(raced.returncode, 1, raced.stdout)
                    self.assertIn("retained immutable recipe pack changed", raced.stdout)
                    self.assertEqual((root / "build.ninja").resolve(), old)
                    replacement.write_bytes(expected)
                    replacement.chmod(0o400)
                    os.replace(replacement, pack)
                launched = run(["sh", "./ninja.sh", "-j1"])
                self.assertEqual(launched.returncode, 0, launched.stdout)
                self.assertEqual((root / "actions").read_text().splitlines(),
                                 ["left", "right"])
                for target in ("left", "right"):
                    self.assertEqual((root / target).read_text(), target + "\n")

    @unittest.skipUnless(Path("/proc/self/fd").exists(), "Linux fault interposition")
    def test_replaced_shared_recipe_descriptor_before_activation_and_launch(self):
        for mode in ("delete", "replace"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(
                    prefix="omktr-shard-descriptor-") as tmp:
                root = Path(tmp)
                environment = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
                args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-emission-shards=force",
                        *ALL_FEATURES, "--internal-incremental-emission=reuse",
                        "--internal-resolved-subgraphs=reuse", "all"]

                def run(command, env=environment):
                    return subprocess.run(command, cwd=root, env=env, text=True,
                                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                          timeout=180)

                library = root / "faults.so"
                source = Path(__file__).resolve().with_name("generation_faults.c")
                built = run(["clang", "-std=c17", "-O2", "-shared", "-fPIC",
                             str(source), "-ldl", "-o", str(library)])
                self.assertEqual(built.returncode, 0, built.stdout)
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: left right\n"
                    "left right:\n\t@printf '%s\\n' '$@' > $@; echo '$@' >> actions\n")
                seeded = run(args)
                self.assertEqual(seeded.returncode, 0, seeded.stdout)
                old = (root / "build.ninja").resolve()
                descriptors = list((root / ".recipes").glob("*.packed-*"))
                self.assertEqual(len(descriptors), 2, descriptors)
                descriptors.sort(key=lambda path: int(os.readlink(path).split(":")[2]))
                original = os.readlink(descriptors[1])
                alternate = os.readlink(descriptors[0])
                pack = descriptors[1].parent / original.split(":")[1]
                self.assertEqual(pack, descriptors[0].parent / alternate.split(":")[1])
                pack_bytes = pack.read_bytes()
                replacement = root / "replacement-descriptor"
                if mode == "replace":
                    os.symlink(alternate, replacement)
                marker = root / "recipe-descriptor-change-after-read"
                env = dict(environment, LD_PRELOAD=str(library),
                           OMKTR_TEST_GENERATION_FAULT=marker.name,
                           OMKTR_TEST_FAULT_MARKER=str(marker),
                           OMKTR_TEST_DESCRIPTOR_SOURCE=str(descriptors[1]))
                if mode == "replace":
                    env["OMKTR_TEST_DESCRIPTOR_REPLACEMENT"] = str(replacement)
                raced = run(args, env)
                self.assertTrue(marker.is_file(), raced.stdout)
                self.assertEqual(raced.returncode, 1, raced.stdout)
                self.assertIn("retained immutable recipe", raced.stdout)
                self.assertEqual((root / "build.ninja").resolve(), old)
                self.assertEqual(pack.read_bytes(), pack_bytes)
                self.assertFalse((root / "actions").exists())

                descriptors[1].unlink(missing_ok=True)
                os.symlink(original, descriptors[1])
                launched = run(["sh", str(old.parent / "ninja.sh"), "-j1"])
                self.assertEqual(launched.returncode, 0, launched.stdout)
                self.assertEqual((root / "actions").read_text().splitlines(),
                                 ["left", "right"])

                for name in ("left", "right"):
                    (root / name).unlink()
                descriptors[1].unlink()
                if mode == "replace":
                    os.symlink(alternate, descriptors[1])
                refused = run(["sh", str(old.parent / "ninja.sh"), "-j1"])
                self.assertNotEqual(refused.returncode, 0, refused.stdout)
                self.assertIn("invalid generation", refused.stdout)
                self.assertEqual((root / "actions").read_text().splitlines(),
                                 ["left", "right"])
                self.assertFalse((root / "left").exists())
                self.assertFalse((root / "right").exists())

                descriptors[1].unlink(missing_ok=True)
                os.symlink(original, descriptors[1])
                offset, length = map(int, original.split(":")[2:4])
                record = pack_bytes[offset:offset + length]
                target = record.split(b"\n", 1)[1].split(b"\0", 1)[0].decode()
                self.assertIn(target, ("left", "right"))
                if mode == "replace":
                    os.symlink(alternate, replacement)
                marker = root / "recipe-descriptor-change-at-helper"
                env = dict(environment, LD_PRELOAD=str(library),
                           OMKTR_TEST_GENERATION_FAULT=marker.name,
                           OMKTR_TEST_FAULT_MARKER=str(marker),
                           OMKTR_TEST_DESCRIPTOR_SOURCE=str(descriptors[1]))
                if mode == "replace":
                    env["OMKTR_TEST_DESCRIPTOR_REPLACEMENT"] = str(replacement)
                raced = run(["sh", str(old.parent / "ninja.sh"), "-j1", target], env)
                self.assertTrue(marker.is_file(), raced.stdout)
                self.assertNotEqual(raced.returncode, 0, raced.stdout)
                self.assertIn("missing or invalid workspace recipe state", raced.stdout)
                self.assertEqual((root / "actions").read_text().splitlines(),
                                 ["left", "right"])
                self.assertFalse((root / target).exists())

    def test_workspace_receipt_and_export_remain_live(self):
        with tempfile.TemporaryDirectory(prefix="omktr-shard-receipt-") as tmp:
            root = Path(tmp)
            environment = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
            args = [str(BINARY), "--emit-ninja=.", "-j1", "--internal-emission-shards=force",
                    *ALL_FEATURES, "--internal-incremental-emission=reuse",
                    "--internal-resolved-subgraphs=reuse", "all"]

            def run(*args, expected=0):
                result = subprocess.run(args, cwd=root, env=environment, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=180)
                self.assertEqual(result.returncode, expected, result.stdout)
                return result.stdout

            def makefile(value, comment=""):
                (root / "Makefile").write_text(
                    f".SUFFIXES:\nexport LABEL := {value}\n.PHONY: all\nall: out\n{comment}"
                    "out: input\n\t@printf '%s\\n' \"$$LABEL\" > $@; echo action >> actions\n")

            def debug_locations():
                run(*args, "-d")
                active = (root / "build.ninja").resolve().parent
                return [line for leaf in active.glob(".omktr-emission-leaf-*")
                        for line in leaf.read_text().splitlines()
                        if line.startswith("# ") and "Makefile:" in line]

            (root / "input").write_text("input\n")
            makefile("one")
            run(*args)
            active = (root / "build.ninja").resolve().parent
            self.assertTrue(list(active.glob(".omktr-emission-leaf-*")))
            run("sh", "./ninja.sh", "-j1")
            output = root / "out"
            self.assertEqual(output.read_text(), "one\n")
            receipt, = root.rglob("*.success")
            accepted = receipt.read_bytes()
            self.assertIn("No need to regenerate", run(*args))
            run("sh", "./ninja.sh", "-j1")
            self.assertEqual((root / "actions").read_text(), "action\n")

            receipt.write_bytes(b"invalid mutable success")
            output.unlink()
            failed = run("sh", "./ninja.sh", "-j1", expected=1)
            self.assertIn("invalid successful workspace recipe state", failed)
            self.assertFalse(output.exists())
            self.assertEqual((root / "actions").read_text(), "action\n")

            receipt.write_bytes(accepted)
            makefile("two")
            run(*args)
            run("sh", "./ninja.sh", "-j1")
            self.assertEqual(output.read_text(), "two\n")
            self.assertEqual((root / "actions").read_text(), "action\naction\n")

            annotations = debug_locations()
            self.assertTrue(annotations)
            makefile("two", "# move pure definition\n")
            self.assertNotEqual(debug_locations(), annotations)
            self.assertEqual((root / "actions").read_text(), "action\naction\n")


if __name__ == "__main__":
    unittest.main()

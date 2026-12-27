#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Focused resident update protocol checks in disposable workspaces."""
import os
import ctypes
from contextlib import ExitStack
import json
import hashlib
import io
import mmap
import re
from pathlib import Path
import select
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import types
import unittest
from unittest import mock
from concurrent.futures import ThreadPoolExecutor

ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()
sys.path.insert(0, str(ROOT / "tools"))
from capsule_worker import CapsuleWorker, W05Worker, decode, fields, _umask, _identity
from capsule_runtime_queries import running_monitor


class WorkerDelta(unittest.TestCase):
    @unittest.skipUnless(Path("/proc/self/fd").is_dir(), "requires procfs")
    def test_killed_converter_preserves_completion_without_admitting_delta(self):
        for mode in ("typed", "legacy-drift", "ordinary"):
            with self.subTest(mode=mode):
                self.check_killed_converter_completion(mode)

    def check_killed_converter_completion(self, mode):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-completion-") as name, \
                ExitStack() as leases:
            root = Path(name)
            barrier = "OMKTR_WORKER_TEST_COMPLETION_BARRIER"
            env = dict(os.environ)
            for key in (barrier, "r", "OMKTR_WORKSPACE_BUILD"):
                env.pop(key, None)
            if mode != "legacy-drift":
                env[barrier] = name
            for fifo in ("ready", "continue"):
                os.mkfifo(root / fifo)
            ready = os.open(root / "ready", os.O_RDWR | os.O_NONBLOCK)
            leases.callback(os.close, ready)
            proceed = os.open(root / "continue", os.O_RDWR | os.O_NONBLOCK)
            leases.callback(os.close, proceed)
            effects = root / "effects"
            stats = root / "stats.jsonl"
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", f"--stats-json={stats}"]
            target, source = "output", "source"
            if mode == "legacy-drift":
                target, source = "result.cap", "mid"
            else:
                arguments += ["--internal-capsule-snapshot=arena", "--internal-capsule-refresh=delta"]
            goal = target if mode == "legacy-drift" else "all"
            arguments.append(goal)
            output = root / target

            def recipe(value):
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n$(file >>effects,conversion)\n"
                    f".PHONY: all\nall: {target}\n{target}: {source}\n"
                    f"\t@printf '%s' '{value}' > $@; cat $< >> $@\n"
                    "mid: source\n\t@cp $< $@\n")

            def run(command):
                return subprocess.run(command, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            def update(worker, environment, *, kill=False):
                stats.unlink(missing_ok=True)
                if barrier not in environment:
                    return worker.request(arguments, env=environment, update=True)
                killed = False
                with ThreadPoolExecutor(max_workers=1) as executor:
                    pending = executor.submit(worker.request, arguments, env=environment, update=True)
                    try:
                        self.assertTrue(select.select([ready], [], [], 4)[0],
                                        pending.result() if pending.done()
                                        else "no serialized completion")
                        self.assertEqual(os.read(ready, 1), b"r")
                        if kill:
                            row, = map(json.loads, stats.read_text().splitlines())
                            pid = row["pid"]
                            proc = Path(f"/proc/{pid}/status").read_text()
                            parent, = re.findall(r"^PPid:\s+(\d+)$", proc, re.MULTILINE)
                            self.assertEqual(int(parent), worker.process.pid)
                            os.kill(pid, signal.SIGKILL)
                            killed = True
                    finally:
                        if not killed:
                            os.write(proceed, b"c")
                    return pending.result(timeout=120)

            (root / "source").write_text("payload")
            output.write_text("old")
            os.utime(output, (1, 1))
            recipe("seed:")
            if mode != "ordinary":
                run([str(BINARY), *arguments])
            if mode == "legacy-drift":
                run(["ninja", "-j1", goal])
                for _ in range(2):
                    run([str(BINARY), *arguments])
            with mock.patch.dict(os.environ, env, clear=True), CapsuleWorker(
                    BINARY, root, allow_ordinary=mode != "typed",
                    lifecycle_diagnostics=True) as worker:
                if mode != "typed":
                    self.assertEqual(worker.readiness, "legacy-resident" if mode == "legacy-drift"
                                     else "ordinary-missing-seed")
                parent = worker.process.pid
                accepted = "ordinary" if mode == "ordinary" else "adopted"
                if mode != "typed":
                    recipe("first:")
                    first = update(worker, env)
                    self.assertEqual(first["returncode"], 0, first)
                    self.assertEqual(first["admission"], accepted, first)
                base = worker.resident_generation
                previous = (root / "build.ninja").resolve().parent
                before = effects.read_bytes()
                recipe("published:")
                failed = update(worker, dict(env, **{barrier: name}), kill=True)
                self.assertEqual(failed["returncode"], 128 + signal.SIGKILL, failed)
                self.assertEqual(failed["admission"], "refused", failed)
                self.assertEqual(failed["admission_detail"], "conversion-exit-after-publication")
                self.assertEqual(failed["adopted_generation"], base)
                self.assertEqual(failed["delta_bytes"], 0)
                self.assertEqual(failed["delta_roots"], 0)
                trace = failed["lifecycle"]
                stage = {"typed": "staged", "legacy-drift": "not-staged",
                         "ordinary": "inapplicable"}[mode]
                self.assertEqual(trace["delta_stage"], stage, failed)
                if mode == "legacy-drift":
                    row, = map(json.loads, stats.read_text().splitlines())
                    self.assertEqual(row["counters"].get(
                        "capsule.worker.delta_capture_namespace_refused"), 1, row)
                self.assertEqual(trace["publication"], "activated")
                published = (root / "build.ninja").resolve().parent
                self.assertEqual(Path(failed["published_generation"]), published)
                self.assertEqual(Path(trace["selected_generation"]), published)
                self.assertNotEqual(previous, published)
                manifest = (published / "manifest").stat()
                identity = (*_identity(manifest)[:4], *divmod(manifest.st_mtime_ns, 10**9),
                            *divmod(manifest.st_ctime_ns, 10**9))
                self.assertEqual(trace["manifest_identity"], ":".join(map(str, identity)))
                self.assertEqual(effects.read_bytes(), before + b"conversion\n")
                output.unlink()
                run(["ninja", "-j1", goal])
                self.assertEqual(output.read_text(), "published:payload")
                if mode == "ordinary":
                    for _ in range(2):
                        refreshed = worker.request(arguments, _reconcile=True,
                                                   execution_status="interrupted")
                        self.assertEqual(refreshed["admission"], "ordinary-reconciled", refreshed)
                else:
                    refreshed = worker.refresh(arguments, execution_status="interrupted")
                    self.assertEqual(refreshed["admission"], "reconciled-unchecked", refreshed)
                self.assertEqual(refreshed["lifecycle"]["related_update"], trace["request_id"])
                self.assertEqual(effects.read_bytes(), before + b"conversion\n")
                recipe("recovered:")
                recovered = update(worker, env)
                self.assertEqual(recovered["returncode"], 0, recovered)
                self.assertEqual(recovered["admission"], accepted, recovered)
                self.assertEqual(recovered["base_generation"], base)
                self.assertEqual(worker.process.pid, parent)
                run(["ninja", "-j1", goal])
                self.assertEqual(output.read_text(), "recovered:payload")
                self.assertEqual(effects.read_bytes(), before + b"conversion\nconversion\n")
                if mode == "typed":
                    recipe("acknowledged:")
                    killed = update(worker, env, kill=True)
                    self.assertEqual(killed["admission_detail"], "conversion-exit-after-publication")
                    self.assertEqual(worker.refresh(arguments)["admission"], "reconciled-unchecked")
                    recipe("displaced:")
                    run([str(BINARY), *arguments])
                    self.assertNotEqual(Path(killed["published_generation"]),
                                        (root / "build.ninja").resolve().parent)
                    count = effects.read_bytes()
                    repeat = worker.request(arguments, _reconcile=True)
                    self.assertEqual(repeat["admission"], "refused-before-conversion", repeat)
                    self.assertEqual(repeat["admission_detail"], "refused publication no longer current")
                    self.assertIsNone(repeat["lifecycle"]["child_pid"])
                    self.assertEqual(effects.read_bytes(), count)

    def test_typed_worker_shard_authority_and_changed_recipe(self):
        self.check_typed_worker_shards("journal")

    def test_typed_worker_shard_scan_authority(self):
        self.check_typed_worker_shards("scan")

    def test_typed_worker_shard_first_build_falls_back(self):
        self.check_typed_worker_shards("journal", preexisting=False)

    def check_typed_worker_shards(self, validation, preexisting=True):
        import fcntl

        with tempfile.TemporaryDirectory(prefix="omktr-worker-shards-",
                                         dir="/dev/shm") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            env = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
            env.pop("r", None)
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", f"--internal-capsule-validation={validation}",
                         "--internal-emission-shards=force", f"--stats-json={stats}", "all"]

            def recipe(value):
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                    f"\t@printf '%s' '{value}' > output; cat source >> output; "
                    "echo output >> actions\n")

            def run(command, expected=0):
                result = subprocess.run(command, cwd=root, env=env, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=120)
                self.assertEqual(result.returncode, expected, result.stdout)
                return result.stdout

            def generation():
                directory = (root / "build.ninja").resolve().parent
                self.assertTrue(list(directory.glob(".omktr-emission-leaf-*")))
                self.assertIn(b"emission-manifest-v2",
                              (directory / ".omktr-shard-manifest").read_bytes())
                self.assertIn(b"recipe-descriptor-manifest-v3",
                              (directory / ".omktr-recipe-descriptors").read_bytes())
                return directory

            recipe("first:")
            (root / "source").write_text("one")
            if preexisting:
                (root / "output").write_text("old")
                os.utime(root / "output", (1, 1))
            run([str(BINARY), "--monitor", "start"])
            try:
                run([str(BINARY), *arguments])
                original = generation()
                run(["sh", "./ninja.sh", "-j1", "all"])
                self.assertEqual((root / "output").read_text(), "first:one")
                original_manifest = (original / "manifest").read_bytes()
                with (original / ".lease").open("a+b") as lease, mock.patch.dict(
                        os.environ, env, clear=True):
                    fcntl.flock(lease, fcntl.LOCK_SH)
                    with CapsuleWorker(BINARY, root) as worker:
                        parent = worker.process.pid
                        recipe("second:")
                        (root / "source").write_text("two")
                        stats.unlink()
                        changed = worker.request(arguments, update=True)
                        self.assertEqual(changed["returncode"], 0, changed)
                        self.assertEqual(changed["admission"], "adopted", changed)
                        self.assertIn("typed-owner-adopted", changed["admission_detail"])
                        self.assertEqual(worker.process.pid, parent)
                        rows = stats.read_text().splitlines()
                        self.assertEqual(len(rows), 1, rows)
                        self.assertNotEqual(json.loads(rows[0])["pid"], parent)
                        updated = generation()
                        self.assertNotEqual(updated, original)
                        self.assertEqual((original / "manifest").read_bytes(),
                                         original_manifest)
                        run(["sh", "./ninja.sh", "-j1", "all"])
                        self.assertEqual((root / "output").read_text(), "second:two")
                        before_refresh = stats.read_bytes()
                        refreshed = worker.refresh(arguments, execution_status="unknown")
                        self.assertTrue(refreshed["ordinary_validation_required"], refreshed)
                        self.assertEqual(stats.read_bytes(), before_refresh)
                        self.assertEqual(worker.process.pid, parent)

                        (root / "source").write_text("three")
                        if preexisting:
                            os.utime(root / "output", (1, 1))
                        else:
                            (root / "output").unlink()
                        stats.unlink()
                        survivor = worker.request(arguments)
                        self.assertEqual(survivor["returncode"], 0, survivor)
                        self.assertEqual(worker.process.pid, parent)
                        rows = stats.read_text().splitlines()
                        self.assertEqual(len(rows), 1, rows)
                        counters = json.loads(rows[0])["counters"]
                        self.assertGreater(counters.get("capsule.component.resident_roots", 0),
                                           0, counters)
                        if preexisting:
                            if validation == "journal":
                                self.assertGreater(counters.get("capsule.journal.typed_ordinary", 0),
                                                   0, counters)
                            self.assertGreater(counters.get("capsule.fragments_attached", 0),
                                               0, counters)
                        else:
                            self.assertGreater(counters.get("capsule.aggregate.trace_changed_fact", 0),
                                               0, counters)
                            self.assertEqual(counters.get("capsule.fragments_attached", 0),
                                             0, counters)
                        generation()
                        direct = run(["ninja", "-j1", "all"], expected=1)
                        self.assertIn("sharded recipe requires the generation launcher", direct)
                        run(["sh", "./ninja.sh", "-j1", "all"])
                        self.assertEqual((root / "output").read_text(), "second:three")
                        self.assertEqual((root / "actions").read_text().splitlines(),
                                         ["output", "output", "output"])
            finally:
                run([str(BINARY), "--monitor", "stop"])

    def test_ordinary_worker_mapped_provider_remains_live(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-mapped-") as name:
            root = Path(name)
            worker_root, reference = root / "worker", root / "reference"
            roots = (worker_root, reference)
            makefile = (".SUFFIXES:\nVPATH := later\nvpath %.src earlier\n"
                        "result.cap: MODE := scoped\nresult.cap: input.src\n"
                        "\t@printf '%s|%s|' '$(MODE)' '$<' > $@; cat $< >> $@\n")
            for directory in roots:
                directory.mkdir()
                (directory / "earlier").mkdir()
                (directory / "later").mkdir()
                (directory / "later" / "input.src").write_text("late")
                (directory / "Makefile").write_text(makefile)
            args = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                    "--internal-capsule-refresh=delta", "--internal-capsule-validation=scan"]
            with W05Worker(BINARY, worker_root) as worker:
                self.assertEqual(worker.readiness, "ordinary-missing-seed")
                parent = worker.process.pid
                for index, expected in enumerate(("scoped|later/input.src|late",
                                                  "scoped|earlier/input.src|early"), 1):
                    if index == 2:
                        for directory in roots:
                            (directory / "earlier" / "input.src").write_text("early")
                            (directory / "result.cap").unlink()
                    stats = worker_root / f"stats-{index}.jsonl"
                    update_args = [*args, f"--stats-json={stats}", "result.cap"]
                    result = worker.request(update_args)
                    self.assertEqual(result["cache_admission"], "ordinary")
                    self.assertEqual(result["adopted_generation"], str(index))
                    self.assertEqual(worker.process.pid, parent)
                    subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", "-r", "-j1",
                                    "--internal-graph-capsules=off", "result.cap"],
                                   cwd=reference, check=True, capture_output=True, timeout=120)
                    for directory in roots:
                        subprocess.run(["ninja", "-j1", "result.cap"], cwd=directory,
                                       check=True, capture_output=True, timeout=120)
                        self.assertEqual((directory / "result.cap").read_text(), expected)
                    counters = json.loads(stats.read_text())["counters"]
                    self.assertGreater(counters.get("dependency.authoritative_node_constructions", 0), 0)
                    self.assertFalse(counters.get("capsule.query.mapped_provider_recomputations", 0))
                    self.assertFalse(counters.get("capsule.consumed_target.result.cap", 0))
                    self.assertEqual(worker.refresh(
                        update_args, base_generation=result["published_generation"],
                        execution_status="succeeded")["cache_admission"],
                        "ordinary-reconciled")

    def test_ordinary_entry_preserves_settled_canonical_sibling(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-entry-") as name, \
                mock.patch.dict(os.environ):
            os.environ.pop("CAPSULE_LATE_EXPORT", None)
            root = Path(name)
            goals = [f"goal-{letter}" for letter in "abcdef"]
            objects = [f"{letter}.o" for letter in "abcdef"]
            (root / "shared.c").write_text("shared")
            def fixture(edited, recipe_edit=False):
                text = (".SUFFIXES:\n.PHONY: " + " ".join(goals) + "\n"
                        "ACTION = cat $< > $@; printf '%s\\n' $@ >> actions\n"
                        "COMPILE = $($(1))\n")
                value = "changed" if edited else "first"
                text += f"A_RESULT = {value}\n"
                for letter in "abcdef":
                    suffix = ""
                    if letter == "a":
                        suffix = "; printf '%s' '$(A_RESULT)' >> $@"
                        if recipe_edit:
                            suffix += "; printf recipe >> $@"
                    if letter == "b":
                        suffix = "; printf '%s' \"$$CAPSULE_LATE_EXPORT\" >> $@"
                    text += (f"goal-{letter}: {letter}.o\n{letter}.o: shared.c\n"
                             f"\t@$(call COMPILE,ACTION){suffix}\n")
                if edited:
                    text += "CAPSULE_LATE_EXPORT = new global\n"
                return text
            makefile = root / "Makefile"
            makefile.write_text(fixture(False))
            flags = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                     "--internal-capsule-recipe-identity=full", "--internal-capsule-engine=arena",
                     "--internal-capsule-snapshot=arena", "--internal-capsule-validation=journal",
                     "--internal-capsule-refresh=delta", "--internal-capsule-admission=forced",
                     "--internal-recipe-preparation=off", "--internal-incremental-emission=off",
                     "--internal-resolved-subgraphs=off", *goals]
            def run(*args, env=None):
                return subprocess.run(args, cwd=root, env=env, check=True,
                                      capture_output=True, text=True, timeout=120).stdout
            def launcher(*args, env=None):
                return run("sh", "./ninja.sh", *args, env=env)
            def pinned_command(target):
                graph = (root / "build.ninja").resolve().with_name("build.pinned.ninja")
                command = run("ninja", "-f", str(graph), "-t", "commands", "-s", target)
                self.assertIn("@omktr-pinned-recipe", command)
                return command
            def packed(target):
                command = run("ninja", "-t", "commands", "-s", target)
                self.assertNotIn("@omktr-pinned-recipe", command)
                found = re.search(r"\.kati_recipes/[0-9a-f]+\.packed-[0-9]+", command)
                self.assertIsNotNone(found, command)
                alias = root / found.group()
                tag, pack, offset, length = os.readlink(alias).split(":")
                self.assertEqual(tag, "omktr-p1")
                data = (alias.parent / pack).read_bytes()
                return command, data[int(offset):int(offset) + int(length)]
            def inline_recipe(command):
                found = re.search(
                    r'(--internal-evaluate-recipe(?:-admitted)?) "([^"]+)" "([^"]+)"',
                    command)
                self.assertIsNotNone(found, command)
                arguments = found.groups()
                sidecar = root / arguments[1]
                recipe = decode(self.check_graph_cache(sidecar))
                self.assertEqual(recipe[0], b"runtime-recipe-v13")
                self.assertEqual(decode(recipe[4])[:3], [b"runtime-inputs-v1", b"b.o", b""])
                self.assertEqual(decode(recipe[11])[0], b"runtime-recipe-v11")
                return sidecar, recipe, arguments
            for _ in range(3):
                subprocess.run([str(BINARY), *flags], cwd=root, check=True,
                               capture_output=True, timeout=120)
                run("ninja", "-j1", *goals)
            before_actions = (root / "actions").read_text().splitlines()
            self.assertEqual(sorted(before_actions), objects)
            self.assertEqual((root / "a.o").read_text(), "sharedfirst")
            self.assertEqual((root / "b.o").read_text(), "shared")
            before_time = (root / "b.o").stat().st_mtime_ns
            before_raw, before_identity = packed("b.o")
            self.assertIn(b"canonical-runtime-inputs-v1", before_identity)
            before_sidecar, before_recipe, before_args = inline_recipe(before_raw)
            before_sidecar_identity = self.graph_file_identity(before_sidecar)
            self.assertFalse(list(root.glob(".kati-runtime-inputs-*")))
            makefile.write_text(fixture(False, recipe_edit=True))
            with W05Worker(BINARY, root) as worker:
                self.assertTrue(worker.readiness.startswith("ordinary-"), worker.readiness)
                parent = worker.process.pid
                result = worker.request(flags)
                self.assertEqual(result["cache_admission"], "ordinary")
                self.assertEqual(packed("b.o"), (before_raw, before_identity))
                raw_output = run("ninja", "-j1", "-v", *goals)
                self.assertEqual((root / "a.o").read_text(), "sharedfirstrecipe")
                self.assertNotIn(before_raw.strip(), raw_output)
                before_actions += ["a.o"]
                self.assertEqual((root / "actions").read_text().splitlines(), before_actions)
                self.assertEqual(worker.refresh(
                    flags, base_generation=result["published_generation"],
                    execution_status="succeeded")["cache_admission"],
                    "ordinary-reconciled")

                launcher("-j1", *goals)
                before_pinned = pinned_command("b.o")
                makefile.write_text(fixture(True, recipe_edit=True))
                stats = root / "worker-stats.jsonl"
                args = [*flags[:-6], f"--stats-json={stats}", *goals]
                result = worker.request(args)
                self.assertEqual(result["cache_admission"], "ordinary")
                self.assertEqual(result["adopted_generation"], "2")
                self.assertEqual(worker.process.pid, parent)
                after_raw, after_identity = packed("b.o")
                after_pinned = pinned_command("b.o")
                a_command = pinned_command("a.o")
                ninja_output = launcher("-j1", "-v", *goals)
                self.assertEqual((root / "a.o").read_text(), "sharedchangedrecipe")
                self.assertEqual((root / "b.o").read_text(), "shared")
                rows = [json.loads(line) for line in stats.read_text().splitlines()]
                self.assertEqual(len(rows), 1)
                self.assertNotEqual(rows[0]["pid"], parent)
                self.assertGreater(rows[0]["counters"].get("recipe.ordinary_canonical_identity", 0), 0)
                # Unchanged siblings share the encoding of a live, fully
                # projected definition family, even across a global edit.
                self.assertGreater(rows[0]["counters"].get("recipe.definition_encoding_hits", 0), 0)
                self.assertFalse(rows[0]["counters"].get("capsule.component.resident_roots", 0))
                self.assertEqual(after_identity, before_identity)
                self.assertEqual((root / "actions").read_text().splitlines(), before_actions + ["a.o"])
                self.assertEqual((root / "b.o").stat().st_mtime_ns, before_time)
                self.assertIn(a_command.strip(), ninja_output)
                self.assertNotIn(after_pinned.strip(), ninja_output)
                self.assertEqual(after_pinned, before_pinned)
                self.assertNotEqual(after_raw, before_raw)
                after_sidecar, after_recipe, after_args = inline_recipe(after_raw)
                self.assertEqual((after_sidecar, after_recipe), (before_sidecar, before_recipe))
                self.assertEqual(self.graph_file_identity(after_sidecar), before_sidecar_identity)
                self.assertNotEqual(after_args[2], before_args[2])
                for options in (("-t", "commands"), ("-vt", "commands"),
                                ("-nt", "commands"), ("-vtcommands",),
                                ("-l0", "-vt", "commands")):
                    with self.subTest(options=options):
                        self.assertEqual(launcher(*options, "-s", "b.o"), after_raw)
                self.assertEqual(worker.refresh(
                    args, base_generation=result["published_generation"],
                    execution_status="succeeded")["cache_admission"],
                    "ordinary-reconciled")

                # A byte-identical request must still convert and publish.
                # Only the encoding, never the graph or the execution result,
                # is shared by consecutive recipes.
                stats.unlink()
                repeated = worker.request(args)
                self.assertEqual(repeated["cache_admission"], "ordinary")
                self.assertEqual(repeated["adopted_generation"], "3")
                self.assertEqual(worker.process.pid, parent)
                counters = json.loads(stats.read_text())["counters"]
                self.assertEqual(counters["converter.completed_ninja_generations"], 1)
                self.assertGreater(counters["recipe.definition_encoding_hits"], 0)
                self.assertEqual(packed("b.o"), (after_raw, after_identity))
                launcher("-j2", *goals)
                self.assertEqual((root / "b.o").stat().st_mtime_ns, before_time)
                self.assertEqual((root / "actions").read_text().splitlines(), before_actions + ["a.o"])
                self.assertEqual(worker.refresh(
                    args, base_generation=repeated["published_generation"],
                    execution_status="succeeded")["cache_admission"],
                    "ordinary-reconciled")

                # The saved command keeps its own globals after publication.
                env = dict(os.environ, CAPSULE_LATE_EXPORT="caller")
                output = root / "b.o"
                output.unlink()
                run("sh", "-c", before_raw, env=env)
                self.assertEqual(output.read_text(), "sharedcaller")
                output.unlink()
                # Exercise the old self-contained format with the old globals.
                old_record = list(before_recipe)
                old_record[0] = b"runtime-recipe-v12"
                old_inputs = decode(old_record[4])
                old_inputs[2] = os.fsencode(before_args[2])
                old_record[4] = fields(old_inputs)
                legacy = root / "legacy-runtime"
                self.write_graph_cache(legacy, fields(old_record))
                run(str(BINARY), before_args[0], str(legacy), env=env)
                self.assertEqual(output.read_text(), "sharedcaller")
                output.unlink()
                launcher("-j1", "goal-b", env=env)
                self.assertEqual((root / "b.o").read_text(), "sharednew global")
                for directory_option in ("-C", "-vC"):
                    with self.subTest(directory_option=directory_option):
                        (root / "b.o").unlink()
                        launcher(directory_option, ".", "-j1", "goal-b", env=env)
                        self.assertEqual((root / "b.o").read_text(), "sharednew global")

                for args_without_binding in (after_args[:2], (*after_args[:2], "")):
                    failure = subprocess.run(
                        [str(BINARY), *args_without_binding], cwd=root,
                        capture_output=True, text=True, timeout=120)
                    self.assertNotEqual(failure.returncode, 0, failure)
                    self.assertIn("runtime recipe context binding", failure.stderr)
                for damage in ("corrupt", "missing"):
                    with self.subTest(damage=damage):
                        sidecar, recipe, arguments = inline_recipe(packed("b.o")[0])
                        product = output.read_bytes(), output.stat().st_mtime_ns
                        if damage == "corrupt":
                            # Mutate the inline bytes without updating the checksum.
                            wire = sidecar.read_bytes().replace(
                                b"runtime-inputs-v1", b"runtime-inputs-bad", 1)
                            sidecar.chmod(0o600)
                            sidecar.write_bytes(wire)
                        else:
                            sidecar.unlink()
                        failure = subprocess.run(
                            [str(BINARY), *arguments],
                            cwd=root, capture_output=True, text=True, timeout=120)
                        self.assertNotEqual(failure.returncode, 0, failure)
                        self.assertIn("missing or corrupt runtime recipe sidecar", failure.stderr)
                        self.assertEqual((output.read_bytes(), output.stat().st_mtime_ns), product)

                        recovery = worker.request(args)
                        self.assertEqual(recovery["cache_admission"], "ordinary", recovery)
                        repaired, repaired_recipe, _ = inline_recipe(packed("b.o")[0])
                        self.assertEqual(repaired_recipe, recipe)
                        if damage == "corrupt":
                            self.assertEqual(sidecar.read_bytes(), wire)
                            self.assertEqual(repaired, sidecar.with_name(sidecar.name + ".1"))
                        self.assertEqual((output.read_bytes(), output.stat().st_mtime_ns), product)
                        output.unlink()
                        run("ninja", "-j1", "goal-b", env=env)
                        self.assertEqual(output.read_bytes(), product[0])
                        self.assertEqual(worker.refresh(
                            args, base_generation=recovery["published_generation"],
                            execution_status="succeeded")["cache_admission"],
                            "ordinary-reconciled")

    def test_ordinary_entry_projected_equal_through_owned_launcher(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-owned-equal-") as name:
            root = Path(name)
            makefile = root / "Makefile"
            stats = root / "stats.jsonl"
            actions = root / "actions"
            outputs = (root / "a.o", root / "b.o")
            goals = ["goal-a", "goal-b"]
            env = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
            args = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-recipe-identity=full", "--internal-capsule-engine=arena",
                    "--internal-capsule-snapshot=arena", "--internal-capsule-validation=journal",
                    "--internal-capsule-refresh=delta", "--internal-capsule-admission=forced",
                    "--internal-emission-shards=force", *goals]

            def write(value):
                makefile.write_text(
                    ".SUFFIXES:\n.PHONY: goal-a goal-b\nREAD = global\nFLAGS =\n"
                    "ACTION = printf '%s' '$(FLAGS)' > $@; printf '%s\\n' $@ >> actions\n"
                    "COMPILE = $($(1))\ngoal-a: a.o\ngoal-b: b.o\n"
                    f"a.o: READ = {value}\na.o: FLAGS += -DREAD=$(strip $(READ))\n"
                    "a.o: shared.c\n\t@$(call COMPILE,ACTION)\n"
                    "b.o: shared.c\n\t@$(call COMPILE,ACTION)\n")

            def run(*command):
                return subprocess.run(command, cwd=root, env=env, check=True,
                                      capture_output=True, text=True, timeout=120).stdout

            def current_product():
                return [(path.stat().st_mtime_ns, path.read_bytes()) for path in outputs]

            def packed_recipe():
                command = run("sh", "./ninja.sh", "-t", "commands", "-s", "a.o")
                self.assertIn("OMKTR_REQUIRE_RECIPE_AUTHORITY=1 ", command)
                alias = root / shlex.split(command)[-1]
                self.assertEqual(alias.parent.resolve(), root / ".recipes")
                self.assertRegex(alias.name, r"^[0-9a-f]+\.packed-[0-9]+$")
                tag, pack, offset, length = os.readlink(alias).split(":")
                self.assertEqual(tag, "omktr-p1")
                data = (alias.parent / pack).read_bytes()
                return command, alias, data[int(offset):int(offset) + int(length)]

            def runtime_payload(command):
                sidecar, = re.findall(r"\.kati_runtime-[0-9]+", command)
                return sidecar, self.check_graph_cache(root / sidecar)

            (root / "shared.c").write_text("shared")
            write("scoped")
            for _ in range(3):
                run(str(BINARY), *args)
                run("sh", "./ninja.sh", "-j1", *goals)
            before = current_product()
            self.assertEqual(before[0][1].strip(), b"-DREAD=scoped")
            earlier_actions = actions.read_text().splitlines()
            self.assertEqual(sorted(earlier_actions), ["a.o", "b.o"])
            before_command, before_alias, before_identity = packed_recipe()
            self.assertIn(b"canonical-runtime-inputs-v1", before_identity)
            before_sidecar, before_payload = runtime_payload(before_command)

            write("scoped   ")
            request = [*args[:-2], f"--stats-json={stats}", *goals]
            with mock.patch.dict(os.environ, env, clear=True), W05Worker(BINARY, root) as worker:
                self.assertTrue(worker.readiness.startswith("ordinary-"), worker.readiness)
                parent = worker.process.pid
                children = set()

                def update(revision):
                    stats.unlink(missing_ok=True)
                    receipt = worker.request(request)
                    self.assertEqual(receipt["returncode"], 0, receipt)
                    self.assertEqual(receipt["cache_admission"], "ordinary", receipt)
                    self.assertEqual(receipt["adopted_generation"], str(revision))
                    self.assertEqual(worker.process.pid, parent)
                    rows = stats.read_text().splitlines()
                    self.assertEqual(len(rows), 1, rows)
                    row = json.loads(rows[0])
                    self.assertNotIn(row["pid"], children | {parent})
                    children.add(row["pid"])
                    counters = row["counters"]
                    self.assertGreater(counters.get("recipe.ordinary_canonical_identity", 0),
                                       0, counters)
                    self.assertGreater(counters.get("recipe.stripped_literal_identity", 0),
                                       0, counters)
                    self.assertEqual(counters.get("capsule.component.resident_roots", 0),
                                     0, counters)
                    self.assertEqual(counters.get("emission.shards.owned_publication_checks"),
                                     1, counters)
                    directory = Path(receipt["published_generation"])
                    self.assertEqual(directory, (root / "ninja.sh").resolve().parent)
                    self.assertIn(b"emission-manifest-v2",
                                  self.check_graph_cache(directory / ".omktr-shard-manifest"))
                    return receipt, row["pid"]

                def reconcile(receipt):
                    outcome = worker.refresh(request,
                                             base_generation=receipt["published_generation"],
                                             execution_status="succeeded")
                    self.assertEqual(outcome["cache_admission"], "ordinary-reconciled")
                    self.assertEqual(worker.process.pid, parent)

                equal, equal_pid = update(1)
                equal_command, equal_alias, equal_identity = packed_recipe()
                equal_sidecar, equal_payload = runtime_payload(equal_command)
                self.assertEqual(equal_alias, before_alias)
                self.assertEqual(equal_identity, before_identity)
                self.assertNotEqual(equal_sidecar, before_sidecar)
                self.assertNotEqual(equal_payload, before_payload)
                self.assertEqual(equal_command.replace(equal_sidecar, before_sidecar),
                                 before_command)
                equal_launch = run("sh", "./ninja.sh", "-j1", *goals)
                equal_steps = re.findall(r"^\[\d+/\d+\] (.+)$", equal_launch, re.M)
                self.assertIn(equal_steps, ([], ["build a.o"]), equal_launch)
                self.assertEqual(current_product(), before)
                self.assertEqual(actions.read_text().splitlines(), earlier_actions)
                reconcile(equal)

                write("changed")
                changed, changed_pid = update(2)
                self.assertNotEqual(packed_recipe()[2], before_identity)
                changed_launch = run("sh", "./ninja.sh", "-j1", *goals)
                changed_steps = re.findall(r"^\[\d+/\d+\] (.+)$", changed_launch, re.M)
                self.assertEqual(changed_steps, ["build a.o"], changed_launch)
                self.assertEqual(actions.read_text().splitlines(), earlier_actions + ["a.o"])
                products = current_product()
                self.assertEqual(products[0][1].strip(), b"-DREAD=changed")
                self.assertEqual(products[1], before[1])
                reconcile(changed)
                print(f"ordinary owned projection: parent={parent} "
                      f"equal={equal_pid} wrappers={len(equal_steps)} useful=0 "
                      f"changed={changed_pid} wrappers={len(changed_steps)} useful=1 "
                      f"equal alias={equal_alias.name} "
                      f"raw sidecar={before_sidecar}->{equal_sidecar}",
                      flush=True)

    def test_ordinary_entry_effects_and_success_receipt_remain_authoritative(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-entry-effect-") as name:
            root = Path(name)
            (root / "input").write_text("one")
            (root / "Makefile").write_text(
                ".SUFFIXES:\nACTION = $(file >>effects,run)cat $< > $@\n"
                "COMPILE = $($(1))\nout: input\n\t@$(call COMPILE,ACTION)\n")
            stats = root / "stats.jsonl"
            args = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-recipe-identity=full", "--internal-capsule-engine=arena",
                    "--internal-capsule-snapshot=arena", "--internal-capsule-refresh=delta",
                    f"--stats-json={stats}", "out"]
            with W05Worker(BINARY, root) as worker:
                first = worker.request(args)
                self.assertEqual(first["cache_admission"], "ordinary")
                self.assertFalse((root / "effects").exists())
                counters = json.loads(stats.read_text())["counters"]
                self.assertFalse(counters.get("recipe.ordinary_canonical_identity", 0))
                sidecar, = root.glob(".kati_runtime-[0-9]*")
                recipe = decode(self.check_graph_cache(sidecar))
                self.assertEqual(recipe[0], b"runtime-recipe-v11")
                inputs = root / os.fsdecode(recipe[4])
                self.assertEqual(decode(self.check_graph_cache(inputs))[:2],
                                 [b"runtime-inputs-v1", b"out"])
                subprocess.run(["ninja", "-j1", "out"], cwd=root,
                               check=True, capture_output=True, timeout=120)
                self.assertEqual((root / "effects").read_text(), "run\n")
                self.assertEqual(worker.refresh(
                    args, base_generation=first["published_generation"],
                    execution_status="succeeded")["cache_admission"],
                    "ordinary-reconciled")
                receipts = list(root.rglob("*.success"))
                self.assertTrue(receipts)
                for receipt in receipts:
                    receipt.write_bytes(b"invalid successful execution")
                (root / "input").write_text("two")
                second = worker.request(args)
                self.assertEqual(second["cache_admission"], "ordinary")
                run = subprocess.run(["ninja", "-j1", "out"], cwd=root,
                                     capture_output=True, text=True, timeout=120)
                self.assertNotEqual(run.returncode, 0)
                self.assertIn("invalid successful workspace recipe state", run.stdout + run.stderr)
                self.assertEqual((root / "out").read_text(), "one")
                self.assertEqual((root / "effects").read_text(), "run\n")

    def test_ordinary_canonical_witness_checks_target_appends(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-appends-") as name:
            root = Path(name)
            (root / "input").write_text("source")
            args = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                    "--internal-capsule-snapshot=arena", "--internal-capsule-validation=scan",
                    "--internal-capsule-refresh=delta", "--internal-capsule-admission=forced",
                    "--internal-recipe-preparation=off", "--internal-incremental-emission=off",
                    "--internal-resolved-subgraphs=off", "all"]
            with W05Worker(BINARY, root) as worker:
                prior = {}
                for step, value in enumerate(("other", "changed")):
                    (root / "Makefile").write_text(
                        ".SUFFIXES:\n.PHONY: all\nall: a.o b.o c.o d.o\n"
                        "FLAGS = base\nACTION = printf '%s' '$(FLAGS)' > $@\n"
                        "COMPILE = $($(1))\na.o b.o d.o: FLAGS += shared\n"
                        f"c.o: FLAGS += {value}\n"
                        "a.o b.o c.o d.o: input\n\t@$(call COMPILE,ACTION)\n")
                    stats = root / f"pass-{step}.jsonl"
                    update = worker.request([*args, f"--stats-json={stats}"])
                    self.assertEqual(update["cache_admission"], "ordinary")
                    counters = json.loads(stats.read_text())["counters"]
                    self.assertGreater(counters.get("recipe.canonical_witness_hits", 0), 0)
                    subprocess.run(["sh", "./ninja.sh", "-j2"], cwd=root, check=True,
                                   capture_output=True, timeout=120)
                    for letter in "abcd":
                        path = root / (letter + ".o")
                        self.assertEqual(path.read_text(), "base " + (value if letter == "c" else "shared"))
                        if step and letter != "c":
                            self.assertEqual(path.stat().st_mtime_ns, prior[letter])
                        prior[letter] = path.stat().st_mtime_ns
                    self.assertEqual(worker.refresh(
                        args, base_generation=update["published_generation"],
                        execution_status="succeeded")["cache_admission"],
                        "ordinary-reconciled")

    def test_ordinary_worker_scoped_edge_order_and_reconciliation(self):
        for other_first in (False, True):
            with self.subTest(other_first=other_first), tempfile.TemporaryDirectory(
                    prefix="omktr-worker-scoped-") as name:
                root = Path(name)
                worker_root, reference = root / "worker", root / "reference"
                roots = (worker_root, reference)
                env = dict(os.environ)
                env.pop("OMKTR_SCOPE_A", None)
                env.pop("OMKTR_SCOPE_B", None)
                def setup(value):
                    text = ("$(file >>conversion-count,x)\n.SUFFIXES:\n.PHONY: all other\n"
                            f"all: export OMKTR_SCOPE_A = {value}\nall: parent.cap\n"
                            "other: other.cap\nother.cap: source\n\t@printf other > $@\n"
                            "parent.cap: export OMKTR_SCOPE_B = child\n"
                            "parent.cap: .KATI_VALIDATIONS := check.cap\n"
                            "parent.cap: normal.cap | order.cap\n\t@printf parent > $@\n")
                    for target in ("normal", "order", "check"):
                        text += (f"{target}.cap: source\n"
                                 "\t@printf '%s|%s|%s|%s' '$(OMKTR_SCOPE_A)' "
                                 '"$${OMKTR_SCOPE_A-absent}" '
                                 "'$(OMKTR_SCOPE_B)' "
                                 '"$${OMKTR_SCOPE_B-absent}" > $@\n')
                    for directory in roots:
                        (directory / "Makefile").write_text(text)
                for directory in roots:
                    directory.mkdir()
                    (directory / "source").write_text("source")
                setup("first")
                goals = ["other", "all"] if other_first else ["all", "other"]
                args = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--use-ninja-validations",
                        "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                        "--internal-capsule-snapshot=arena", "--internal-capsule-refresh=delta", *goals]
                off = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--use-ninja-validations",
                       "--internal-graph-capsules=off", *goals]
                with mock.patch.dict(os.environ, env, clear=True), W05Worker(BINARY, worker_root) as worker:
                    self.assertEqual(worker.readiness, "ordinary-missing-seed")
                    parent = worker.process.pid
                    for index, value in enumerate(("first", "second"), 1):
                        setup(value)
                        for directory in roots:
                            for output in ("parent.cap", "normal.cap", "order.cap", "check.cap", "other.cap"):
                                (directory / output).unlink(missing_ok=True)
                        stats = worker_root / f"stats-{index}.jsonl"
                        update_args = [*args[:-2], f"--stats-json={stats}", *goals]
                        result = worker.request(update_args)
                        self.assertEqual(result["cache_admission"], "ordinary")
                        self.assertEqual(result["adopted_generation"], str(index))
                        self.assertEqual(worker.process.pid, parent)
                        subprocess.run([str(BINARY), *off], cwd=reference,
                                       check=True, capture_output=True, timeout=120)
                        for directory in roots:
                            subprocess.run(["ninja", "-j1", *goals], cwd=directory,
                                           check=True, capture_output=True, timeout=120)
                        for output in ("parent.cap", "normal.cap", "order.cap", "check.cap", "other.cap"):
                            self.assertEqual((worker_root / output).read_bytes(),
                                             (reference / output).read_bytes(), output)
                        self.assertEqual((worker_root / "check.cap").read_text(),
                                         f"{value}|absent|child|absent")
                        self.assertEqual((worker_root / "conversion-count").read_text(), "x\n" * index)
                        counters = json.loads(stats.read_text())["counters"]
                        self.assertGreater(counters.get("dependency.authoritative_node_constructions", 0), 0)
                        self.assertFalse(counters.get("capsule.component.resident_roots", 0))
                        self.assertEqual(worker.refresh(
                            update_args, base_generation=result["published_generation"],
                            execution_status="succeeded")["cache_admission"],
                            "ordinary-reconciled")

    def test_rejected_legacy_record_discards_candidate_state(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-rejected-") as name:
            root = Path(name)
            (root / "input").write_text("input")
            (root / "Makefile").write_text(
                "$(file >>conversion-count,x)\n.PHONY: all\nall: result.cap\n"
                "result.cap: mid\n\t@cp mid result.cap\nmid: input\n\t@cp input mid\n")
            args = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena", "result.cap"]
            for attempt in range(3):
                subprocess.run([str(BINARY), *args], cwd=root, check=True,
                               capture_output=True, timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "result.cap"], cwd=root,
                                   check=True, capture_output=True, timeout=120)
            with W05Worker(BINARY, root) as worker:
                self.assertEqual(worker.readiness, "legacy-resident")
            generation = (root / "build.ninja").resolve().parent
            envelope = decode((generation / ".kati_capsules").read_bytes())
            self.assertEqual(envelope[0], b"OMKTR_GRAPH1")
            graph = decode(envelope[2])
            self.assertEqual(graph[0], b"terminal-capsule-store-v2")
            self.assertTrue(graph[2])
            damaged = False
            for name_bytes in reversed(decode(graph[5])):
                segment_path = generation / os.fsdecode(name_bytes)
                segment = decode(segment_path.read_bytes())
                entries = decode(segment[2])
                for i in reversed(range(1, len(entries), 3)):
                    if entries[i] == b"r" and entries[i + 1] == b"result.cap":
                        original = entries[i + 2]
                        self.assertTrue(original)
                        metadata = segment_path.stat()
                        for first in range(256):
                            if first == original[0]:
                                continue
                            entries[i + 2] = bytes([first]) + original[1:]
                            payload = fields(entries)
                            digest = 14695981039346656037
                            for byte in payload:
                                digest = ((digest ^ byte) * 1099511628211) & ((1 << 64) - 1)
                            if len(str(digest)) == len(segment[1]):
                                break
                        else:
                            self.fail("could not preserve segment identity size")
                        segment_path.write_bytes(fields([b"OMKTR_GRAPH1", str(digest).encode(), payload]))
                        os.utime(segment_path, ns=(metadata.st_atime_ns, metadata.st_mtime_ns))
                        damaged = True
                        break
                if damaged:
                    break
            self.assertTrue(damaged)
            before = (root / "conversion-count").read_text()
            with mock.patch.dict(os.environ, {"OMKTR_WORKER_TEST_REJECTED_CONTEXT": "1"}):
                with W05Worker(BINARY, root) as worker:
                    self.assertEqual(worker.readiness, "ordinary-unverified-seed")
                    self.assertEqual((root / "conversion-count").read_text(), before)
                    result = worker.request(args)
                    self.assertEqual(result["cache_admission"], "ordinary")
                    self.assertEqual((root / "conversion-count").read_text(), before + "x\n")
                    subprocess.run(["ninja", "-j1", "result.cap"], cwd=root,
                                   check=True, capture_output=True, timeout=120)
                    self.assertEqual(worker.refresh(
                        args, base_generation=result["published_generation"],
                        execution_status="succeeded")["cache_admission"],
                        "ordinary-reconciled")

    def test_ordinary_precommit_failure_keeps_revision_synchronized(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-precommit-") as name:
            root = Path(name)
            (root / "Makefile").write_text(".SUFFIXES:\nall: source\n\t@cp source all\n")
            (root / "source").write_text("current\n")
            args = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                    "--internal-capsule-refresh=delta", "all"]
            with mock.patch.dict(os.environ, {"OMKTR_WORKER_TEST_ORDINARY_PRECOMMIT_FAILURE": "1"}):
                with W05Worker(BINARY, root) as worker:
                    self.assertEqual(worker.readiness, "ordinary-missing-seed")
                    refused = worker.request(args)
                    self.assertEqual(refused["returncode"], 0)
                    self.assertEqual(refused["cache_admission"], "refused")
                    self.assertEqual(refused["adopted_generation"], "0")
                    self.assertFalse(refused["published_generation"])
                    accepted = worker.request(args)
                    self.assertEqual(accepted["cache_admission"], "ordinary")
                    self.assertEqual(accepted["adopted_generation"], "1")
                    subprocess.run(["ninja", "-j1", "all"], cwd=root,
                                   check=True, capture_output=True, timeout=120)
                    self.assertEqual((root / "all").read_text(), "current\n")
                    self.assertEqual(worker.refresh(
                        args, base_generation=accepted["published_generation"],
                        execution_status="succeeded")["cache_admission"],
                        "ordinary-reconciled")

    def test_ordinary_worker_uses_live_availability_after_changes(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-availability-") as name:
            root = Path(name)
            ordinary, direct = root / "ordinary", root / "direct"
            makefile = (".SUFFIXES:\nresult.cap: item.mid\n\t@cp $< $@\n"
                        "%.mid: feature.choice outer_gate\n\t@printf selected > $@\n"
                        "%.mid: base\n\t@cp $< $@\n"
                        "%.choice: new_input\n\t@cp $< $@\n")
            for directory in (ordinary, direct):
                directory.mkdir()
                (directory / "Makefile").write_text(makefile)
                (directory / "base").write_text("fallback")
            args = ["--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                    "--internal-capsule-refresh=delta", "--internal-capsule-validation=scan"]
            with W05Worker(BINARY, ordinary) as worker:
                self.assertEqual(worker.readiness, "ordinary-missing-seed")
                for index, expected in enumerate(("fallback", "selected")):
                    if index:
                        for directory in (ordinary, direct):
                            (directory / "new_input").write_text("available")
                            (directory / "outer_gate").write_text("available")
                            for output in ("item.mid", "result.cap"):
                                (directory / output).unlink(missing_ok=True)
                    stats = ordinary / f"stats-{index}.jsonl"
                    update_args = [*args, f"--stats-json={stats}", "result.cap"]
                    request = worker.request(update_args)
                    self.assertEqual(request["cache_admission"], "ordinary")
                    subprocess.run(["ninja", "-j1", "result.cap"], cwd=ordinary,
                                   check=True, capture_output=True, timeout=120)
                    subprocess.run([str(BINARY), "-r", "-j1", "--internal-graph-capsules=off",
                                    "result.cap"], cwd=direct, check=True,
                                   capture_output=True, timeout=120)
                    self.assertEqual((ordinary / "result.cap").read_text(), expected)
                    self.assertEqual((direct / "result.cap").read_text(), expected)
                    counters = json.loads(stats.read_text())["counters"]
                    self.assertGreater(counters.get("dependency.authoritative_node_constructions", 0), 0)
                    self.assertFalse(counters.get("capsule.query.availability_recomputations", 0))
                    self.assertFalse(counters.get("capsule.component.resident_roots", 0))
                    self.assertEqual(worker.refresh(
                        update_args, base_generation=request["published_generation"],
                        execution_status="succeeded")["cache_admission"],
                        "ordinary-reconciled")

    def test_ordinary_worker_six_goals_failure_and_interruption(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-ordinary-") as name:
            root = Path(name)
            goals = [f"goal{i}" for i in range(6)]
            args = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                    "--internal-capsule-snapshot=arena", "--internal-capsule-refresh=delta", *goals]
            jobs = int(os.environ.get("OMKTR_TEST_NINJA_JOBS", "2"))
            ninja = ["ninja", f"-j{jobs}", *goals]
            (root / "shared").write_text("seed\n")
            (root / "allow").touch()
            def fixture(command, effect=False):
                text = "$(file >>conversion-count,x)\n" if effect else ""
                return text + ".SUFFIXES:\n.PHONY: " + " ".join(goals) + "\n" + "".join(
                    f"goal{i}: out{i}\nout{i}: shared\n\t@{command.format(i=i)}\n"
                    for i in range(6))
            makefile = root / "Makefile"
            normal = "test -f allow && cp shared out{i}"
            makefile.write_text(fixture(normal))
            subprocess.run([str(BINARY), *args], cwd=root, check=True, capture_output=True, timeout=120)
            with self.assertRaises(RuntimeError):
                CapsuleWorker(BINARY, root)
            makefile.write_text(fixture(normal, effect=True))
            with W05Worker(BINARY, root) as worker:
                self.assertEqual(worker.readiness, "ordinary-checked-envelope-no-supported-set")
                self.assertFalse((root / "conversion-count").exists())
                parent = worker.process.pid
                children = set()
                for index, outcome in enumerate(("succeeded", "failed", "interrupted", "succeeded"), 1):
                    (root / "shared").write_text(f"value-{index}\n")
                    for i in range(6):
                        (root / f"out{i}").unlink(missing_ok=True)
                    if outcome == "failed":
                        (root / "allow").unlink()
                    else:
                        (root / "allow").touch()
                    if outcome == "interrupted":
                        os.mkfifo(root / "gate")
                        makefile.write_text(fixture("printf ready > started-{i}; read x < gate; cp shared out{i}", True))
                    else:
                        makefile.write_text(fixture(normal, True))
                    stats = root / f"stats-{index}.jsonl"
                    update_args = [*args[:-6], f"--stats-json={stats}", *goals]
                    result = worker.request(update_args)
                    self.assertEqual(result["returncode"], 0, result["stderr"])
                    self.assertEqual(result["cache_admission"], "ordinary", result)
                    self.assertEqual(result["admission_detail"], "ordinary-no-resident-reseed-required")
                    self.assertEqual(int(result["adopted_generation"]), index)
                    self.assertEqual(result["delta_bytes"], 0)
                    self.assertEqual(worker.process.pid, parent)
                    self.assertEqual((root / "build.ninja").resolve().parent,
                                     Path(result["published_generation"]).resolve())
                    records = [json.loads(line) for line in stats.read_text().splitlines()]
                    self.assertEqual(len(records), 1)
                    self.assertNotIn(records[0]["pid"], children)
                    children.add(records[0]["pid"])
                    values = records[0]["counters"]
                    self.assertGreater(values.get("dependency.authoritative_node_constructions", 0), 0)
                    self.assertFalse(values.get("capsule.component.resident_roots", 0))
                    self.assertFalse(values.get("capsule.snapshot.aggregate_emitted", 0))
                    self.assertEqual((root / "conversion-count").read_text(), "x\n" * index)
                    if outcome == "interrupted":
                        # Ninja's recipe launcher can create separate process groups.
                        # Adopt and reap only the descendants of this fixture.
                        libc = ctypes.CDLL(None, use_errno=True)
                        prior = ctypes.c_int()
                        if libc.prctl(37, ctypes.byref(prior), 0, 0, 0) != 0 or libc.prctl(36, 1, 0, 0, 0) != 0:
                            raise OSError(ctypes.get_errno(), "subreaper setup failed")
                        child = subprocess.Popen(ninja, cwd=root, stdout=subprocess.PIPE,
                                                 stderr=subprocess.STDOUT, start_new_session=True)
                        owned = {}
                        def collect(pid):
                            stat = Path(f"/proc/{pid}/stat")
                            try:
                                value = stat.read_text().rsplit(")", 1)[1].split()
                                owned[pid] = value[19]
                                children = Path(f"/proc/{pid}/task/{pid}/children").read_text().split()
                            except FileNotFoundError:
                                return
                            for item in children:
                                collect(int(item))
                        try:
                            deadline = time.monotonic() + 15
                            while not all((root / f"started-{i}").exists() for i in range(min(jobs, 2))) and time.monotonic() < deadline:
                                if child.poll() is not None:
                                    break
                                time.sleep(0.01)
                            self.assertTrue(all((root / f"started-{i}").exists() for i in range(min(jobs, 2))))
                        finally:
                            collect(child.pid)
                            if child.poll() is None:
                                os.killpg(child.pid, signal.SIGKILL)
                            for pid, start in owned.items():
                                if pid == child.pid:
                                    continue
                                try:
                                    current = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19]
                                    if current == start:
                                        os.kill(pid, signal.SIGKILL)
                                except (FileNotFoundError, ProcessLookupError):
                                    pass
                            self.assertNotEqual(child.wait(timeout=15), 0)
                            deadline = time.monotonic() + 15
                            survivors = set(owned) - {child.pid}
                            while survivors and time.monotonic() < deadline:
                                for pid in list(survivors):
                                    try:
                                        os.waitpid(pid, os.WNOHANG)
                                    except ChildProcessError:
                                        pass
                                    try:
                                        current = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19]
                                    except FileNotFoundError:
                                        survivors.remove(pid)
                                    else:
                                        if current != owned[pid]:
                                            survivors.remove(pid)
                                if survivors:
                                    time.sleep(0.01)
                            child.stdout.close()
                            self.assertEqual(libc.prctl(36, prior.value, 0, 0, 0), 0)
                            self.assertFalse(survivors, f"fixture descendants survived: {survivors}")
                        (root / "gate").unlink()
                    else:
                        execution = subprocess.run(ninja, cwd=root, capture_output=True, timeout=120)
                        self.assertEqual(execution.returncode == 0, outcome == "succeeded", execution)
                        if outcome == "succeeded":
                            for i in range(6):
                                self.assertEqual((root / f"out{i}").read_text(), f"value-{index}\n")
                    reconciled = worker.refresh(update_args,
                                                base_generation=result["published_generation"],
                                                execution_status=outcome)
                    self.assertEqual(reconciled["cache_admission"], "ordinary-reconciled")
                    self.assertTrue(reconciled["ordinary_validation_required"])
                    self.assertEqual(reconciled["execution_status"], outcome)
                    self.assertEqual(worker.process.pid, parent)
                    if index == 1:
                        for stale_schema in (b"capsule-worker-update-v1", b"capsule-worker-reconcile-v1"):
                            payload = [stale_schema, os.fsencode(root),
                                       fields([os.fsencode(arg) for arg in update_args]),
                                       fields([os.fsencode(k + "=" + v) for k, v in os.environ.items()]),
                                       worker.worker_profile, str(_umask()).encode(), b"0"]
                            if stale_schema == b"capsule-worker-reconcile-v1":
                                payload.append(b"succeeded")
                            encoded = fields(payload)
                            worker.process.stdin.write(struct.pack(">I", len(encoded)) + encoded)
                            worker.process.stdin.flush()
                            stale = decode(worker._read())
                            self.assertEqual(stale[11], b"refused-before-conversion")
                            self.assertEqual(stale[10], b"1")
                        self.assertEqual((root / "conversion-count").read_text(), "x\n")
                old_publication = worker.publication
                makefile.write_text("$(error intentional conversion failure)\n")
                failed = worker.request(args)
                self.assertNotEqual(failed["returncode"], 0)
                self.assertEqual(worker.publication, old_publication)
                self.assertEqual(worker.refresh(args, base_generation=old_publication,
                                                execution_status="unknown")["cache_admission"],
                                 "ordinary-reconciled")
                makefile.write_text(fixture(normal, True))
                subprocess.run([str(BINARY), *args], cwd=root, check=True,
                               capture_output=True, timeout=120)
                self.assertEqual((root / "conversion-count").read_text(), "x\n" * 5)
                with self.assertRaisesRegex(RuntimeError, "reconciliation was refused"):
                    worker.refresh(args, base_generation=old_publication,
                                   execution_status="succeeded")
                (root / "shared").write_text("after-competitor\n")
                for i in range(6):
                    (root / f"out{i}").unlink(missing_ok=True)
                recovered = worker.request(args)
                self.assertEqual(recovered["cache_admission"], "ordinary")
                self.assertEqual(recovered["adopted_generation"], "5")
                self.assertEqual((root / "conversion-count").read_text(), "x\n" * 6)
                subprocess.run(ninja, cwd=root, check=True, capture_output=True, timeout=120)
                for i in range(6):
                    self.assertEqual((root / f"out{i}").read_text(), "after-competitor\n")

    def test_ordinary_worker_missing_and_malformed_seed_have_no_startup_effect(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-empty-") as name:
            root = Path(name)
            (root / "Makefile").write_text("$(file >>effects,x)\nall:\n\t@:\n")
            with W05Worker(BINARY, root) as worker:
                self.assertEqual(worker.readiness, "ordinary-missing-seed")
                self.assertFalse((root / "effects").exists())
            (root / ".kati_capsules").write_bytes(b"not a valid capsule")
            with W05Worker(BINARY, root) as worker:
                self.assertEqual(worker.readiness, "ordinary-unverified-seed")
                self.assertFalse((root / "effects").exists())
            foreign = root / "foreign"
            foreign.mkdir()
            (foreign / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n\t@cp source output\n")
            (foreign / "source").write_text("foreign\n")
            subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                            "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                            "--internal-capsule-refresh=delta", "all"], cwd=foreign,
                           check=True, capture_output=True, timeout=120)
            (root / ".kati_capsules").write_bytes((foreign / ".kati_capsules").read_bytes())
            with W05Worker(BINARY, root) as worker:
                self.assertEqual(worker.readiness, "ordinary-unverified-seed")
                self.assertFalse((root / "effects").exists())

    def test_converter_route_metrics_bind_resident_and_capsules_off(self):
        with tempfile.TemporaryDirectory(prefix="omktr-route-metrics-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            source = root / "source"
            output = root / "output"
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                "\t@cat source > output\n")
            source.write_text("first")
            output.write_text("")
            os.utime(output, (1, 1))
            env = dict(os.environ, r=name)
            options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                       "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                       "--internal-capsule-refresh=delta"]
            stats_arg = f"--stats-json={stats}"

            def run(*command):
                return subprocess.run(command, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            run(str(BINARY), *options, stats_arg, "all")
            initial = json.loads(stats.read_text())
            self.assertEqual(initial["converter_route"]["role"], "external")
            run("sh", "./ninja.sh", "-j1", "all")
            self.assertEqual(output.read_text(), "first")
            run(str(BINARY), *options, "all")
            self.assertEqual(json.loads(stats.read_text()), initial)
            stats.unlink()

            with mock.patch.dict(os.environ, env, clear=True), W05Worker(
                    BINARY, root, lifecycle_diagnostics=True) as worker:
                result = worker.request([*options, stats_arg, "all"])
                self.assertEqual(result["returncode"], 0, result)
                live = json.loads(stats.read_text())
                route = live["converter_route"]
                lifecycle = result["lifecycle"]
                self.assertEqual(live["pid"], lifecycle["useful_converter_pid"])
                self.assertEqual(route["schema"], "capsule-converter-route-v4")
                self.assertEqual(route["role"], "update")
                self.assertEqual(route["parent_pid"], lifecycle["parent_pid"])
                self.assertEqual(route["request"], lifecycle["request_id"])
                self.assertEqual(route["validation"], "scan")
                self.assertEqual(route["monitor"], "not-selected")
                self.assertEqual(route["events"]["capsule.converter.monitor_reads"], 0)
                self.assertEqual(route["fact_census"]["schema"],
                                 "typed-observation-census-v3")
                self.assertGreater(route["fact_census"]["by_route"]["scan"][
                    "exists"]["unique"], 0)
                self.assertEqual(route["events"]["capsule.component.resident_roots"], 1)
                self.assertEqual(route["events"]["capsule.paged.aggregate_consumed_roots"], 1)
                self.assertEqual(route["events"]["capsule.paged.aggregate_consumed_nodes"], 3)
                self.assertEqual(route["events"]["capsule.ordinary_reconstructions"], 0)
                self.assertNotIn("capsule.ordinary_reconstructions", live["counters"])
                self.assertGreater(live["counters"][
                    "capsule.fact_checks.aggregate_trace.exists.completed"], 0)
                # The generated graph must produce a new product after the
                # resident conversion has consumed the checked graph.
                source.write_text("warm")
                output.unlink()
                run("sh", "./ninja.sh", "-j1", "all")
                self.assertEqual(output.read_text(), "warm")
                reconciliation = worker.refresh(
                    [*options, stats_arg, "all"],
                    base_generation=result["published_generation"],
                    execution_status="succeeded")
                self.assertEqual(reconciliation["returncode"], 0, reconciliation)
                self.assertEqual(json.loads(stats.read_text()), live)

            unsupported = {}
            with mock.patch.dict(os.environ, env, clear=True), CapsuleWorker(
                    BINARY, root) as worker:
                for acquire in (False, True):
                    stats.unlink()
                    result = worker.request([*options, stats_arg, "all"], _acquire=acquire)
                    self.assertEqual(result["returncode"], 0, result)
                    row = json.loads(stats.read_text())
                    role = "acquire" if acquire else "request"
                    self.assertEqual(row["converter_route_status"], "unsupported-role")
                    self.assertEqual(row["converter_diagnostic_role"], role)
                    self.assertNotIn("converter_route", row)
                    unsupported[role] = row
            stats.unlink()
            run(str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=off",
                stats_arg, "all")
            off_row = json.loads(stats.read_text())
            off = off_row["converter_route"]
            self.assertEqual((off["role"], off["validation"], off["parent_pid"]),
                             ("external", "off", 0))
            self.assertEqual(off["monitor"], "not-selected")
            self.assertEqual(off["events"]["capsule.converter.monitor_reads"], 0)
            self.assertEqual(off["events"]["capsule.paged.aggregate_consumed_roots"], 0)
            self.assertGreater(off["events"]["dependency.ordinary_resolver_entries"], 0)
            self.assertGreater(off["events"]["recipe.command_evaluation_calls"], 0)
            other = root / "uninvoked"
            other.mkdir()
            (other / "Makefile").write_text("all:\n\t@true\n")
            stats.unlink()
            subprocess.run([str(BINARY), *options, "--internal-capsule-validation=journal",
                            stats_arg, "all"], cwd=other, env=env, check=True,
                           capture_output=True, timeout=120)
            uninvoked = json.loads(stats.read_text())
            self.assertEqual(uninvoked["converter_route"]["monitor"],
                             "selected-uninvoked")
            self.assertEqual(uninvoked["converter_route"]["events"][
                "capsule.converter.monitor_reads"], 0)
            print(json.dumps(dict(witness="live-converter-route-v4", initial=initial,
                                  warm=live, update=lifecycle,
                                  reconcile=reconciliation["lifecycle"], off=off_row,
                                  uninvoked=uninvoked,
                                  unsupported=unsupported,
                                  unprofiled_rows=0), sort_keys=True), flush=True)

    def test_typed_snapshot_owner_adopts_and_reopens_in_same_parent(self):
        import fcntl

        with tempfile.TemporaryDirectory(prefix="omktr-worker-typed-") as name:
            root = Path(name)
            makefile = root / "Makefile"
            source = root / "source"
            product = root / "output"
            stats = root / "stats.jsonl"
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", f"--stats-json={stats}", "all"]

            def write_recipe(value):
                makefile.write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                    f"\t@printf '%s' '{value}' > output; cat source >> output\n")

            def stats_row():
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1)
                return json.loads(rows[0])

            def counters():
                return stats_row()["counters"]

            def execute(expected):
                result = subprocess.run(["ninja", "-j1", "all"], cwd=root,
                                        env=env, capture_output=True, timeout=120)
                self.assertEqual(result.returncode, 0, result)
                self.assertEqual(product.read_text(), expected)

            env = dict(os.environ)
            env.pop("r", None)
            write_recipe("recipe-0:")
            source.write_text("seed")
            product.write_text("old")
            os.utime(product, (1, 1))
            result = subprocess.run([str(BINARY), *arguments], cwd=root,
                                    env=env, capture_output=True, timeout=120)
            self.assertEqual(result.returncode, 0, result)
            self.assertEqual(counters().get("capsule.paged.aggregate_capture_actions"),
                             1)
            execute("recipe-0:seed")

            with mock.patch.dict(os.environ, env, clear=True), W05Worker(BINARY, root) as automatic:
                self.assertEqual(automatic.readiness, "typed-resident")
                stats.unlink()
                checked = automatic.request(arguments)
                self.assertEqual(checked["cache_admission"], "unchanged", checked)
                self.assertEqual(counters().get("capsule.component.resident_roots"), 1)
                self.assertEqual(automatic.refresh(arguments,
                                                  base_generation=checked["published_generation"],
                                                  execution_status="succeeded")["cache_admission"],
                                 "reconciled-unchecked")

            origin = next((root / ".omktr-generations").glob("*/current")).resolve()
            old_manifest = (origin / "manifest").read_bytes()
            with (origin / ".lease").open("a+b") as reader, mock.patch.dict(
                    os.environ, env, clear=True):
                fcntl.flock(reader, fcntl.LOCK_SH)
                with CapsuleWorker(BINARY, root) as worker:
                    parent = worker.process.pid
                    revision = 0
                    for step in range(1, 101):
                        edit_recipe = step % 2 == 0
                        if edit_recipe:
                            write_recipe(f"recipe-{step}:")
                            revision += 1
                        source.write_text(f"source-{step}")
                        os.utime(product, (1, 1))
                        stats.unlink()
                        result = worker.request(arguments, update=True)
                        self.assertEqual(result["returncode"], 0, result)
                        row = stats_row()
                        current = row["counters"]
                        self.assertNotEqual(row["pid"], parent)
                        self.assertLessEqual(result["delta_bytes"], 64 * 1024)
                        self.assertEqual(result["admission"],
                                         "adopted" if edit_recipe else "unchanged",
                                         (result, current))
                        self.assertEqual(result["adopted_generation"], str(revision))
                        self.assertEqual(result["delta_values"], 0)
                        self.assertGreater(result["delta_bytes"], 0)
                        self.assertEqual(worker.process.pid, parent)
                        if edit_recipe:
                            self.assertEqual(current.get("capsule.paged.aggregate_capture_actions"),
                                             1, current)
                        else:
                            self.assertGreater(current.get("capsule.component.resident_roots", 0),
                                               0, current)
                            self.assertEqual(current.get("capsule.component.loaded_pages", 0),
                                             0, current)
                            self.assertEqual(current.get("dependency.authoritative_node_constructions", 0),
                                             0, current)
                        latest = step if edit_recipe else step - 1
                        execute(f"recipe-{latest}:source-{step}")
                        if step <= 8:
                            self.assertEqual((origin / "manifest").read_bytes(),
                                             old_manifest)
                        if step == 8:
                            fcntl.flock(reader, fcntl.LOCK_UN)
                    self.assertFalse(origin.exists(), origin)
                    with self.assertRaises(ValueError):
                        worker.request(arguments, update=True, base_generation="0")
                    refreshed = worker.refresh(arguments, execution_status="failed")
                    self.assertTrue(refreshed["ordinary_validation_required"])
                    os.utime(product, (1, 1))
                    source.write_text("reopened")
                    stats.unlink()
                    reopened = worker.request(arguments)
                    self.assertEqual(reopened["returncode"], 0, reopened)
                    self.assertEqual(counters().get("capsule.component.resident_roots"), 1)
                    self.assertEqual(worker.process.pid, parent)
                    execute("recipe-100:reopened")

    def test_scoped_persistent_sidecar_corruption_and_swap(self):
        for mode in ("corrupt", "swap", "export-all"):
            with (self.subTest(mode=mode),
                  tempfile.TemporaryDirectory(prefix="omktr-scoped-proof-") as name):
                parent = Path(name)
                wires = []
                for label in ("first", "second"):
                    root = parent / label
                    root.mkdir()
                    env = dict(os.environ, r=str(root), OMKTR_WORKSPACE_BUILD="1")
                    (root / "source").write_text("input")
                    (root / "output").write_text("")
                    os.utime(root / "output", (1, 1))
                    (root / "Makefile").write_text(
                        ".SUFFIXES:\n.PHONY: all\nall: output\n"
                        "SIDECAR_DEFAULT := four\n"
                        f"output: export ALPHA := {label}\n"
                        "output: unexport BETA := two\n"
                        "output: export GAMMA := three\n"
                        "output: source\n"
                        "\t@set -x; printf '%s|%s|%s|%s|%s|%s|%s' "
                        "'$(ALPHA)' '$(BETA)' '$(GAMMA)' "
                        "\"$${ALPHA-unset}\" \"$${BETA-unset}\" "
                        "\"$${GAMMA-unset}\" \"$${SIDECAR_DEFAULT-unset}\" > $@; printf x >> actions\n")
                    args = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                            "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                            "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                            f"--stats-json={root / 'stats.jsonl'}", "all"]
                    def run(*command):
                        return subprocess.run(command, cwd=root, env=env, check=True,
                                              capture_output=True, timeout=120)
                    run(str(BINARY), *args)
                    cold = json.loads((root / "stats.jsonl").read_text())["counters"]
                    self.assertGreater(cold.get(
                        "capsule.safety.scoped_persistent_staged", 0), 0, cold)
                    run("sh", "./ninja.sh", "-j1", "all")
                    run(str(BINARY), *args)
                    with mock.patch.dict(os.environ, env, clear=True):
                        with CapsuleWorker(BINARY, root) as worker:
                            receipt = worker.request(args, update=True)
                            self.assertEqual(receipt["returncode"], 0, receipt)
                    warm = json.loads((root / "stats.jsonl").read_text().splitlines()[-1])["counters"]
                    self.assertGreater(warm.get(
                        "capsule.safety.scoped_persistent_wire_hits", 0), 0, warm)
                    owner = Path(receipt["published_generation"])
                    graph = owner / ".kati_capsules.chunk-paged-manifest"
                    if not graph.is_file():
                        ref = owner / ".kati_capsules.chunk-paged-ref"
                        wrapper = decode(ref.read_bytes())
                        self.assertEqual(wrapper[0], b"OMKTR_GRAPH1")
                        reference = decode(wrapper[2])
                        self.assertEqual(reference[0], b"graph-reference-v1")
                        graph = owner.parent / os.fsdecode(reference[1]) / os.fsdecode(reference[2])
                        def file_identity(path):
                            stat = path.stat()
                            return ":".join(map(str, (stat.st_dev, stat.st_ino,
                                stat.st_mode, stat.st_size, *divmod(stat.st_mtime_ns, 10**9),
                                *divmod(stat.st_ctime_ns, 10**9))))
                        self.assertEqual(file_identity(graph.parent / "manifest"),
                                         os.fsdecode(reference[3]))
                        self.assertEqual(file_identity(graph), os.fsdecode(reference[4]))
                    self.assertEqual(graph.name, ".kati_capsules.chunk-paged-manifest")
                    sidecar = graph.with_name(".kati_capsules.chunk-paged-safety")
                    self.assertTrue(sidecar.is_file(), sidecar)
                    wires.append((root, sidecar, sidecar.read_bytes(), args, env))
                self.assertNotEqual(wires[0][2], wires[1][2])
                root, sidecar, _, args, env = wires[0]
                if mode == "export-all":
                    makefile = root / "Makefile"
                    makefile.write_text(".EXPORT_ALL_VARIABLES:\n" + makefile.read_text())
                else:
                    sidecar.write_bytes(b"corrupt" if mode == "corrupt" else wires[1][2])
                stats = root / "stats.jsonl"
                stats.unlink()
                if mode == "export-all":
                    with mock.patch.dict(os.environ, env, clear=True):
                        with CapsuleWorker(BINARY, root) as worker:
                            result = worker.request(args, update=True)
                            self.assertEqual(result["returncode"], 0, result)
                else:
                    with mock.patch.dict(os.environ, env, clear=True):
                        with self.assertRaisesRegex(RuntimeError, "no valid capsule advice"):
                            CapsuleWorker(BINARY, root)
                    subprocess.run([str(BINARY), *args], cwd=root, env=env,
                                   check=True, capture_output=True, timeout=120)
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1, rows)
                counters = json.loads(rows[0])["counters"]
                self.assertEqual(counters.get(
                    "capsule.safety.scoped_persistent_admission_hits", 0), 0,
                    counters)
                if mode != "export-all":
                    self.assertEqual(counters.get(
                        "capsule.paged.aggregate_consumed_roots", 0), 0, counters)
                    self.assertGreater(counters.get(
                        "dependency.authoritative_node_constructions", 0), 0, counters)
                (root / "output").unlink()
                subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                               env=env, check=True, capture_output=True,
                               timeout=120)
                # Explicit unexport wins even under .EXPORT_ALL_VARIABLES.
                default = "four" if mode == "export-all" else "unset"
                expected = f"first|two|three|first|unset|three|{default}"
                self.assertEqual((root / "output").read_text(), expected)
                if mode == "export-all":
                    reference = parent / "ordinary"
                    reference.mkdir()
                    (reference / "Makefile").write_text((root / "Makefile").read_text())
                    (reference / "source").write_text("input")
                    ordinary_env = dict(env, r=str(reference))
                    subprocess.run([str(BINARY), "--emit-ninja=.", "--no-cache", "-j1",
                                    "--internal-graph-capsules=off", "all"],
                                   cwd=reference, env=ordinary_env, check=True,
                                   capture_output=True, timeout=120)
                    subprocess.run(["ninja", "-j1", "all"], cwd=reference,
                                   env=ordinary_env, check=True,
                                   capture_output=True, timeout=120)
                    self.assertEqual((root / "output").read_bytes(),
                                     (reference / "output").read_bytes())

    def test_typed_direct_multiple_exact_bindings_and_exports(self):
        import fcntl

        for edit in ("binding", "export"):
            with (self.subTest(edit=edit),
                  tempfile.TemporaryDirectory(prefix="omktr-scope-bindings-") as name,
                  tempfile.TemporaryDirectory(prefix="omktr-scope-sidecar-") as controls):
                root = Path(name)
                marker = Path(controls) / "capacity"
                stats = root / "stats.jsonl"
                env = dict(os.environ, r=str(root), OMKTR_WORKSPACE_BUILD="1",
                           OMKTR_TEST_REQUEST_SIDECAR_MARKER=str(marker))
                options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                           "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                           "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                           f"--stats-json={stats}"]

                def makefile(beta="two", beta_export=False, extra=False):
                    state = "export" if beta_export else "unexport"
                    extra_scopes = ("output: DELTA := four\n"
                                    "output: EPSILON := five\n") if extra else ""
                    return ("GLOBAL_MARKER = present\n.SUFFIXES:\n"
                            ".PHONY: all observe\nall: output\n"
                            "output: export ALPHA := one\n"
                            f"output: {state} BETA := {beta}\n"
                            "output: export GAMMA := three\n" + extra_scopes +
                            "output: source\n"
                            "\t@set -x; printf '%s|%s|%s|%s|%s|%s' "
                            "'$(ALPHA)' '$(BETA)' '$(GAMMA)' "
                            "\"$${ALPHA-unset}\" \"$${BETA-unset}\" "
                            "\"$${GAMMA-unset}\" > $@; printf x >> actions\n"
                            "observe:\n"
                            "\t@printf '%s' '$(if $(filter GLOBAL_MARKER,$(.VARIABLES)),visible,missing)' > observed\n")

                def run(*args):
                    return subprocess.run(args, cwd=root, env=env, check=True,
                                          capture_output=True, timeout=120)

                def counters():
                    rows = stats.read_text().splitlines()
                    self.assertEqual(len(rows), 1, rows)
                    return json.loads(rows[0])["counters"]

                (root / "source").write_text("source")
                (root / "output").write_text("")
                os.utime(root / "output", (1, 1))
                (root / "Makefile").write_text(makefile())
                run(str(BINARY), *options, "all")
                cold = counters()
                self.assertGreater(cold.get(
                    "capsule.safety.scoped_persistent_staged", 0), 0, cold)
                print(json.dumps({"multi_scope": "cold", "edit": edit,
                                  "counters": cold}, sort_keys=True),
                      flush=True)
                run("sh", "./ninja.sh", "-j1", "all")
                self.assertEqual((root / "output").read_text(),
                                 "one|two|three|one|unset|three")
                self.assertEqual((root / "actions").read_text(), "x")
                (root / "actions").unlink()
                reference_commands = []
                for direct in (False, True):
                    reference = root / ("warm-direct" if direct else "warm-ninja")
                    reference.mkdir()
                    (reference / "Makefile").write_text(makefile())
                    (reference / "source").write_text("source")
                    args = [str(BINARY), "-j1", "--internal-graph-capsules=off"]
                    if not direct:
                        args.extend(("--emit-ninja=.", "--no-cache"))
                    result = subprocess.run([*args, "all"], cwd=reference, env=env,
                                            check=True, text=True, capture_output=True,
                                            timeout=120)
                    if not direct:
                        result = subprocess.run(["ninja", "-j1", "all"], cwd=reference,
                                                env=env, check=True, text=True,
                                                capture_output=True, timeout=120)
                    self.assertEqual((reference / "output").read_text(),
                                     "one|two|three|one|unset|three")
                    self.assertEqual((reference / "actions").read_text(), "x")
                    trace = [line for line in (result.stdout + result.stderr).splitlines()
                             if line.startswith("+ ")]
                    self.assertEqual(len(trace), 2, result.stdout + result.stderr)
                    reference_commands.append(trace)
                self.assertEqual(reference_commands[0], reference_commands[1])
                # Capture against settled output kinds before starting the worker.
                run(str(BINARY), *options, "all")
                with mock.patch.dict(os.environ, env, clear=True), ExitStack() as leases:
                    with CapsuleWorker(BINARY, root) as worker:
                        stats.unlink()
                        receipt = worker.request([*options, "all"], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        warm = counters()
                        self.assertEqual(warm.get(
                            "capsule.paged.aggregate_consumed_roots"), 1, warm)
                        self.assertGreater(warm.get(
                            "capsule.aggregate.scoped_view_reuses", 0), 0, warm)
                        self.assertGreater(warm.get(
                            "capsule.prepared_demand_replays", 0), 0, warm)
                        self.assertGreater(warm.get(
                            "capsule.safety.scoped_persistent_admission_hits", 0),
                                           0, warm)
                        self.assertGreater(warm.get(
                            "capsule.aggregate.scoped_owned_scope_reuses", 0),
                                           0, warm)
                        self.assertEqual(warm.get(
                            "dependency.authoritative_node_constructions", 0), 0,
                            warm)
                        self.assertGreater(warm.get(
                            "emission.shards.owned_publication_checks", 0), 0, warm)
                        owner = (root / "build.ninja").resolve().parent
                        self.assertEqual((root / "ninja.sh").resolve().parent, owner)
                        authority_names = ("manifest", ".omktr-shard-manifest",
                                           ".omktr-recipe-descriptors")
                        authority = {name: (owner / name).read_bytes()
                                     for name in authority_names}
                        (root / "output").unlink()
                        launch = run("sh", "./ninja.sh", "-j1", "all")
                        trace = [line for line in (launch.stdout + launch.stderr).decode().splitlines()
                                 if line.startswith("+ ")]
                        self.assertEqual(trace, reference_commands[0])
                        self.assertEqual((root / "output").read_text(),
                                         "one|two|three|one|unset|three")
                        self.assertEqual((root / "actions").read_text(), "x")
                        # Hold the generation open across the next publication.
                        lease = leases.enter_context((owner / ".lease").open("rb"))
                        fcntl.flock(lease, fcntl.LOCK_SH)
                        self.assertEqual(authority, {name: (owner / name).read_bytes()
                                                     for name in authority_names})
                        print(json.dumps({"multi_scope": "warm", "edit": edit,
                                          "counters": warm}, sort_keys=True),
                              flush=True)
                        self.assertEqual(warm.get(
                            "capsule.request_sidecar.opened_scopes"), 2, warm)
                        self.assertGreater(warm.get(
                            "capsule.scope_checkpoint.evaluation_builds", 0), 0,
                                           warm)
                        self.assertGreater(warm.get(
                            "capsule.scope_checkpoint.retained_hits", 0), 0,
                                           warm)
                        self.assertGreater(warm.get(
                            "capsule.scope_checkpoint.declaration_fence_hits", 0),
                                           0, warm)
                        for name in ("capsule.scope_checkpoint.admission_scope_enumerations",
                                     "capsule.scope_checkpoint.refresh_scope_enumerations",
                                     "capsule.scope_checkpoint.live_reconstructions",
                                     "capsule.arena.root_key_serializations"):
                            self.assertEqual(warm.get(name, 0), 0, warm)
                        self.assertGreater(warm.get(
                            "capsule.scope_checkpoint.prelude_fence_hits", 0),
                                           0, warm)
                        self.assertGreater(warm.get(
                            "capsule.safety.scoped_persistent_request_hits", 0),
                                           0, warm)
                        charged = warm["capsule.request_sidecar.live_capacity_peak"]
                        self.assertGreater(charged, 0)
                        if edit == "binding":
                            for phase in ("sidecar-refused", "sidecar-recovered"):
                                if phase == "sidecar-refused":
                                    marker.write_text("0")
                                else:
                                    marker.unlink()
                                stats.unlink()
                                receipt = worker.request([*options, "all"], update=True)
                                self.assertEqual(receipt["returncode"], 0, receipt)
                                checked = counters()
                                if phase == "sidecar-refused":
                                    self.assertEqual(checked.get(
                                        "capsule.request_sidecar.allocation_refused"),
                                        1, checked)
                                    for key in ("capsule.request_sidecar.opened_scopes",
                                                "capsule.scope_checkpoint.evaluation_builds",
                                                "capsule.scope_checkpoint.declaration_fence_hits",
                                                "capsule.scope_checkpoint.retained_hits",
                                                "capsule.aggregate.scoped_view_checks",
                                                "capsule.prepared_demand_replays",
                                                "capsule.paged.aggregate_consumed_roots"):
                                        self.assertEqual(checked.get(key, 0), 0, checked)
                                    self.assertGreater(checked.get(
                                        "dependency.authoritative_node_constructions", 0),
                                        0, checked)
                                else:
                                    self.assertEqual(checked.get(
                                        "capsule.request_sidecar.live_capacity_peak"),
                                        charged, checked)
                                    self.assertGreater(checked.get(
                                        "capsule.aggregate.scoped_view_reuses", 0),
                                        0, checked)
                                    self.assertGreater(checked.get(
                                        "capsule.scope_checkpoint.retained_hits", 0),
                                        0, checked)
                                    self.assertEqual(checked.get(
                                        "capsule.prepared_demand_replays"), 1, checked)
                                self.assertEqual(checked.get(
                                    "emission.shards.owned_publication_checks"), 1,
                                    checked)
                                (root / "output").unlink()
                                (root / "actions").unlink()
                                run("sh", "./ninja.sh", "-j1", "all")
                                self.assertEqual((root / "output").read_text(),
                                                 "one|two|three|one|unset|three")
                                self.assertEqual((root / "actions").read_text(), "x")
                                self.assertEqual(authority, {
                                    name: (owner / name).read_bytes()
                                    for name in authority_names})
                                print(json.dumps({"multi_scope": phase,
                                                  "counters": checked},
                                                 sort_keys=True), flush=True)
                        stats.unlink()
                        repeated = worker.request([*options, "all"], update=True)
                        self.assertEqual(repeated["returncode"], 0, repeated)
                        clean = counters()
                        self.assertEqual(clean.get(
                            "capsule.paged.aggregate_consumed_roots"), 1, clean)
                        self.assertGreater(clean.get(
                            "capsule.safety.scoped_persistent_admission_hits", 0),
                                           0, clean)
                        self.assertGreater(clean.get(
                            "capsule.aggregate.scoped_owned_scope_reuses", 0),
                                           0, clean)
                        print(json.dumps({"multi_scope": "second-warm", "edit": edit,
                                          "counters": clean}, sort_keys=True),
                              flush=True)
                        changed = makefile("changed" if edit == "binding" else "two",
                                           beta_export=edit == "export")
                        (root / "Makefile").write_text(changed)
                        stats.unlink()
                        receipt = worker.request([*options, "all"], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        self.assertNotEqual((root / "build.ninja").resolve().parent,
                                            owner)
                        self.assertEqual(authority, {name: (owner / name).read_bytes()
                                                     for name in authority_names})
                        updated = counters()
                        self.assertGreater(updated.get(
                            "capsule.aggregate.scoped_view_mismatches", 0), 0,
                            updated)
                        self.assertEqual(updated.get(
                            "capsule.paged.aggregate_consumed_roots", 0), 0,
                            updated)
                        run("sh", "./ninja.sh", "-j1", "all")
                        expected = ("one|changed|three|one|unset|three"
                                    if edit == "binding" else
                                    "one|two|three|one|two|three")
                        self.assertEqual((root / "output").read_text(), expected)
                        for goals in (("all", "observe"), ("observe", "all")):
                            stats.unlink()
                            receipt = worker.request([*options, *goals], update=True)
                            self.assertEqual(receipt["returncode"], 0, receipt)
                            self.assertEqual(counters().get(
                                "capsule.paged.aggregate_consumed_roots", 0), 0)
                            run("sh", "./ninja.sh", "-j1", *goals)
                            self.assertEqual((root / "observed").read_text(), "visible")
                        (root / "Makefile").write_text(makefile(extra=True))
                        stats.unlink()
                        receipt = worker.request([*options, "all"], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        self.assertEqual(counters().get(
                            "capsule.paged.aggregate_consumed_roots", 0), 0)
                        run("sh", "./ninja.sh", "-j1", "all")
                        self.assertEqual((root / "output").read_text(),
                                         "one|two|three|one|unset|three")

                for direct in (False, True):
                    reference = root / ("direct" if direct else "ordinary")
                    reference.mkdir()
                    (reference / "Makefile").write_text(changed)
                    (reference / "source").write_text("source")
                    args = [str(BINARY), "-j1", "--internal-graph-capsules=off"]
                    if not direct:
                        args.extend(("--emit-ninja=.", "--no-cache"))
                    subprocess.run([*args, "all", "observe"], cwd=reference,
                                   env=env, check=True, capture_output=True,
                                   timeout=120)
                    if not direct:
                        subprocess.run(["ninja", "-j1", "all", "observe"],
                                       cwd=reference, env=env, check=True,
                                       capture_output=True, timeout=120)
                    self.assertEqual((reference / "output").read_text(), expected)
                    self.assertEqual((reference / "observed").read_text(), "visible")

    def test_canonical_multi_root_dirty_alias_uses_current_scope(self):
        with tempfile.TemporaryDirectory(prefix="omktr-scope-multiroot-") as name:
            roots = {mode: Path(name) / mode for mode in ("reuse", "off", "direct")}
            for root in roots.values():
                root.mkdir()
                (root / "source").write_text("input")
                (root / "gate").write_text("gate")

            def makefile(global_value, token, alias_dirty):
                return (".SUFFIXES:\n.PHONY: first second left-alias right-alias\n"
                        f"GLOBAL := {global_value}\n" +
                        ("NAMESPACE_TOKEN := visible\n" if token else "") +
                        "first: MODE := alpha-$(GLOBAL)\n"
                        "second: MODE := beta-$(GLOBAL)\n"
                        "first: left-alias\nsecond: right-alias\n"
                        "left-alias: shared" + (" gate" if alias_dirty else "") + "\n"
                        "right-alias: shared\nshared: source\n"
                        "\t@printf '%s|%s' '$(MODE)' "
                        "'$(if $(filter NAMESPACE_TOKEN,$(.VARIABLES)),yes,no)' > $@; "
                        "printf x >> actions\n")

            phases = [
                (("first", "second"), "one", False, False, "alpha-one|no"),
                (("first", "second"), "one", False, False, "alpha-one|no"),
                (("second", "first"), "one", False, False, "beta-one|no"),
                (("first", "second"), "two", True, True, "alpha-two|yes"),
            ]
            for index, (goals, value, token, dirty, expected) in enumerate(phases):
                for mode, root in roots.items():
                    (root / "Makefile").write_text(makefile(value, token, dirty))
                    (root / "shared").unlink(missing_ok=True)
                    (root / "actions").unlink(missing_ok=True)
                    stats = root / f"stats-{index}.jsonl"
                    flags = (["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                              "--internal-capsule-snapshot=arena"] if mode == "reuse"
                             else ["--internal-graph-capsules=off"])
                    if mode != "direct":
                        flags.extend(("--emit-ninja=.", "--no-cache"))
                    subprocess.run([str(BINARY), "-j1", *flags,
                                    f"--stats-json={stats}", *goals], cwd=root,
                                   check=True, capture_output=True, timeout=120)
                    if mode != "direct":
                        subprocess.run(["ninja", "-j1", *goals], cwd=root,
                                       check=True, capture_output=True, timeout=120)
                    self.assertEqual((root / "shared").read_text(), expected)
                    self.assertEqual((root / "actions").read_text(), "x")
                    if mode == "reuse":
                        counters = json.loads(stats.read_text())["counters"]
                        self.assertEqual(counters.get(
                            "capsule.paged.aggregate_consumed_roots", 0), 0, counters)
                        self.assertGreater(counters.get(
                            "dependency.authoritative_node_constructions", 0), 0,
                                           counters)
                        print(json.dumps({"multi_root_phase": index,
                                          "goals": goals, "counters": counters},
                                         sort_keys=True), flush=True)

    def test_scoped_stage_refusal_releases_draft_charge(self):
        for mode in ("automatic", "allocation"):
          with (self.subTest(mode=mode),
                tempfile.TemporaryDirectory(prefix="omktr-scoped-stage-release-") as name):
            root = Path(name)
            stats = root / "stats.jsonl"
            env = dict(os.environ, r=str(root), OMKTR_WORKSPACE_BUILD="1")
            if mode == "allocation":
                env["OMKTR_TEST_SCOPED_STAGE_INSPECTION_ALLOCATION"] = "1"
            args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                    "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                    f"--stats-json={stats}", "all"]
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\n"
                "output: export ALPHA := one\noutput: source\n"
                "\t@printf '%s|%s' '$(ALPHA)' " +
                ("'$+'" if mode == "automatic" else "'fixed'") + " > $@\n")
            (root / "source").write_text("input")
            (root / "output").write_text("")
            os.utime(root / "output", (1, 1))
            subprocess.run(args, cwd=root, env=env, check=True,
                           capture_output=True, timeout=120)
            counters = json.loads(stats.read_text())["counters"]
            self.assertGreater(counters.get(
                "capsule.safety.scoped_stage_charge_released", 0), 0, counters)
            self.assertEqual(counters.get(
                "capsule.safety.scoped_persistent_staged", 0), 0, counters)
            if mode == "allocation":
                self.assertEqual(counters.get(
                    "capsule.safety.scoped_stage_allocation_scope_restored"), 1,
                                 counters)
            subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                           env=env, check=True, capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(),
                             "one|source" if mode == "automatic" else "one|fixed")

    def test_scoped_binding_projection_unwind(self):
        import fcntl

        for phase, binding in (("stage", "ALPHA"), ("stage", "GLOBAL"),
                               ("find", "GLOBAL"), ("copy", "ALPHA")):
            with (self.subTest(phase=phase, binding=binding),
                  tempfile.TemporaryDirectory(prefix="omktr-binding-unwind-") as name):
                root = Path(name)
                stats = root / "stats.jsonl"
                env = dict(os.environ, r=str(root), OMKTR_WORKSPACE_BUILD="1")
                if phase in ("find", "copy"):
                    marker = root / "inject-binding-failure"
                    if phase == "find":
                        env["OMKTR_TEST_SCOPED_FIND_BINDING_ALLOCATION"] = binding
                        env["OMKTR_TEST_SCOPED_FIND_BINDING_MARKER"] = str(marker)
                    else:
                        env["OMKTR_TEST_SCOPED_COPY_ALLOCATION"] = binding
                        env["OMKTR_TEST_SCOPED_COPY_MARKER"] = str(marker)
                options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                           "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                           "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                           f"--stats-json={stats}", "all"]
                (root / "Makefile").write_text(
                    "GLOBAL := global-value\n.SUFFIXES:\n.PHONY: all\n"
                    "all: output\noutput: export ALPHA := local-value\n"
                    "output: source\n"
                    "\t@printf '%s|%s|%s' '$(ALPHA)' '$(GLOBAL)' "
                    '"$${ALPHA-unset}" > $@\n')
                (root / "source").write_text("input")
                (root / "output").write_text("")
                os.utime(root / "output", (1, 1))

                def convert(environment):
                    stats.unlink(missing_ok=True)
                    subprocess.run([str(BINARY), *options], cwd=root, env=environment,
                                   check=True, capture_output=True, timeout=120)
                    return json.loads(stats.read_text())["counters"]

                def execute(environment):
                    (root / "output").unlink(missing_ok=True)
                    subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                                   env=environment, check=True, capture_output=True,
                                   timeout=120)
                    self.assertEqual((root / "output").read_text(),
                                     "local-value|global-value|local-value")

                def ordinary():
                    (root / "output").unlink(missing_ok=True)
                    subprocess.run([str(BINARY), "-j1", "--internal-graph-capsules=off", "all"],
                                   cwd=root, env=env, check=True,
                                   capture_output=True, timeout=120)
                    self.assertEqual((root / "output").read_text(),
                                     "local-value|global-value|local-value")

                if phase == "stage":
                    injected = dict(env, OMKTR_TEST_SCOPED_STAGE_BINDING_ALLOCATION=binding)
                    counters = convert(injected)
                    self.assertEqual(counters.get(
                        "capsule.safety.binding_projection_allocation_injected"), 1,
                                     counters)
                    self.assertEqual(counters.get(
                        "capsule.safety.scoped_stage_allocation_scope_restored"), 1,
                                     counters)
                    self.assertGreater(counters.get(
                        "capsule.safety.scoped_stage_charge_released", 0), 0, counters)
                    self.assertEqual(counters.get(
                        "capsule.safety.scoped_persistent_staged", 0), 0, counters)
                    execute(env)
                    ordinary()
                    counters = convert(env)
                    self.assertGreater(counters.get(
                        "capsule.safety.scoped_persistent_staged", 0), 0, counters)
                    execute(env)
                else:
                    convert(env)
                    execute(env)
                    convert(env)
                    with mock.patch.dict(os.environ, env, clear=True):
                        with CapsuleWorker(BINARY, root) as worker:
                            stats.unlink(missing_ok=True)
                            result = worker.request(options, env=env, update=True)
                            self.assertEqual(result["returncode"], 0, result)
                            warm = json.loads(stats.read_text())["counters"]
                            self.assertGreater(warm.get(
                                "capsule.safety.scoped_persistent_wire_hits", 0), 0, warm)
                            owner = (root / "build.ninja").resolve().parent
                            manifest = (owner / "manifest").read_bytes()
                            with (owner / ".lease").open("rb") as lease:
                                fcntl.flock(lease, fcntl.LOCK_SH)
                                held = os.fstat(lease.fileno())
                                marker.touch()
                                stats.unlink(missing_ok=True)
                                result = worker.request(options, env=env, update=True)
                                self.assertEqual(result["returncode"], 0, result)
                                counters = json.loads(stats.read_text())["counters"]
                                if phase == "find":
                                    self.assertEqual(counters.get(
                                        "capsule.safety.binding_projection_allocation_injected"), 1,
                                                     counters)
                                    self.assertEqual(counters.get(
                                        "capsule.safety.scoped_find_projection_scope_restored"), 1,
                                                     counters)
                                    self.assertEqual(counters.get(
                                        "capsule.safety.scoped_find_projection_refused"), 1,
                                                     counters)
                                    self.assertEqual(counters.get(
                                        "capsule.safety.scoped_find_lookup_allocation_refused"), 1,
                                                     counters)
                                    self.assertGreater(counters.get(
                                        "capsule.safety.scoped_owned_builds", 0), 0, counters)
                                else:
                                    self.assertEqual(counters.get(
                                        "capsule.scope_copy.test_attempt"), 1, counters)
                                    self.assertGreater(counters.get(
                                        "capsule.request_sidecar.allocation_refused", 0), 0,
                                                       counters)
                                self.assertFalse(marker.exists())
                                self.assertEqual(counters.get(
                                    "capsule.admission.reset_compatibility", 0), 0, counters)
                                execute(env)
                                ordinary()
                                stats.unlink(missing_ok=True)
                                result = worker.request(options, env=env, update=True)
                                self.assertEqual(result["returncode"], 0, result)
                                counters = json.loads(stats.read_text())["counters"]
                                self.assertGreater(counters.get(
                                    "capsule.safety.scoped_persistent_admission_hits", 0), 0,
                                                   counters)
                                execute(env)
                                self.assertEqual((owner / "manifest").read_bytes(), manifest)
                                named = (owner / ".lease").stat()
                                self.assertEqual((held.st_dev, held.st_ino),
                                                 (named.st_dev, named.st_ino))

    def test_scoped_owned_memo_partial_budget_falls_back(self):
        with tempfile.TemporaryDirectory(prefix="omktr-scoped-memo-budget-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            env = dict(os.environ, r=str(root), OMKTR_WORKSPACE_BUILD="1",
                       OMKTR_TEST_SCOPED_MEMO_PARTIAL="1")
            options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                       "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                       "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                       f"--stats-json={stats}", "all"]
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\n"
                "output: export ALPHA := one\noutput: unexport BETA := two\n"
                "output: export GAMMA := three\noutput: source\n"
                "\t@printf '%s|%s|%s|%s|%s|%s' '$(ALPHA)' '$(BETA)' "
                "'$(GAMMA)' \"$${ALPHA-unset}\" \"$${BETA-unset}\" "
                "\"$${GAMMA-unset}\" > $@; printf x >> actions\n")
            (root / "source").write_text("source")
            (root / "output").write_text("")
            os.utime(root / "output", (1, 1))
            for _ in range(2):
                subprocess.run([str(BINARY), *options], cwd=root, env=env,
                               check=True, capture_output=True, timeout=120)
                subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                               env=env, check=True, capture_output=True, timeout=120)
            (root / "actions").unlink()
            with mock.patch.dict(os.environ, env, clear=True), CapsuleWorker(BINARY, root) as worker:
                stats.unlink()
                receipt = worker.request(options, update=True)
                self.assertEqual(receipt["returncode"], 0, receipt)
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1, rows)
                counters = json.loads(rows[0])["counters"]
                self.assertEqual(counters.get("capsule.safety.scoped_owned_budget_refusals"),
                                 1, counters)
                self.assertEqual(counters.get("capsule.safety.scoped_owned_budget_remaining"),
                                 32, counters)
                self.assertEqual(counters.get("capsule.safety.scoped_owned_hits", 0),
                                 0, counters)
                self.assertEqual(counters.get("capsule.safety.scoped_owned_builds", 0),
                                 0, counters)
                self.assertEqual(counters.get("capsule.paged.aggregate_consumed_roots"),
                                 1, counters)
                (root / "output").unlink()
                subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                               env=env, check=True, capture_output=True, timeout=120)
                self.assertEqual((root / "output").read_text(),
                                 "one|two|three|one|unset|three")
                self.assertEqual((root / "actions").read_text(), "x")

    def test_ordinary_worker_source_effect_runs_once_per_request(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-evaluation-") as name:
            root = Path(name)
            (root / "Makefile").write_text(
                "$(file >>evaluations,x)\n.SUFFIXES:\n.PHONY: all\n"
                "all: output\noutput:\n\t@printf result > output\n")
            args = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                    "--internal-capsule-refresh=delta", f"--stats-json={root / 'stats.jsonl'}",
                    "all"]
            with W05Worker(BINARY, root) as worker:
                self.assertEqual(worker.readiness, "ordinary-missing-seed")
                parent = worker.process.pid
                self.assertFalse((root / "evaluations").exists())
                receipt = worker.request(args)
                self.assertEqual(receipt["returncode"], 0, receipt)
                self.assertEqual(receipt["cache_admission"], "ordinary", receipt)
                rows = (root / "stats.jsonl").read_text().splitlines()
                self.assertEqual(len(rows), 1, rows)
                self.assertNotEqual(json.loads(rows[0])["pid"], parent)
                self.assertEqual(worker.process.pid, parent)
                self.assertEqual((root / "evaluations").read_text(), "x\n")
                subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                               check=True, capture_output=True, timeout=120)
                self.assertEqual((root / "output").read_text(), "result")
                self.assertEqual((root / "evaluations").read_text(), "x\n")

    def test_composed_scoped_owner_and_census(self):
        self.check_composed_scoped_owner_and_census(False)

    def test_composed_scoped_automatic_uses_request_guard(self):
        self.check_composed_scoped_owner_and_census(True)

    def check_composed_scoped_owner_and_census(self, automatic):
        import fcntl

        with tempfile.TemporaryDirectory(prefix="omktr-composed-scope-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            env = dict(os.environ, r=name, OMKTR_WORKSPACE_BUILD="1")
            options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                       "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                       "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                       f"--stats-json={stats}", "all"]
            source_reference = "$<" if automatic else "source"
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\n"
                "output: export FIRST := one\noutput: SECOND := two\n"
                "output: source\n\t@printf '%s:%s:' '$(FIRST)' '$(SECOND)' > $@; "
                f"cat {source_reference} >> $@\n")
            (root / "source").write_text("input")
            (root / "output").write_text("")
            os.utime(root / "output", (1, 1))

            def run(*args):
                return subprocess.run(args, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            run(str(BINARY), *options)
            cold = json.loads(stats.read_text())["counters"]
            if automatic:
                self.assertEqual(cold.get("capsule.safety.scoped_persistent_staged", 0), 0, cold)
            else:
                self.assertGreater(cold.get("capsule.safety.scoped_persistent_staged", 0), 0, cold)
            run("sh", "./ninja.sh", "-j1", "all")
            run(str(BINARY), *options)
            owner = (root / "build.ninja").resolve().parent
            names = ("manifest", ".omktr-shard-manifest", ".omktr-recipe-descriptors")
            authority = {name: (owner / name).read_bytes() for name in names}
            with (owner / ".lease").open("rb") as lease, mock.patch.dict(
                    os.environ, env, clear=True):
                fcntl.flock(lease, fcntl.LOCK_SH)
                with CapsuleWorker(BINARY, root, lifecycle_diagnostics=True) as worker:
                    stats.unlink()
                    result = worker.request(options, update=True)
                    self.assertEqual(result["returncode"], 0, result)
                    row, = (json.loads(line) for line in stats.read_text().splitlines())
                    self.assertEqual(row["pid"], result["lifecycle"]["useful_converter_pid"])
                    counters, route = row["counters"], row["converter_route"]
                    self.assertEqual(route["schema"], "capsule-converter-route-v4")
                    self.assertEqual(route["role"], "update")
                    self.assertEqual(counters.get("capsule.paged.aggregate_consumed_roots"), 1, counters)
                    self.assertGreater(counters.get("capsule.aggregate.scoped_view_reuses", 0), 0, counters)
                    if automatic:
                        self.assertEqual(counters.get("capsule.safety.scoped_persistent_admission_hits", 0), 0, counters)
                        self.assertGreater(counters.get("capsule.safety.scoped_owned_hits", 0), 0, counters)
                    else:
                        for key in ("capsule.safety.scoped_persistent_admission_hits",
                                    "capsule.safety.scoped_persistent_wire_hits",
                                    "capsule.safety.scoped_persistent_request_hits",
                                    "capsule.scope_checkpoint.retained_hits",
                                    "capsule.request_sidecar.borrowed_preparation_bytes"):
                            self.assertGreater(counters.get(key, 0), 0, counters)
                        for key in ("capsule.scope_checkpoint.live_reconstructions",
                                    "capsule.scope_checkpoint.admission_scope_enumerations",
                                    "capsule.scope_checkpoint.refresh_scope_enumerations"):
                            self.assertEqual(counters.get(key, 0), 0, counters)
                    self.assertGreater(counters.get("emission.shards.owned_publication_checks", 0), 0, counters)
                    self.assertEqual(counters.get("dependency.authoritative_node_constructions", 0), 0, counters)
                    census = route["fact_census"]
                    self.assertEqual(census["schema"], "typed-observation-census-v3")
                    for kind, total in census["by_kind"].items():
                        for field, count in total.items():
                            self.assertEqual(count, sum(scope.get(kind, {}).get(field, 0)
                                                        for scope in census["by_scope"].values()))
                    self.assertGreater(counters.get("capsule.request_sidecar.live_capacity_peak", 0), 0, counters)
                    (root / "output").unlink()
                    run("sh", "./ninja.sh", "-j1", "all")
                    self.assertEqual((root / "output").read_text(), "one:two:input")
                    self.assertEqual(authority, {name: (owner / name).read_bytes() for name in names})
                    print(json.dumps({"composed_scoped_owner": owner.name, "automatic": automatic,
                                      "route": route, "counters": counters}, sort_keys=True),
                          flush=True)

    def test_typed_direct_scoped_view_with_owned_shards(self):
        with tempfile.TemporaryDirectory(prefix="omktr-scope-shards-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            env = dict(os.environ, r=str(root), OMKTR_WORKSPACE_BUILD="1")
            options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                       "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                       "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                       f"--stats-json={stats}", "all"]
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\n"
                "output: export VALUE := scoped\noutput: source\n"
                "\t@printf '%s:%s' '$(VALUE)' \"$${VALUE-unset}\" > $@; "
                "printf x >> actions\n")
            (root / "source").write_text("source")
            (root / "output").write_text("")
            os.utime(root / "output", (1, 1))
            subprocess.run([str(BINARY), *options], cwd=root, env=env,
                           check=True, capture_output=True, timeout=120)
            subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                           env=env, check=True, capture_output=True, timeout=120)
            self.assertEqual((root / "output").read_text(), "scoped:scoped")
            self.assertEqual((root / "actions").read_text(), "x")
            (root / "actions").unlink()
            with mock.patch.dict(os.environ, env, clear=True):
                with CapsuleWorker(BINARY, root) as worker:
                    stats.unlink()
                    receipt = worker.request(options, update=True)
                    self.assertEqual(receipt["returncode"], 0, receipt)
                    rows = stats.read_text().splitlines()
                    self.assertEqual(len(rows), 1, rows)
                    counters = json.loads(rows[0])["counters"]
                    self.assertEqual(counters.get(
                        "capsule.paged.aggregate_consumed_roots"), 1, counters)
                    self.assertGreater(counters.get(
                        "capsule.aggregate.scoped_view_reuses", 0), 0, counters)
                    self.assertGreater(counters.get(
                        "emission.shards.owned_publication_checks", 0), 0,
                        counters)
                    generation = (root / "build.ninja").resolve().parent
                    self.assertTrue((generation / ".omktr-shard-manifest").is_file())
                    self.assertEqual((root / "ninja.sh").resolve().parent,
                                     generation)
                    print(json.dumps({"direct_scope": "owned-shards",
                                      "counters": counters}, sort_keys=True),
                          flush=True)
                    (root / "output").unlink()
                    subprocess.run(["sh", "./ninja.sh", "-j1", "all"],
                                   cwd=root, env=env, check=True,
                                   capture_output=True, timeout=120)
                    self.assertEqual((root / "output").read_text(), "scoped:scoped")
                    self.assertEqual((root / "actions").read_text(), "x")

    def test_packed_owned_nested_emission_capacity_and_recovery(self):
        import fcntl

        with (tempfile.TemporaryDirectory(prefix="omktr-nested-emission-") as tmp,
              tempfile.TemporaryDirectory(prefix="omktr-nested-controls-") as controls):
            root = Path(tmp)
            marker = Path(controls) / "capacity"
            env = dict(os.environ, r=str(root),
                       OMKTR_TEST_REQUEST_SIDECAR_MARKER=str(marker))
            sources = [f"nested-input-{index:05d}" for index in range(4096)]
            for source in sources:
                (root / source).write_text("initial\n")
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\noutput: " +
                " ".join(sources) + "\n\t@cp $< $@; printf x >> actions\n")
            (root / "output").write_text("old\n")
            args = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-emission-shards=force",
                    "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                    "--internal-capsule-recipe-identity=full", "--internal-capsule-validation=scan",
                    "--internal-capsule-refresh=restart", "--internal-capsule-admission=forced"]
            prefix = "capsule.request_sidecar."

            def run(*command):
                return subprocess.run(command, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            def request(phase):
                expected = phase + "\n"
                stats = root / (phase + ".jsonl")
                (root / sources[0]).write_text(expected)
                (root / "actions").unlink(missing_ok=True)
                os.utime(root / "output", (1, 1))
                run(str(BINARY), *args, f"--stats-json={stats}", "all")
                row, = stats.read_text().splitlines()
                decoded = json.loads(row)
                counters = decoded["counters"]
                route = decoded["converter_route"]
                self.assertEqual(
                    (route["schema"], route["role"], route["validation"],
                     route["monitor"]),
                    ("capsule-converter-route-v4", "external", "scan", "not-selected"))
                census = route["fact_census"]
                self.assertEqual(census["schema"], "typed-observation-census-v3")
                self.assertEqual(census["identity"], "scoped-logical-operation")
                lexical = census["by_scope"]["workspace-lexical"]
                typed = census["by_scope"]["typed-context"]
                self.assertNotIn("rule_membership", lexical)
                self.assertGreater(lexical["exists"]["unique"], 0, census)
                self.assertGreater(typed["exists"]["overflow"], 0, census)
                for field in ("operations", "unique", "repeated", "unknown", "overflow", "refused"):
                    self.assertEqual(census["by_kind"]["exists"][field],
                                     lexical["exists"][field] + typed["exists"][field], census)
                consumed = counters.get("capsule.paged.aggregate_consumed_nodes", 0)
                self.assertEqual(route["events"]["capsule.paged.aggregate_consumed_nodes"],
                                 consumed)
                if consumed:
                    for key in ("capsule.snapshot.legacy_record_decodes",
                                "capsule.root_facades"):
                        self.assertEqual(route["events"][key], 0, route)
                owner = (root / "build.ninja").resolve().parent
                self.assertEqual((root / "ninja.sh").resolve().parent, owner)
                launch = run("sh", "./ninja.sh", "-j1", "all")
                self.assertEqual((root / "output").read_text(), expected)
                self.assertEqual((root / "actions").read_text(), "x")
                print(json.dumps(dict(nested_emission=phase, owner=owner.name,
                                      output=expected, launch=launch.returncode,
                                      converter_route=route, counters=counters),
                                 sort_keys=True), flush=True)
                return owner, counters

            request("capture")
            owner, warm = request("warm")
            self.assertEqual(warm.get("capsule.paged.aggregate_consumed_nodes"),
                             len(sources) + 2, warm)
            before = warm[prefix + "emission_decode_capacity_before"]
            after = warm[prefix + "emission_decode_capacity_after"]
            used = warm[prefix + "live_capacity_peak"]
            self.assertGreater(after - before, 64 * 1024, warm)
            self.assertEqual(warm.get(prefix + "emission_decodes"), 1, warm)
            self.assertGreater(warm.get(prefix + "borrowed_preparation_bytes", 0),
                               0, warm)
            self.assertEqual(warm.get(prefix + "opened_scopes"), 1, warm)
            self.assertEqual(warm.get("capsule.admission.request_sidecar_owned_bytes"),
                             used, warm)
            model = warm["capsule.admission.model_registered_reserved_bytes"]
            self.assertGreater(model, 0, warm)
            self.assertLessEqual(model, 1024 * 1024, warm)
            self.assertEqual(warm.get("capsule.admission.sidecar_and_model_reserved_bytes"),
                             used + model, warm)
            self.assertEqual(warm.get("capsule.admission.partial_pool_model_reserved_bytes"),
                             model, warm)
            local = warm["capsule.admission.partial_pool_request_sidecar_reserved_bytes"]
            process = warm["capsule.admission.partial_pool_process_sidecar_reserved_bytes"]
            self.assertEqual(local, used, warm)
            self.assertEqual(process, local, warm)
            self.assertEqual(warm.get("capsule.admission.partial_pool_request_sidecar_is_included"),
                             1, warm)
            self.assertEqual(warm.get("capsule.admission.partial_pool_registered_sidecars_reserved_bytes"),
                             process + model, warm)
            for scope in ("model", "model_staging", "unregistered", "sidecars"):
                self.assertEqual(
                    warm.get(f"capsule.admission.partial_pool_{scope}_unmeasured"),
                    1, warm)
            self.assertEqual(warm.get("capsule.prepared_demand_replays"), 1, warm)

            names = ("manifest", ".omktr-shard-manifest",
                     ".omktr-recipe-descriptors")
            authority = {name: (owner / name).read_bytes() for name in names}
            with (owner / ".lease").open("rb") as lease:
                fcntl.flock(lease, fcntl.LOCK_SH)
                lease_identity = _identity(os.fstat(lease.fileno()))
                with (owner / ".lease").open("rb") as competing_lease:
                    with self.assertRaises(BlockingIOError):
                        fcntl.flock(competing_lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
                old_launcher = ("sh", str(owner / "ninja.sh"), "-j1",
                                "-t", "commands", "all")
                expected_commands = run(*old_launcher).stdout
                self.assertIn(b"nested-input-00000", expected_commands)

                def old_reader(phase):
                    self.assertEqual(run(*old_launcher).stdout, expected_commands)
                    self.assertEqual(_identity((owner / ".lease").stat()),
                                     lease_identity)
                    self.assertEqual(
                        {name: (owner / name).read_bytes() for name in names},
                        authority)
                    print(json.dumps(dict(
                        nested_emission=phase, old_owner=owner.name,
                        command_sha256=hashlib.sha256(expected_commands).hexdigest())),
                        flush=True)

                marker.write_text(str(after - 1))
                ordinary, pressure = request("nested-emission-refused")
                self.assertNotEqual(ordinary, owner)
                self.assertEqual(pressure.get(prefix + "opened_scopes"), 1,
                                 pressure)
                self.assertEqual(pressure.get(prefix + "allocation_refused"), 1,
                                 pressure)
                self.assertEqual(pressure.get(prefix + "emission_decode_attempts"),
                                 1, pressure)
                self.assertEqual(pressure.get(prefix + "emission_decode_capacity_before"),
                                 before, pressure)
                self.assertEqual(pressure.get(prefix + "emission_decodes", 0), 0,
                                 pressure)
                self.assertEqual(pressure.get(prefix + "remaining_on_refusal"), 0,
                                 pressure)
                self.assertEqual(pressure.get("capsule.prepared_demand_replays", 0),
                                 0, pressure)
                self.assertEqual(pressure.get("capsule.paged.aggregate_consumed_roots", 0),
                                 0, pressure)
                self.assertGreater(pressure.get(
                    "dependency.authoritative_node_constructions", 0), 0, pressure)
                self.assertEqual(pressure.get("capsule.paged.publish_refused"),
                                 1, pressure)
                old_reader("old-after-pressure")

                marker.unlink()
                _, recaptured = request("cold-recapture")
                self.assertEqual(recaptured.get("capsule.paged.aggregate_capture_nodes"),
                                 len(sources) + 2, recaptured)
                self.assertGreater(recaptured.get("capsule.paged.streamed_stage_pages", 0),
                                   0, recaptured)
                self.assertEqual(recaptured.get("capsule.prepared_demand_replays", 0),
                                 0, recaptured)
                old_reader("old-after-recapture")
                _, recovered = request("recovered")
                self.assertEqual(recovered.get(prefix + "emission_decode_capacity_after"),
                                 after, recovered)
                self.assertEqual(recovered.get("capsule.prepared_demand_replays"),
                                 1, recovered)
                old_reader("old-after-recovery")

    def test_typed_direct_scoped_late_refusal_uses_same_generator(self):
        with tempfile.TemporaryDirectory(prefix="omktr-scope-late-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            env = dict(os.environ, r=str(root),
                       OMKTR_TEST_SCOPED_PRELUDE="refuse")
            options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                       "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                       "--internal-capsule-refresh=delta", f"--stats-json={stats}", "all"]
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\n"
                "output: export VALUE := first\noutput: source\n"
                "\t@printf '%s:%s' '$(VALUE)' \"$${VALUE-unset}\" > $@; "
                "printf x >> actions\n")
            (root / "source").write_text("source")
            (root / "output").write_text("")
            os.utime(root / "output", (1, 1))
            subprocess.run([str(BINARY), *options], cwd=root, env=env,
                           check=True, capture_output=True, timeout=120)
            subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env,
                           check=True, capture_output=True, timeout=120)
            self.assertEqual((root / "actions").read_text(), "x")
            (root / "actions").unlink()
            os.utime(root / "output", (1, 1))
            with mock.patch.dict(os.environ, env, clear=True):
                with CapsuleWorker(BINARY, root) as worker:
                    stats.unlink()
                    receipt = worker.request(options, update=True)
                    self.assertEqual(receipt["returncode"], 0, receipt)
                    rows = stats.read_text().splitlines()
                    self.assertEqual(len(rows), 1, rows)
                    counters = json.loads(rows[0])["counters"]
                    self.assertGreater(counters.get(
                        "capsule.aggregate.scoped_view_checks", 0), 0, counters)
                    self.assertEqual(counters.get(
                        "capsule.aggregate.scoped_same_generator_fallbacks"),
                        1, counters)
                    self.assertEqual(counters.get(
                        "capsule.prepared_demand_replays", 0), 0, counters)
                    self.assertEqual(counters.get(
                        "capsule.paged.aggregate_consumed_roots", 0), 0, counters)
                    print(json.dumps({"direct_scope": "late-refusal",
                                      "counters": counters}, sort_keys=True),
                          flush=True)
                    subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env,
                                   check=True, capture_output=True, timeout=120)
                    self.assertEqual((root / "output").read_text(), "first:first")
                    self.assertEqual((root / "actions").read_text(), "x")

    def test_typed_direct_exact_scoped_view_and_fallbacks(self):
        for edit in ("binding", "export"):
            with self.subTest(edit=edit), tempfile.TemporaryDirectory(
                    prefix="omktr-direct-scope-") as name:
                root = Path(name)
                stats = root / "stats.jsonl"
                env = dict(os.environ, r=str(root))
                options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                           "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                           "--internal-capsule-refresh=delta", f"--stats-json={stats}"]

                def makefile(binding="first", exported=True, inherited=False):
                    prefix = "all: export PARENT = inherited\n" if inherited else ""
                    operation = "export" if exported else "unexport"
                    assign = "=" if binding.startswith("$(shell") else ":="
                    inherited_command = (
                        "; printf ':%s' '$(PARENT)' >> $@" if inherited else "")
                    return ("GLOBAL_MARKER = present\nVALUE = global\n.SUFFIXES:\n.PHONY: all observe\n" + prefix +
                            "all: output\n" +
                            f"output: {operation} VALUE {assign} {binding}\n" +
                            "output: source\n"
                            "\t@printf '%s:%s' '$(VALUE)' \"$${VALUE-unset}\" > $@" +
                            inherited_command + "\n" +
                            "observe:\n"
                            "\t@printf '%s' '$(if $(filter GLOBAL_MARKER,$(.VARIABLES)),visible,missing)' > observed\n")

                def run(*args):
                    return subprocess.run(args, cwd=root, env=env, check=True,
                                          capture_output=True, timeout=120)

                def counters():
                    rows = stats.read_text().splitlines()
                    self.assertEqual(len(rows), 1, rows)
                    return json.loads(rows[0])["counters"]

                (root / "source").write_text("source")
                (root / "output").write_text("")
                os.utime(root / "output", (1, 1))
                (root / "Makefile").write_text(makefile())
                run(str(BINARY), *options, "all")
                print(json.dumps({"direct_scope": "cold", "edit": edit,
                                  "counters": counters()}, sort_keys=True),
                      flush=True)
                run("ninja", "-j1", "all")
                self.assertEqual((root / "output").read_text(), "first:first")
                with mock.patch.dict(os.environ, env, clear=True):
                    with CapsuleWorker(BINARY, root) as worker:
                        stats.unlink()
                        receipt = worker.request([*options, "all"], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        warm = counters()
                        self.assertEqual(warm.get(
                            "capsule.paged.aggregate_consumed_roots"), 1, warm)
                        self.assertGreater(warm.get(
                            "capsule.aggregate.scoped_view_reuses", 0), 0, warm)
                        for name in ("capsule.scope_checkpoint.declaration_fence_hits",
                                     "capsule.scope_checkpoint.retained_hits",
                                     "capsule.scope_checkpoint.prelude_fence_hits",
                                     "capsule.safety.scoped_persistent_request_hits"):
                            self.assertGreater(warm.get(name, 0), 0, warm)
                        for name in ("capsule.scope_checkpoint.live_reconstructions",
                                     "capsule.scope_checkpoint.admission_scope_enumerations",
                                     "capsule.scope_checkpoint.refresh_scope_enumerations",
                                     "capsule.arena.root_key_serializations"):
                            self.assertEqual(warm.get(name, 0), 0, warm)
                        self.assertGreater(warm.get(
                            "capsule.prepared_demand_replays", 0), 0, warm)
                        self.assertEqual(warm.get(
                            "dependency.authoritative_node_constructions", 0),
                            0, warm)
                        self.assertEqual(warm.get("capsule.root_facades", 0), 0,
                                         warm)
                        print(json.dumps({"direct_scope": "warm", "edit": edit,
                                          "counters": warm}, sort_keys=True),
                              flush=True)
                        run("ninja", "-j1", "all")
                        self.assertEqual((root / "output").read_text(), "first:first")
                        changed = makefile("second" if edit == "binding" else "first",
                                           exported=edit != "export")
                        (root / "Makefile").write_text(changed)
                        stats.unlink()
                        receipt = worker.request([*options, "all"], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        edited = counters()
                        self.assertGreater(edited.get(
                            "capsule.aggregate.admission_index", 0), 0, edited)
                        self.assertGreater(edited.get(
                            "capsule.aggregate.scoped_view_mismatches", 0), 0,
                            edited)
                        self.assertEqual(edited.get(
                            "capsule.paged.aggregate_consumed_roots", 0), 0, edited)
                        print(json.dumps({"direct_scope": "changed", "edit": edit,
                                          "counters": edited}, sort_keys=True),
                              flush=True)
                        run("ninja", "-j1", "all")
                        expected = "second:second" if edit == "binding" else "first:unset"
                        self.assertEqual((root / "output").read_text(), expected)

                        for targets in (("all", "observe"), ("observe", "all")):
                            stats.unlink()
                            receipt = worker.request([*options, *targets], update=True)
                            self.assertEqual(receipt["returncode"], 0, receipt)
                            self.assertEqual(counters().get(
                                "capsule.paged.aggregate_consumed_roots", 0), 0)
                            run("ninja", "-j1", *targets)
                            self.assertEqual((root / "observed").read_text(), "visible")

                for direct in (False, True):
                    reference = root / ("direct" if direct else "ordinary")
                    reference.mkdir()
                    (reference / "Makefile").write_text(changed)
                    (reference / "source").write_text("source")
                    args = [str(BINARY), "-j1", "--internal-graph-capsules=off"]
                    if not direct:
                        args.extend(("--emit-ninja=.", "--no-cache"))
                    subprocess.run([*args, "all", "observe"], cwd=reference,
                                   env=env, check=True, capture_output=True,
                                   timeout=120)
                    if not direct:
                        subprocess.run(["ninja", "-j1", "all", "observe"],
                                       cwd=reference, env=env, check=True,
                                       capture_output=True, timeout=120)
                    self.assertEqual((reference / "output").read_bytes(),
                                     (root / "output").read_bytes())
                    self.assertEqual((reference / "observed").read_bytes(),
                                     (root / "observed").read_bytes())

                (root / "Makefile").write_text(makefile(inherited=True))
                stats.unlink()
                run(str(BINARY), *options, "all")
                inherited = counters()
                self.assertEqual(inherited.get(
                    "capsule.paged.aggregate_consumed_roots", 0), 0, inherited)
                run("ninja", "-j1", "all")
                self.assertEqual((root / "output").read_text(), "first:first:inherited")

                effect_results = []
                for mode in ("reuse", "off"):
                    directory = root / ("effect-" + mode)
                    directory.mkdir()
                    (directory / "Makefile").write_text(makefile(
                        "$(shell printf x >> effect-log; printf first)"))
                    (directory / "source").write_text("source")
                    (directory / "output").write_text("")
                    os.utime(directory / "output", (1, 1))
                    trace = directory / "stats.jsonl"
                    args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-j1",
                            f"--internal-graph-capsules={mode}", "--internal-capsule-engine=arena",
                            "--internal-capsule-snapshot=arena", f"--stats-json={trace}",
                            "all"]
                    subprocess.run(args, cwd=directory, env=env, check=True,
                                   capture_output=True, timeout=120)
                    subprocess.run(["ninja", "-j1", "all"], cwd=directory,
                                   env=env, check=True, capture_output=True,
                                   timeout=120)
                    if mode == "reuse":
                        observed = json.loads(trace.read_text().splitlines()[-1])[
                            "counters"]
                        self.assertEqual(observed.get(
                            "capsule.paged.aggregate_consumed_roots", 0), 0,
                            observed)
                    effect_results.append(((directory / "output").read_bytes(),
                                           (directory / "effect-log").read_bytes()))
                self.assertEqual(effect_results[0], effect_results[1])

    def test_typed_direct_class_budget_uses_ordinary_guard(self):
        with tempfile.TemporaryDirectory(prefix="omktr-direct-budget-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            env = dict(os.environ)
            env.pop("r", None)
            goals = ("a", "b", "c", "d")
            options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                       "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                       "--internal-capsule-refresh=delta", f"--stats-json={stats}"]
            text = ".SUFFIXES:\n.PHONY: a b c d\n"
            for goal in goals:
                text += (f"{goal}: {goal}-out\n{goal}-out: {goal}-in\n"
                         f"\t@cat $< > $@ #{goal * 22000}\n")
                (root / f"{goal}-in").write_text(goal)
                (root / f"{goal}-out").write_text("")
                os.utime(root / f"{goal}-out", (1, 1))
            (root / "Makefile").write_text(text)
            subprocess.run([str(BINARY), *options, *goals], cwd=root, env=env,
                           check=True, capture_output=True, timeout=120)
            subprocess.run(["ninja", "-j1", *goals], cwd=root, env=env,
                           check=True, capture_output=True, timeout=120)
            with mock.patch.dict(os.environ, env, clear=True):
                with CapsuleWorker(BINARY, root) as worker:
                    stats.unlink()
                    receipt = worker.request([*options, *goals], update=True)
                    self.assertEqual(receipt["returncode"], 0, receipt)
                    rows = stats.read_text().splitlines()
                    self.assertEqual(len(rows), 1, rows)
                    counters = json.loads(rows[0])["counters"]
                    self.assertEqual(counters.get(
                        "capsule.paged.aggregate_consumed_roots"), 4, counters)
                    self.assertGreater(counters.get(
                        "capsule.safety.direct_class_budget_refusals", 0), 0,
                        counters)
                    self.assertLessEqual(counters.get(
                        "capsule.safety.direct_class_owned_bytes_peak", 0),
                        64 * 1024, counters)
                    print(json.dumps({"direct_class_budget": counters},
                                     sort_keys=True), flush=True)
                    subprocess.run(["ninja", "-j1", *goals], cwd=root, env=env,
                                   check=True, capture_output=True, timeout=120)
                    for goal in goals:
                        self.assertEqual((root / f"{goal}-out").read_text(), goal)

    def test_typed_direct_multiple_safety_classes_in_both_orders(self):
        for order in (("a", "b", "c", "d"), ("d", "c", "b", "a")):
            with self.subTest(order=order), tempfile.TemporaryDirectory(
                    prefix="omktr-direct-classes-") as name:
                root = Path(name)
                stats = root / "stats.jsonl"
                env = dict(os.environ)
                env.pop("r", None)
                options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                           "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                           "--internal-capsule-refresh=delta", f"--stats-json={stats}"]
                text = ".SUFFIXES:\n.PHONY: a b c d\n"
                for goal in ("a", "b", "c", "d"):
                    command = "cat $< > $@" if goal in ("a", "c") else "cp $< $@"
                    text += f"{goal}: {goal}-out\n{goal}-out: {goal}-in\n\t@{command}\n"
                    (root / f"{goal}-in").write_text(f"input-{goal}")
                    (root / f"{goal}-out").write_text("")
                    os.utime(root / f"{goal}-out", (1, 1))
                (root / "Makefile").write_text(text)
                subprocess.run([str(BINARY), *options, *order], cwd=root,
                               env=env, check=True, capture_output=True,
                               timeout=120)
                subprocess.run(["ninja", "-j1", *order], cwd=root, env=env,
                               check=True, capture_output=True, timeout=120)
                with mock.patch.dict(os.environ, env, clear=True):
                    with CapsuleWorker(BINARY, root) as worker:
                        stats.unlink()
                        receipt = worker.request([*options, *order], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        rows = stats.read_text().splitlines()
                        self.assertEqual(len(rows), 1, rows)
                        counters = json.loads(rows[0])["counters"]
                        self.assertEqual(counters.get(
                            "capsule.paged.aggregate_consumed_roots"), 4, counters)
                        self.assertEqual(counters.get(
                            "capsule.safety.direct_request_safe_components"), 4,
                            counters)
                        self.assertGreaterEqual(counters.get(
                            "capsule.safety.direct_class_stored", 0), 2, counters)
                        self.assertGreaterEqual(counters.get(
                            "capsule.safety.direct_class_cross_target_hits", 0),
                            2, counters)
                        print(json.dumps({"direct_classes": order,
                                          "counters": counters}, sort_keys=True),
                              flush=True)
                        subprocess.run(["ninja", "-j1", *order], cwd=root,
                                       env=env, check=True, capture_output=True,
                                       timeout=120)
                        for goal in order:
                            self.assertEqual((root / f"{goal}-out").read_text(),
                                             f"input-{goal}")

    def test_typed_direct_safety_class_and_observer_orders(self):
        for order in (("a", "b"), ("b", "a")):
            with self.subTest(order=order), tempfile.TemporaryDirectory(
                    prefix="omktr-direct-safety-") as name:
                root = Path(name)
                stats = root / "stats.jsonl"
                env = dict(os.environ)
                env.pop("r", None)
                options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                           "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                           "--internal-capsule-refresh=delta", f"--stats-json={stats}"]

                def makefile(value, directory=root):
                    (directory / "Makefile").write_text(
                        f"VALUE = {value}\n.SUFFIXES:\n.PHONY: a b observe\n"
                        "a: a-out\nb: b-out\n"
                        "a-out: a-in\n\t@printf '%s:' '$(VALUE)' > $@; cat $< >> $@\n"
                        "b-out: b-in\n\t@printf '%s:' '$(VALUE)' > $@; cat $< >> $@\n"
                        "observe:\n\t@printf '%s' '$(if $(filter VALUE,$(.VARIABLES)),visible,missing)' > observed\n")

                def run(*args):
                    return subprocess.run(args, cwd=root, env=env, check=True,
                                          capture_output=True, timeout=120)

                def counters():
                    rows = stats.read_text().splitlines()
                    self.assertEqual(len(rows), 1, rows)
                    return json.loads(rows[0])["counters"]

                for path, value in (("a-in", "alpha"), ("b-in", "beta"),
                                    ("a-out", ""), ("b-out", "")):
                    (root / path).write_text(value)
                    if path.endswith("-out"):
                        os.utime(root / path, (1, 1))
                makefile("first")
                run(str(BINARY), *options, *order)
                run("ninja", "-j1", *order)
                with mock.patch.dict(os.environ, env, clear=True):
                    with CapsuleWorker(BINARY, root) as worker:
                        stats.unlink()
                        receipt = worker.request([*options, *order], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        warm = counters()
                        self.assertEqual(warm.get(
                            "capsule.paged.aggregate_consumed_roots"), 2, warm)
                        self.assertGreater(warm.get(
                            "capsule.safety.direct_class_hits", 0), 0, warm)
                        self.assertEqual(warm.get(
                            "capsule.safety.direct_request_safe_components"), 2, warm)
                        print(json.dumps({"direct_safety": "warm", "order": order,
                                          "counters": warm}, sort_keys=True), flush=True)
                        run("ninja", "-j1", *order)
                        self.assertEqual((root / "a-out").read_text(), "first:alpha")
                        self.assertEqual((root / "b-out").read_text(), "first:beta")

                        makefile("second")
                        stats.unlink()
                        receipt = worker.request([*options, *order], update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        changed = counters()
                        self.assertGreater(changed.get(
                            "capsule.aggregate.admission_index", 0), 0, changed)
                        self.assertGreater(changed.get(
                            "capsule.safety.direct_class_inspections", 0), 0,
                            changed)
                        self.assertEqual(changed.get(
                            "capsule.safety.direct_class_hits", 0), 0, changed)
                        self.assertEqual(changed.get(
                            "capsule.aggregate.admission_proof", 0), 0, changed)
                        self.assertEqual(changed.get(
                            "capsule.paged.aggregate_consumed_roots", 0), 0,
                            changed)
                        self.assertGreater(changed.get(
                            "capsule.aggregate.typed_demand_fallbacks", 0), 0,
                            changed)
                        print(json.dumps({"direct_safety": "changed", "order": order,
                                          "counters": changed}, sort_keys=True), flush=True)
                        run("ninja", "-j1", *order)
                        self.assertEqual((root / "a-out").read_text(), "second:alpha")
                        self.assertEqual((root / "b-out").read_text(), "second:beta")

                        for requested in ((*order, "observe"),
                                          ("observe", *reversed(order))):
                            stats.unlink()
                            receipt = worker.request([*options, *requested], update=True)
                            self.assertEqual(receipt["returncode"], 0, receipt)
                            result = counters()
                            print(json.dumps({"direct_safety": "observer",
                                              "order": requested,
                                              "counters": result}, sort_keys=True),
                                  flush=True)
                            self.assertEqual(result.get(
                                "capsule.paged.aggregate_consumed_roots", 0), 0,
                                result)
                            run("ninja", "-j1", *requested)
                            self.assertEqual((root / "observed").read_text(), "visible")

                for direct in (False, True):
                    reference = root / ("direct" if direct else "ordinary")
                    reference.mkdir()
                    makefile("second", reference)
                    for path, value in (("a-in", "alpha"), ("b-in", "beta")):
                        (reference / path).write_text(value)
                    args = [str(BINARY), "-j1", "--internal-graph-capsules=off"]
                    if not direct:
                        args.extend(("--emit-ninja=.", "--no-cache"))
                    subprocess.run([*args, *order, "observe"], cwd=reference,
                                   env=env, check=True, capture_output=True,
                                   timeout=120)
                    if not direct:
                        subprocess.run(["ninja", "-j1", *order, "observe"],
                                       cwd=reference, env=env, check=True,
                                       capture_output=True, timeout=120)
                    for output in ("a-out", "b-out"):
                        self.assertEqual((reference / output).read_bytes(),
                                         (root / output).read_bytes())
                    self.assertEqual((reference / "observed").read_bytes(),
                                     (root / "observed").read_bytes())

    def test_indexed_typed_components_keep_clean_page_across_adoption(self):
        self.check_indexed_typed_components(False)

    def test_indexed_typed_components_with_owned_shards(self):
        self.check_indexed_typed_components(True)

    def test_lifecycle_typed_update_and_owned_launch(self):
        self.check_indexed_typed_components(True, lifecycle=True)

    def check_indexed_typed_components(self, sharded, lifecycle=False):
        import fcntl
        import hashlib

        with tempfile.TemporaryDirectory(prefix="omktr-worker-indexed-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", f"--stats-json={stats}",
                         "a", "b"]
            env = dict(os.environ)
            if sharded:
                arguments.insert(-2, "--internal-emission-shards=force")
                env["OMKTR_WORKSPACE_BUILD"] = "1"
            env.pop("r", None)
            env["OMKTR_WORKER_TEST_OLD_OWNER_PRESSURE"] = "1"

            def write(value, product="b-out", extra=""):
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n.PHONY: a b\na: a-out\n"
                    "a-out: a-in\n\t@cat a-in > a-out\n"
                    f"b: {product}{extra}\n{product}: b-in\n"
                    f"\t@printf '%s:' '{value}' > {product}; "
                    f"cat b-in >> {product}\n")

            def run(*args):
                return subprocess.run(args, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            def reset_stats():
                stats.unlink(missing_ok=True)

            def row():
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1, rows)
                return json.loads(rows[0])

            def witness(phase, **fields):
                if os.getenv("OMKTR_TYPED_WITNESS") == "1":
                    print(json.dumps({"phase": phase, **fields}, sort_keys=True,
                                     default=lambda data: data.decode(errors="replace")),
                          flush=True)

            def manifest_identity(path):
                record = path.stat()
                parts = (record.st_dev, record.st_ino, record.st_mode, record.st_size,
                         *divmod(record.st_mtime_ns, 10**9),
                         *divmod(record.st_ctime_ns, 10**9))
                return ":".join(map(str, parts))

            def check_ninja(product, content):
                result = run(*(["sh", "./ninja.sh"] if sharded else ["ninja"]),
                             "-j1", "a", "b")
                actual = {p: (root / p).read_text() for p in ("a-out", product)}
                witness("ninja", outputs=actual, stdout=result.stdout,
                        stderr=result.stderr)
                self.assertEqual(actual, {"a-out": "alpha", product: content})

            for filename, data in (("a-in", "alpha"), ("b-in", "beta"),
                                   ("a-out", ""), ("b-out", ""),
                                   ("b-other", ""), ("extra", "")):
                (root / filename).write_text(data)
                if filename.endswith(("out", "other")):
                    os.utime(root / filename, (1, 1))
            write("initial")
            run(str(BINARY), *arguments)
            if sharded:
                generation = (root / "build.ninja").resolve().parent
                self.assertIn(b"emission-manifest-v2",
                              (generation / ".omktr-shard-manifest").read_bytes())
                self.assertTrue(list(generation.glob(".omktr-emission-leaf-*")))
            self.assertEqual(row()["counters"].get(
                "capsule.aggregate.proof_captured"), 2, row())
            if sharded:
                partial = row()["counters"]["capsule.component.shared_draft_partial_grant"]
                self.assertGreater(partial, 0)
                self.assertLess(partial, 16 * 1024 * 1024)
            witness("seed", conversion=row())
            check_ninja("b-out", "initial:beta")
            origin = next((root / ".omktr-generations").glob("*/current")).resolve()
            manifest = (origin / "manifest").read_bytes()
            initial_pages = sorted(origin.glob("*.chunk-paged-component-[0-9]*"))
            self.assertEqual(len(initial_pages), 2, initial_pages)
            def page_identities():
                return {p.name: (_identity(p.stat()), hashlib.sha256(p.read_bytes()).hexdigest())
                        for p in initial_pages}
            original_pages = page_identities()
            with (origin / ".lease").open("a+b") as reader, mock.patch.dict(
                    os.environ, env, clear=True):
                fcntl.flock(reader, fcntl.LOCK_SH)
                with CapsuleWorker(BINARY, root, lifecycle_diagnostics=lifecycle) as worker:
                    parent = worker.process.pid

                    def request(args=arguments):
                        reset_stats()
                        receipt = worker.request(args, update=True)
                        self.assertEqual(receipt["returncode"], 0, receipt)
                        self.assertIn("test-old-owner-bytes=0",
                                      receipt["admission_detail"], receipt)
                        current = row()
                        witness("request", receipt=receipt, arguments=args,
                                conversion=current, parent_pid=parent)
                        self.assertNotEqual(current["pid"], parent)
                        self.assertEqual(worker.process.pid, parent)
                        if lifecycle:
                            route = current["converter_route"]
                            trace = receipt["lifecycle"]
                            self.assertEqual(route["schema"], "capsule-converter-route-v4")
                            self.assertEqual(route["role"], "update")
                            self.assertEqual(route["parent_pid"], parent)
                            self.assertEqual(route["request"], trace["request_id"])
                            self.assertEqual(trace["parent_pid"], parent)
                            self.assertEqual(trace["child_pid"], current["pid"])
                            self.assertEqual(trace["useful_converter_pid"], current["pid"])
                            self.assertEqual(trace["child_exit"], 0)
                            self.assertEqual(trace["publication"], "activated")
                            self.assertEqual(trace["selected_generation"],
                                             receipt["published_generation"])
                            self.assertTrue(trace["manifest_identity"])
                        return receipt, current["counters"]

                    def clean(expected_kept, expected_revision):
                        receipt, counters = request()
                        self.assertEqual(receipt["admission"], "unchanged", receipt)
                        self.assertIn("test-retired-pages=0",
                                      receipt["admission_detail"], receipt)
                        self.assertIn("test-retired-bytes=0",
                                      receipt["admission_detail"], receipt)
                        self.assertEqual(receipt["adopted_generation"],
                                         str(expected_revision), receipt)
                        if lifecycle:
                            trace = receipt["lifecycle"]
                            self.assertEqual(trace["delta_unit"], "typed-dirty-pages")
                            self.assertEqual(trace["delta_count"], 0)
                            self.assertEqual(trace["base_generation"], str(expected_revision))
                            self.assertEqual(trace["adopted_generation"], str(expected_revision))
                        self.assertEqual(counters.get(
                            "capsule.paged.aggregate_consumed_roots"), 2, counters)
                        self.assertEqual(counters.get(
                            "capsule.component.resident_roots"), 2, counters)
                        self.assertEqual(counters.get(
                            "capsule.component.resident_retained_page_roots", 0),
                            expected_kept, counters)
                        self.assertEqual(counters.get(
                            "capsule.component.loaded_pages", 0), 0, counters)
                        self.assertEqual(counters.get(
                            "capsule.component.acquisition_selected_roots"), 2,
                            counters)
                        self.assertEqual(counters.get(
                            "capsule.component.acquisition_catalog_roots"), 2,
                            counters)
                        for measure in ("validated_pages",
                                        "validated_payload_copy_bytes",
                                        "validated_input_mapping_bytes",
                                        "validated_page_owned_bytes"):
                            self.assertEqual(counters.get(
                                "capsule.component." + measure, 0), 0, counters)
                        self.assertEqual(counters.get(
                            "dependency.authoritative_node_constructions", 0),
                            0, counters)
                        self.assertEqual(counters.get(
                            "capsule.store.loaded_records", 0), 0, counters)
                        if sharded:
                            self.assertGreater(counters.get(
                                "capsule.fragments_attached", 0), 0, counters)
                            self.assertGreater(counters.get(
                                "emission.shards.owned_publication_checks", 0),
                                0, counters)

                    clean(0, 0)
                    edits = [("changed", "b-out"), ("added", "b-other"),
                             ("revisited", "b-out")]
                    edits += [(f"revision-{step}", "b-out")
                              for step in range(4, 101)]
                    for step, (value, product) in enumerate(edits, 1):
                        write(value, product)
                        os.utime(root / product, (1, 1))
                        receipt, counters = request()
                        if step == 1:
                            self.assertEqual(receipt["admission"], "refused", receipt)
                            self.assertIn("typed-owner-refused",
                                          receipt["admission_detail"])
                            self.assertEqual(receipt["adopted_generation"], "0",
                                             receipt)
                            self.assertIn("test-retired-pages=0",
                                          receipt["admission_detail"], receipt)
                            self.assertIn("test-retired-bytes=0",
                                          receipt["admission_detail"], receipt)
                            self.assertEqual(counters.get(
                                "capsule.aggregate.proof_captured"), 2, counters)
                            self.assertEqual((origin / "manifest").read_bytes(),
                                             manifest)
                            refused_candidate = Path(receipt["published_generation"])
                            candidate_manifest = refused_candidate / "manifest"
                            candidate_graph = refused_candidate / (
                                ".kati_capsules.chunk-paged-manifest")
                            candidate_identities = (
                                _identity(candidate_manifest.stat()),
                                _identity(candidate_graph.stat()))
                            witness("old-budget-refused", receipt=receipt)
                            receipt, counters = request()
                            self.assertEqual(counters.get(
                                "capsule.paged.aggregate_consumed_roots"), 2,
                                counters)
                            # One checked page is the exact prior owner; the
                            # changed page is reopened from the refused candidate.
                            self.assertEqual(counters.get(
                                "capsule.component.loaded_pages"), 1, counters)
                            self.assertEqual(counters.get(
                                "capsule.component.retained_open_pages"), 1, counters)
                            component = "capsule.component."
                            self.assertEqual(counters.get(
                                component + "acquisition_selected_roots"), 2,
                                counters)
                            self.assertEqual(counters.get(
                                component + "acquisition_catalog_roots"), 2,
                                counters)
                            self.assertEqual(counters.get(
                                component + "validated_pages"), 1, counters)
                            self.assertEqual(counters.get(
                                component + "checked_nodes"), 3, counters)
                            raw = counters[component + "loaded_bytes"]
                            copied = counters[component + "validated_payload_copy_bytes"]
                            mapped = counters[component + "validated_input_mapping_bytes"]
                            owned = counters[component + "validated_page_owned_bytes"]
                            physical = []
                            for page in refused_candidate.glob("*.chunk-paged-component-[0-9]*"):
                                wire = page.read_bytes()
                                schema, _, payload = decode(wire)
                                self.assertEqual(schema, b"OMKTR_GRAPH1")
                                physical.append((len(wire), len(payload)))
                            self.assertIn((raw, copied), physical)
                            self.assertGreater(raw, copied)
                            self.assertGreaterEqual(mapped, copied)
                            self.assertGreater(owned, mapped)
                            self.assertEqual(counters.get(
                                "capsule.store.loaded_records", 0), 0, counters)
                            reference_path = Path(receipt["published_generation"]) / (
                                ".kati_capsules.chunk-paged-ref")
                            wrapper = decode(reference_path.read_bytes())
                            self.assertEqual(len(wrapper), 3)
                            self.assertEqual(wrapper[0], b"OMKTR_GRAPH1")
                            reference = decode(wrapper[2])
                            self.assertEqual(len(reference), 5)
                            self.assertEqual(reference[0], b"graph-reference-v1")
                            self.assertEqual(os.fsdecode(reference[1]),
                                             refused_candidate.name)
                            self.assertEqual(os.fsdecode(reference[2]),
                                             candidate_graph.name)
                            self.assertEqual(candidate_identities, (
                                _identity(candidate_manifest.stat()),
                                _identity(candidate_graph.stat())))
                            self.assertEqual(page_identities(), original_pages)
                            witness("retry-origin", generation=str(refused_candidate),
                                    reference=reference,
                                    identities=candidate_identities)
                        self.assertEqual(receipt["admission"], "adopted",
                                         (receipt, counters))
                        self.assertEqual(receipt["delta_roots"], 1, receipt)
                        self.assertIn("test-retired-pages=1",
                                      receipt["admission_detail"], receipt)
                        details = dict(part.split("=", 1) for part in
                                       receipt["admission_detail"].split(":")
                                       if "=" in part)
                        self.assertGreater(int(details["test-retired-bytes"]), 0,
                                           receipt)
                        self.assertEqual(receipt["adopted_generation"], str(step),
                                         receipt)
                        self.assertEqual(counters.get(
                            "capsule.aggregate.proof_captured", 0),
                            0 if step == 1 else 2, counters)
                        if lifecycle:
                            trace = receipt["lifecycle"]
                            self.assertEqual(trace["delta_stage"], "staged")
                            self.assertEqual(trace["delta_unit"], "typed-dirty-pages")
                            self.assertEqual(trace["delta_count"], 1)
                            self.assertEqual(trace["base_generation"], str(step - 1))
                            self.assertEqual(trace["adopted_generation"], str(step))
                            publication = (root / trace["selected_generation"]).resolve()
                            self.assertNotEqual(publication, origin)
                            self.assertEqual((root / "build.ninja").resolve().parent,
                                             publication)
                            with (publication / ".lease").open("rb") as current_reader:
                                fcntl.flock(current_reader, fcntl.LOCK_SH)
                                self.assertEqual(trace["manifest_identity"],
                                                 manifest_identity(publication / "manifest"))
                                self.assertEqual((origin / "manifest").read_bytes(),
                                                 manifest)
                                self.assertEqual(os.fstat(reader.fileno()).st_ino,
                                                 (origin / ".lease").stat().st_ino)
                                self.assertEqual(os.fstat(current_reader.fileno()).st_ino,
                                                 (publication / ".lease").stat().st_ino)
                                query = run("sh", "./ninja.sh", "-t", "query", "b")
                                self.assertIn(f"    {product}\n".encode(), query.stdout)
                                check_ninja(product, f"{value}:beta")
                                witness("checked-publication", generation=str(publication),
                                        held_origin=str(origin), query=query.stdout,
                                        manifest_identity=trace["manifest_identity"])
                            refreshed = worker.refresh(arguments, execution_status="succeeded")
                            linked = refreshed["lifecycle"]
                            self.assertEqual(linked["related_update"], trace["request_id"])
                            self.assertIsNone(linked["child_pid"])
                            self.assertEqual(linked["publication"], "not-run")
                            self.assertIn("reconcile_seconds", linked["phases"])
                        clean(1, step)
                        if not lifecycle:
                            check_ninja(product, f"{value}:beta")
                        self.assertEqual((origin / "manifest").read_bytes(), manifest)
                        self.assertEqual(page_identities(), original_pages)
                        witness("old-lease", origin=str(origin), after_revision=step)
                    with self.assertRaises(ValueError):
                        worker.request(arguments, update=True, base_generation="0")
                    reset_stats()
                    stale = fields([
                        b"capsule-worker-update-v1", os.fsencode(root),
                        fields([os.fsencode(arg) for arg in arguments]),
                        fields([os.fsencode(k + "=" + v)
                                for k, v in os.environ.items()]),
                        worker.worker_profile, str(_umask()).encode(), b"0"])
                    worker.process.stdin.write(struct.pack(">I", len(stale)) + stale)
                    worker.process.stdin.flush()
                    refused = decode(worker._read())
                    self.assertEqual(refused[10:12],
                                     [b"100", b"refused-before-conversion"])
                    self.assertFalse(stats.exists())
                    witness("stale-base", response=refused, parent_pid=parent)
                    # A later single-root demand has a different invocation
                    # identity. It builds b ordinarily and keeps the old owner.
                    (root / "b-in").write_text("later")
                    os.utime(root / "b-out", (1, 1))
                    receipt, counters = request(args=arguments[:-2] + ["b"])
                    self.assertEqual(receipt["admission"], "not-staged", receipt)
                    self.assertEqual(receipt["adopted_generation"], "100", receipt)
                    self.assertGreater(counters.get(
                        "dependency.authoritative_node_constructions", 0), 0,
                        counters)
                    self.assertEqual(counters.get(
                        "capsule.paged.aggregate_consumed_roots", 0), 0, counters)
                    result = run(*(["sh", "./ninja.sh"] if sharded else ["ninja"]),
                                 "-j1", "b")
                    output = (root / "b-out").read_text()
                    self.assertEqual(output, "revision-100:later")
                    witness("later-root-ninja", output=output,
                            stdout=result.stdout, stderr=result.stderr)
                    (root / "b-in").write_text("beta")
                    # The same requested roots with unsupported topology still
                    # publish an ordinary graph but stage no typed owner.
                    write("wider", extra=" extra")
                    os.utime(root / "b-out", (1, 1))
                    receipt, counters = request()
                    self.assertNotEqual(receipt["admission"], "adopted", receipt)
                    self.assertIn("stage-refused", receipt["admission_detail"])
                    self.assertGreater(counters.get(
                        "dependency.authoritative_node_constructions", 0), 0,
                        counters)
                    check_ninja("b-out", "wider:beta")

            write("recovered")
            os.utime(root / "b-out", (1, 1))
            reset_stats()
            run(str(BINARY), *arguments)
            self.assertEqual(row()["counters"].get(
                "capsule.aggregate.proof_captured"), 2, row())
            current = next((root / ".omktr-generations").glob("*/current")).resolve()
            pages = sorted(current.glob("*.chunk-paged-component-[0-9]*"))
            self.assertEqual(len(pages), 2, pages)
            pages[1].write_bytes(b"truncated")
            reset_stats()
            run(str(BINARY), *arguments)
            conversion = row()
            self.assertEqual(conversion["counters"].get(
                "capsule.paged.aggregate_consumed_roots", 0), 0, conversion)
            self.assertEqual(conversion["counters"].get(
                "dependency.authoritative_node_constructions"), 6, conversion)
            witness("corrupt-page", page=pages[1].name, conversion=conversion)
            check_ninja("b-out", "recovered:beta")

    def check_graph_cache(self, file):
        magic, checksum, payload = decode(file.read_bytes())
        self.assertEqual(magic, b"OMKTR_GRAPH1")
        self.assertEqual(checksum, self.graph_checksum(payload))
        return payload

    def graph_checksum(self, payload):
        value = 14695981039346656037
        for byte in payload:
            value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
        return str(value).encode()

    def write_graph_cache(self, file, payload):
        file.write_bytes(fields([b"OMKTR_GRAPH1", self.graph_checksum(payload),
                                 payload]))

    def graph_file_identity(self, file):
        st = file.stat()
        return ":".join(map(str, (
            st.st_dev, st.st_ino, st.st_mode, st.st_size,
            *divmod(st.st_mtime_ns, 10**9), *divmod(st.st_ctime_ns, 10**9)
        ))).encode()

    def replace_graph_member(self, directory, member, payload):
        self.write_graph_cache(member, payload)
        manifest = directory / "manifest"
        entries = decode(self.check_graph_cache(manifest))
        index = entries.index(os.fsencode(member.name), 1)
        self.assertEqual(index % 2, 1)
        entries[index + 1] = self.graph_file_identity(member)
        self.write_graph_cache(manifest, fields(entries))

    def test_component_draft_pressure_refuses_then_recovers(self):
        with tempfile.TemporaryDirectory(prefix="omktr-component-pressure-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            args = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                    "--internal-capsule-refresh=delta", f"--stats-json={stats}", "all"]
            env = dict(os.environ)
            env.pop("r", None)
            def write(value):
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                    f"\t@printf '%s' '{value}' > output; cat source >> output\n")
            def convert(environment):
                stats.unlink(missing_ok=True)
                result = subprocess.run([str(BINARY), *args], cwd=root,
                                        env=environment, capture_output=True, timeout=120)
                self.assertEqual(result.returncode, 0, result.stderr)
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1)
                return json.loads(rows[0])["counters"]
            def execute(expected):
                subprocess.run(["ninja", "-j1", "all"], cwd=root, env=env,
                               check=True, capture_output=True, timeout=120)
                self.assertEqual((root / "output").read_text(), expected)
            (root / "source").write_text("seed")
            write("first:")
            convert(env)
            execute("first:seed")
            write("pressured:")
            pressured = dict(env, OMKTR_WORKER_TEST_COMPONENT_DRAFT_PRESSURE="1")
            counters = convert(pressured)
            self.assertGreater(counters.get("capsule.component.draft_pressure_refused", 0), 0,
                               counters)
            self.assertEqual(counters.get("capsule.component.staged_physical_pages", 0), 0,
                             counters)
            execute("pressured:seed")
            write("recovered:")
            counters = convert(env)
            self.assertGreater(counters.get("capsule.component.staged_physical_pages", 0), 0,
                               counters)
            execute("recovered:seed")

    def test_six_typed_roots_publish_only_one_physical_page(self):
        import hashlib

        with tempfile.TemporaryDirectory(prefix="omktr-worker-physical-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            goals = [f"goal-{letter}" for letter in "abcdef"]
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", f"--stats-json={stats}", *goals]
            env = dict(os.environ)
            env.pop("r", None)

            def write(changed="initial", product="out-f"):
                rules = [".SUFFIXES:", ".PHONY: " + " ".join(goals)]
                for letter, goal in zip("abcdef", goals):
                    output = product if letter == "f" else f"out-{letter}"
                    value = changed if letter == "f" else letter
                    rules.extend([f"{goal}: {output}", f"{output}: in-{letter}",
                                  f"\t@printf '%s:' '{value}' > {output}; "
                                  f"cat in-{letter} >> {output}"])
                (root / "Makefile").write_text("\n".join(rules) + "\n")

            def run(*args):
                return subprocess.run(args, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            def witness(phase, **fields):
                if os.getenv("OMKTR_TYPED_WITNESS") == "1":
                    print(json.dumps({"phase": phase, **fields}, sort_keys=True,
                                     default=lambda data: data.decode(errors="replace")),
                          flush=True)

            def read_stats():
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1, rows)
                return json.loads(rows[0])

            def pages(directory):
                return sorted(directory.glob("*.chunk-paged-component-[0-9]*"))

            def check_ninja(product, expected):
                result = run("ninja", "-j1", *goals)
                outputs = {f"out-{letter}": (root / f"out-{letter}").read_text()
                           for letter in "abcde"}
                outputs[product] = (root / product).read_text()
                self.assertEqual(outputs, {
                    **{f"out-{letter}": f"{letter}:seed" for letter in "abcde"},
                    product: f"{expected}:seed",
                })
                witness("six-ninja", outputs=outputs, stdout=result.stdout,
                        stderr=result.stderr)

            def wrong_origin(directory, wrong_store):
                catalog, = directory.glob("*.chunk-paged-component-origins")
                choices = decode(self.check_graph_cache(catalog))
                self.assertEqual(choices[0], b"component-origins-v1")
                recorded = directory.parent / os.fsdecode(choices[2])
                # Same-generation atom ancestry stays valid. Only the
                # physical component-origin authority moves to the near-miss.
                origin = directory.parent / ("g-other-store" if wrong_store
                                             else "g-other-ordinal")
                shutil.copytree(recorded, origin)
                manifest = origin / "manifest"
                copied = decode(self.check_graph_cache(manifest))
                for index in range(1, len(copied), 2):
                    copied[index + 1] = self.graph_file_identity(
                        origin / os.fsdecode(copied[index]))
                self.write_graph_cache(manifest, fields(copied))
                if wrong_store:
                    graph, = origin.glob("*.chunk-paged-manifest")
                    binding = decode(self.check_graph_cache(graph))
                    self.assertEqual(binding[0], b"paged-graph-manifest-v5")
                    binding[-1] += b"-other-store"
                    self.replace_graph_member(origin, graph, fields(binding))
                else:
                    component = origin / os.fsdecode(choices[3])
                    raw = self.check_graph_cache(component)
                    self.assertEqual(raw[:4], b"ASN1")
                    node_offset, = struct.unpack_from("<I", raw, 16)
                    count, = struct.unpack_from("<I", raw, 28)
                    rules = [struct.unpack_from("<I", raw,
                                                node_offset + i * 100 + 44)[0]
                             for i in range(count)]
                    changed = next(rule for rule in rules if rule)
                    edited = False
                    for atom_page in origin.glob("*.chunk-atom-*-p[0-9]*"):
                        atoms = bytearray(self.check_graph_cache(atom_page))
                        offset = 0
                        while offset < len(atoms):
                            ordinal, kind, size = struct.unpack_from(
                                "<IBI", atoms, offset)
                            offset += 9
                            if ordinal == changed:
                                self.assertNotEqual(kind, 0)  # Keep all names.
                                self.assertGreater(size, 0)
                                atoms[offset] ^= 1
                                self.replace_graph_member(origin, atom_page, bytes(atoms))
                                edited = True
                                break
                            offset += size
                        if edited:
                            break
                    self.assertTrue(edited)
                rebased = self.graph_file_identity(origin / "manifest")
                for slot in range(1, len(choices), 7):
                    if choices[slot + 1] == os.fsencode(recorded.name):
                        choices[slot + 1] = os.fsencode(origin.name)
                        choices[slot + 3] = rebased
                        choices[slot + 4] = self.graph_file_identity(
                            origin / os.fsdecode(choices[slot + 2]))
                self.replace_graph_member(directory, catalog, fields(choices))

            for letter in "abcdef":
                (root / f"in-{letter}").write_text("seed")
                (root / f"out-{letter}").write_text("")
                os.utime(root / f"out-{letter}", (1, 1))
            (root / "out-other").write_text("")
            os.utime(root / "out-other", (1, 1))
            write()
            run(str(BINARY), *arguments)
            self.assertEqual(read_stats()["counters"].get(
                "capsule.aggregate.proof_captured"), 6)
            check_ninja("out-f", "initial")
            origin = next((root / ".omktr-generations").glob("*/current")).resolve()
            initial_pages = pages(origin)
            self.assertEqual(len(initial_pages), 6, initial_pages)
            original = {p: (hashlib.sha256(p.read_bytes()).hexdigest(),
                            p.stat().st_ino, p.stat().st_ctime_ns)
                        for p in initial_pages[:5]}

            with mock.patch.dict(os.environ, env, clear=True):
                with CapsuleWorker(BINARY, root) as worker:
                    parent = worker.process.pid
                    for step, (value, product) in enumerate(
                            (("changed", "out-f"), ("replaced", "out-other"),
                             ("revisited", "out-f")), 1):
                        write(value, product)
                        os.utime(root / product, (1, 1))
                        stats.unlink()
                        receipt = worker.request(arguments, update=True)
                        row = read_stats()
                        current = row["counters"]
                        self.assertEqual(receipt["admission"], "adopted",
                                         (receipt, current))
                        self.assertEqual(receipt["adopted_generation"], str(step))
                        self.assertEqual(receipt["delta_roots"], 1)
                        self.assertEqual(worker.process.pid, parent)
                        self.assertNotEqual(row["pid"], parent)
                        self.assertEqual(current.get(
                            "capsule.component.staged_physical_pages"), 1,
                            current)
                        self.assertEqual(current.get(
                            "capsule.component.staged_referenced_pages"), 5,
                            current)
                        self.assertGreater(current.get(
                            "capsule.component.staged_referenced_page_bytes", 0),
                            current.get("capsule.component.staged_physical_page_bytes", 0),
                            current)
                        for key in (
                                "capsule.component.origin_validation_peak_mapped_bytes",
                                "capsule.component.origin_validation_peak_requested_bytes",
                                "capsule.component.origin_commit_validation_peak_mapped_bytes",
                                "capsule.component.origin_commit_validation_peak_requested_bytes"):
                            self.assertGreater(current.get(key, 0), 0, current)
                            self.assertLessEqual(current[key], 1024 * 1024, current)
                        directory = Path(receipt["published_generation"])
                        new = pages(directory)
                        self.assertEqual(len(new), 1, new)
                        self.assertEqual(len(list(directory.glob(
                            "*.chunk-paged-component-origins"))), 1)
                        self.assertEqual({p: (hashlib.sha256(p.read_bytes()).hexdigest(),
                                              p.stat().st_ino, p.stat().st_ctime_ns)
                                          for p in original}, original)
                        metadata = {p.name: p.stat().st_size
                                    for p in directory.iterdir()
                                    if ".chunk-atom-" in p.name or
                                    p.name.endswith(("-index", "-origins",
                                                     "-manifest", "-launch"))}
                        self.assertLess(metadata[
                            ".kati_capsules.chunk-paged-component-index"], 4096)
                        witness("six-update", receipt=receipt, conversion=row,
                                parent_pid=parent,
                                physical={p.name: p.stat().st_size for p in new},
                                metadata=metadata,
                                origin=str(origin), old_ctime_unchanged=True)
                        stats.unlink()
                        warm = worker.request(arguments, update=True)
                        row = read_stats()
                        current = row["counters"]
                        self.assertEqual(warm["admission"], "unchanged", warm)
                        self.assertEqual(current.get(
                            "capsule.paged.aggregate_consumed_roots"), 6, current)
                        self.assertEqual(current.get(
                            "capsule.component.resident_retained_page_roots"), 5,
                            current)
                        self.assertEqual(current.get(
                            "capsule.component.loaded_pages", 0), 0, current)
                        self.assertEqual(current.get(
                            "dependency.authoritative_node_constructions", 0),
                            0, current)
                        self.assertEqual(current.get(
                            "capsule.atom.typed_loaded_append_bytes", 0), 0, current)
                        self.assertEqual(current.get(
                            "capsule.atom.typed_cold_ancestor_layers", 0), 0, current)
                        witness("six-warm", receipt=warm, conversion=row,
                                parent_pid=parent)
                        check_ninja(product, value)

                # The current publication still needs its old physical pages
                # after the original parent and its process leases close.
                with CapsuleWorker(BINARY, root) as restarted:
                    stats.unlink()
                    receipt = restarted.request(arguments)
                    row = read_stats()
                    self.assertEqual(receipt["returncode"], 0, receipt)
                    self.assertEqual(row["counters"].get(
                        "capsule.paged.aggregate_consumed_roots"), 6, row)
                    witness("six-reopened", receipt=receipt, conversion=row)
                    initial_pages[0].write_bytes(b"truncated origin")
                    stats.unlink()
                    receipt = restarted.request(arguments, update=True)
                    row = read_stats()
                    current = row["counters"]
                    self.assertEqual(receipt["returncode"], 0, receipt)
                    self.assertEqual(current.get(
                        "capsule.paged.aggregate_consumed_roots", 0), 0, current)
                    self.assertEqual(current.get(
                        "dependency.authoritative_node_constructions"), 18, current)
                    witness("six-corrupt-origin", receipt=receipt, conversion=row)
                    check_ninja("out-f", "revisited")

                for wrong_store in (True, False):
                    value = "wrong-store" if wrong_store else "wrong-ordinal"
                    write(value)
                    os.utime(root / "out-f", (1, 1))
                    with CapsuleWorker(BINARY, root) as writer:
                        stats.unlink()
                        receipt = writer.request(arguments, update=True)
                        self.assertEqual(receipt["admission"], "adopted", receipt)
                        current = Path(receipt["published_generation"])
                    wrong_origin(current, wrong_store)
                    stats.unlink()
                    run(str(BINARY), *arguments)
                    row = read_stats()
                    counters = row["counters"]
                    refused = ("capsule.component.origin_namespace_refused"
                               if wrong_store else
                               "capsule.component.origin_ordinal_refused")
                    self.assertEqual(counters.get(refused), 1, row)
                    self.assertEqual(counters.get(
                        "dependency.authoritative_node_constructions"), 18, row)
                    self.assertEqual(counters.get(
                        "capsule.paged.aggregate_consumed_roots", 0), 0, row)
                    result = run("ninja", "-j1", *goals)
                    self.assertEqual((root / "out-f").read_text(), value + ":seed")
                    witness(value, conversion=row, stdout=result.stdout,
                            stderr=result.stderr)

    def test_typed_atom_appends_compact_across_hundred_edits(self):
        import fcntl

        with tempfile.TemporaryDirectory(prefix="omktr-typed-atom-history-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            letters = "abcdef"
            goals = [f"goal-{letter}" for letter in letters]
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", f"--stats-json={stats}", *goals]
            env = dict(os.environ)
            env.pop("r", None)

            def write(value):
                rules = [".SUFFIXES:", ".PHONY: " + " ".join(goals)]
                for letter in letters:
                    label = value if letter == "f" else letter
                    rules.extend([f"goal-{letter}: out-{letter}",
                                  f"out-{letter}: in-{letter}",
                                  f"\t@printf '%s:' '{label}' > out-{letter}; "
                                  f"cat in-{letter} >> out-{letter}"])
                (root / "Makefile").write_text("\n".join(rules) + "\n")

            def run(*args):
                return subprocess.run(args, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            def counters():
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1, rows)
                return json.loads(rows[0])

            def witness(phase, **fields):
                if os.getenv("OMKTR_TYPED_WITNESS") == "1":
                    print(json.dumps({"phase": phase, **fields}, sort_keys=True,
                                     default=lambda data: data.decode(errors="replace")),
                          flush=True)

            for letter in letters:
                (root / f"in-{letter}").write_text("seed")
                (root / f"out-{letter}").write_text("old")
                os.utime(root / f"out-{letter}", (1, 1))
            output = root / "out-f"
            write("edit-0")
            run(str(BINARY), *arguments)
            run("ninja", "-j1", *goals)
            selection, = (root / ".omktr-generations").glob("*/current")
            original = selection.resolve()
            original_manifest = (original / "manifest").read_bytes()
            original_atom, = original.glob("*.chunk-atom-*-p[0-9]*")
            original_bytes = original_atom.stat().st_size
            with (original / ".lease").open("a+b") as old_reader, mock.patch.dict(
                    os.environ, env, clear=True):
                fcntl.flock(old_reader, fcntl.LOCK_SH)
                with CapsuleWorker(BINARY, root) as worker:
                    parent = worker.process.pid
                    for step in range(1, 102):
                        write(f"edit-{step}")
                        os.utime(output, (1, 1))
                        stats.unlink()
                        result = worker.request(arguments, update=True)
                        row = counters()
                        current = row["counters"]
                        self.assertEqual(result["admission"], "adopted",
                                         (result, current))
                        self.assertEqual(result["base_generation"], str(step - 1))
                        self.assertEqual(result["adopted_generation"], str(step))
                        self.assertEqual(result["delta_roots"], 1)
                        self.assertEqual(worker.process.pid, parent)
                        self.assertNotEqual(row["pid"], parent)
                        directory = Path(result["published_generation"])
                        deltas = list(directory.glob("*.chunk-atom-*-append"))
                        packed = list(directory.glob("*.chunk-atom-*-p[0-9]*"))
                        expected_depth = step % 5
                        if expected_depth:
                            self.assertEqual(len(deltas), 1, (directory, current))
                            self.assertFalse(packed, directory)
                            payload = self.check_graph_cache(deltas[0])
                            self.assertEqual(payload[:4], b"APL1")
                            old_count, new_count = struct.unpack_from("<II", payload, 4)
                            self.assertEqual(current.get(
                                "capsule.atom.typed_appended"), new_count - old_count)
                            self.assertEqual(current.get(
                                "capsule.atom.typed_append_payload_bytes"), len(payload))
                            self.assertEqual(current.get(
                                "capsule.atom.typed_append_depth"), expected_depth)
                            self.assertLess(deltas[0].stat().st_size, original_bytes)
                            self.assertEqual(len(list(directory.glob(
                                "*.chunk-paged-atom-parent"))), 1)
                            self.assertEqual(current.get(
                                "capsule.component.staged_physical_pages"), 1)
                            self.assertEqual(current.get(
                                "capsule.component.staged_referenced_pages"), 5)
                        else:
                            self.assertEqual(deltas, [])
                            self.assertEqual(len(packed), 1, directory)
                            self.assertEqual(current.get(
                                "capsule.atom.typed_compactions"), 1)
                            self.assertLess(packed[0].stat().st_size, original_bytes * 2)
                            self.assertEqual(list(directory.glob(
                                "*.chunk-paged-atom-parent")), [])
                        actual = run("ninja", "-j1", *goals)
                        self.assertEqual(actual.stdout, b"[1/1] build out-f\n")
                        self.assertEqual(output.read_text(), f"edit-{step}:seed")
                        for letter in "abcde":
                            self.assertEqual((root / f"out-{letter}").read_text(),
                                             f"{letter}:seed")
                        witness("atom-edit", step=step, parent=parent, child=row["pid"],
                                receipt=result, depth=expected_depth,
                                append_files={p.name: p.stat().st_size for p in deltas},
                                packed_files={p.name: p.stat().st_size for p in packed},
                                output=output.read_text(), ninja=actual.stdout)
                        if step == 3:
                            stats.unlink()
                            run(str(BINARY), *arguments)
                            cold = counters()["counters"]
                            self.assertEqual(cold.get(
                                "capsule.atom.typed_cold_ancestor_layers"), 3, cold)
                            self.assertEqual(cold.get(
                                "capsule.paged.aggregate_consumed_roots"), 6, cold)
                            self.assertEqual(cold.get(
                                "dependency.authoritative_node_constructions", 0), 0, cold)
                            witness("atom-cold-reopen", counters=cold)
                        if step <= 8:
                            self.assertEqual((original / "manifest").read_bytes(),
                                             original_manifest)
                        if step == 8:
                            fcntl.flock(old_reader, fcntl.LOCK_UN)

            publication_dirs = list(selection.parent.glob("g-*"))
            self.assertLess(len(publication_dirs), 40, publication_dirs)
            parent_ref, = directory.glob("*.chunk-paged-atom-parent")
            binding = decode(self.check_graph_cache(parent_ref))
            self.assertEqual(binding[0], b"graph-reference-v1")
            binding[-1] = b"other-committed-graph"
            self.replace_graph_member(directory, parent_ref, fields(binding))
            os.utime(output, (1, 1))
            stats.unlink()
            run(str(BINARY), *arguments)
            refused = counters()["counters"]
            self.assertEqual(refused.get("capsule.atom.typed_namespace_refused"), 1,
                             refused)
            self.assertEqual(refused.get("capsule.paged.aggregate_consumed_roots", 0),
                             0, refused)
            self.assertEqual(refused.get("dependency.authoritative_node_constructions"),
                             18, refused)
            actual = run("ninja", "-j1", *goals)
            self.assertEqual(actual.stdout, b"[1/1] build out-f\n")
            self.assertEqual(output.read_text(), "edit-101:seed")
            witness("atom-bad-parent", generations=len(publication_dirs),
                    counters=refused, output=output.read_text(), ninja=actual.stdout)

    def test_six_appended_roots_with_owned_launcher_across_pressure(self):
        import fcntl

        with tempfile.TemporaryDirectory(prefix="omktr-typed-owned-pressure-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            goals = [f"goal-{letter}" for letter in "abcdef"]
            env = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
            env.pop("r", None)
            args = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                    "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                    "--internal-capsule-refresh=delta", "--internal-emission-shards=force",
                    f"--stats-json={stats}", *goals]
            pressure = 1024 * 1024

            def write(step, padded=False):
                rules = [".SUFFIXES:", ".PHONY: " + " ".join(goals)]
                for letter in "abcdef":
                    label = f"edit-{step}" if letter == "f" else letter
                    rules.extend([f"goal-{letter}: out-{letter}",
                                  f"out-{letter}: in-{letter}",
                                  f"\t@printf '%s:' '{label}' > out-{letter}; "
                                  f"cat in-{letter} >> out-{letter}"])
                    if padded and letter == "f":
                        padding = str(step) + "p" * (96 * 1024)
                        rules[-1] += f"; : '{padding}'"
                (root / "Makefile").write_text("\n".join(rules) + "\n")

            def run(*command):
                return subprocess.run(command, cwd=root, env=env, check=True,
                                      capture_output=True, timeout=120)

            def conversion():
                rows = stats.read_text().splitlines()
                self.assertEqual(len(rows), 1, rows)
                return json.loads(rows[0])

            def check_owned(directory):
                shard_manifest = directory / ".omktr-shard-manifest"
                self.assertIn(b"emission-manifest-v2", self.check_graph_cache(
                    shard_manifest))
                self.assertTrue(list(directory.glob(".omktr-emission-leaf-*")))
                self.assertTrue((directory / ".omktr-recipe-descriptors").is_file())

            def packed_bytes(directory):
                manifest, = directory.glob("*.chunk-atom-*-manifest")
                schema, _, _, index = decode(self.check_graph_cache(manifest))
                self.assertEqual(schema, b"atom-store-v1")
                self.assertEqual(index[:4], b"APG1")
                return struct.unpack_from("<Q", index, 24)[0]

            def execute(launcher, step):
                os.utime(root / "out-f", (1, 1))
                evidence = run("sh", str(launcher), "-j1", *goals)
                self.assertEqual(evidence.stdout, b"[1/1] build out-f\n")
                for letter in "abcdef":
                    expected = f"edit-{step}" if letter == "f" else letter
                    self.assertEqual((root / f"out-{letter}").read_text(),
                                     f"{expected}:seed")
                return evidence.stdout.decode()

            def witness(phase, **receipt):
                if os.getenv("OMKTR_TYPED_WITNESS") == "1":
                    print(json.dumps(dict(receipt, phase=phase), sort_keys=True,
                                     default=lambda data: data.decode(errors="replace")),
                          flush=True)

            for letter in "abcdef":
                (root / f"in-{letter}").write_text("seed")
                (root / f"out-{letter}").write_text("old")
                os.utime(root / f"out-{letter}", (1, 1))
            write(0)
            run(str(BINARY), *args)
            run("sh", "./ninja.sh", "-j1", *goals)
            selection, = (root / ".omktr-generations").glob("*/current")
            origin = selection.resolve()
            check_owned(origin)
            payload_bytes = packed_bytes(origin)
            self.assertLess(payload_bytes, pressure)
            manifest = (origin / "manifest").read_bytes()
            depth = 0
            rebased = False
            child_pids = set()
            with (origin / ".lease").open("rb") as old, mock.patch.dict(
                    os.environ, env, clear=True):
                fcntl.flock(old, fcntl.LOCK_SH)
                with CapsuleWorker(BINARY, root) as worker:
                    parent = worker.process.pid
                    for step in range(1, 13):
                        pressured = depth < 4 and payload_bytes >= pressure
                        compact = pressured or depth == 4
                        before = (depth, payload_bytes)
                        write(step, padded=step > 1 and not (pressured or rebased))
                        stats.unlink()
                        receipt = worker.request(args, update=True)
                        row = conversion()
                        current = row["counters"]
                        self.assertEqual(receipt["admission"], "adopted",
                                         (receipt, current))
                        self.assertEqual(receipt["base_generation"], str(step - 1))
                        self.assertEqual(receipt["adopted_generation"], str(step))
                        self.assertEqual(receipt["delta_roots"], 1)
                        self.assertEqual(worker.process.pid, parent)
                        self.assertNotEqual(row["pid"], parent)
                        self.assertNotIn(row["pid"], child_pids)
                        child_pids.add(row["pid"])
                        directory = Path(receipt["published_generation"])
                        self.assertEqual(directory, selection.resolve())
                        check_owned(directory)
                        self.assertEqual(current.get(
                            "emission.shards.owned_publication_checks"), 1)
                        self.assertEqual(current.get(
                            "capsule.atom.typed_pressure_rebases", 0), int(pressured))
                        appends = list(directory.glob("*.chunk-atom-*-append"))
                        references = list(directory.glob("*.chunk-paged-atom-parent"))
                        if compact:
                            self.assertFalse(appends or references)
                            self.assertEqual(current.get(
                                "capsule.atom.typed_compactions"), 1)
                            depth = 0
                            payload_bytes = packed_bytes(directory)
                            if pressured:
                                self.assertLess(payload_bytes, pressure)
                        else:
                            self.assertEqual(len(appends), 1)
                            self.assertEqual(len(references), 1)
                            wire = self.check_graph_cache(appends[0])
                            self.assertEqual(wire[:4], b"APL1")
                            first, last = struct.unpack_from("<II", wire, 4)
                            payload_bytes += len(wire) - 28 - 9 * (last - first)
                            depth += 1
                            self.assertEqual(current.get(
                                "capsule.atom.typed_append_depth"), depth)
                            self.assertEqual(current.get(
                                "capsule.component.staged_physical_pages"), 1)
                            self.assertEqual(current.get(
                                "capsule.component.staged_referenced_pages"), 5)
                        action = execute("./ninja.sh", step)
                        witness("owned-atom-edit", step=step, parent=parent,
                                child=row["pid"], prior_depth=before[0],
                                prior_atom_bytes=before[1], depth=depth,
                                atom_bytes=payload_bytes, pressure=pressured,
                                action=action, receipt=receipt, counters=current)
                        self.assertEqual((origin / "manifest").read_bytes(), manifest)
                        if rebased:
                            self.assertEqual(depth, 1, current)
                            break
                        rebased = pressured
                    self.assertTrue(rebased, "no shallow pressure compaction")

                old_action = execute(origin / "ninja.sh", 0)
                new_action = execute("./ninja.sh", step)
                self.assertEqual((origin / "manifest").read_bytes(), manifest)
                stats.unlink()
                run(str(BINARY), *args)
                cold = conversion()["counters"]
                self.assertEqual(cold.get("capsule.atom.typed_cold_ancestor_layers"), 1)
                self.assertEqual(cold.get("capsule.paged.aggregate_consumed_roots"), 6)
                self.assertEqual(cold.get(
                    "dependency.authoritative_node_constructions", 0), 0)
                witness("owned-old-and-current", old=old_action, current=new_action,
                        cold=cold, origin=str(origin), current_generation=str(directory))

    def test_journal_typed_worker_adopts_with_ordinary_fallback(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-journal-",
                                         dir="/dev/shm") as name:
            root = Path(name)
            makefile = root / "Makefile"
            source = root / "source"
            output = root / "output"
            stats = root / "stats.jsonl"
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", "--internal-capsule-validation=journal",
                         f"--stats-json={stats}", "all"]

            def recipe(value):
                makefile.write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                    f"\t@printf '%s' '{value}' > output; cat source >> output\n")

            recipe("first:")
            source.write_text("one")
            output.write_text("old")
            os.utime(output, (1, 1))
            subprocess.run([str(BINARY), "--monitor", "start"], cwd=root,
                           check=True, capture_output=True, timeout=10)
            try:
                seed = subprocess.run([str(BINARY), *arguments], cwd=root,
                                      capture_output=True, timeout=120)
                self.assertEqual(seed.returncode, 0, seed)
                with CapsuleWorker(BINARY, root) as worker:
                    parent = worker.process.pid
                    recipe("second:")
                    source.write_text("two")
                    result = worker.request(arguments, update=True)
                    self.assertEqual(result["returncode"], 0, result)
                    self.assertEqual(result["admission"], "adopted", result)
                    self.assertIn("typed-owner-adopted", result["admission_detail"])
                    self.assertTrue(result["admission_detail"].endswith(
                        (":monitor-ordinary", ":monitor-fallback")), result)
                    self.assertEqual(worker.process.pid, parent)
                    run = subprocess.run(["ninja", "-j1", "all"], cwd=root,
                                         capture_output=True, timeout=120)
                    self.assertEqual(run.returncode, 0, run)
                    self.assertEqual(output.read_text(), "second:two")
                    settled = output.stat().st_mtime_ns
                    # Wait for a real timestamp tick on the same filesystem
                    # without writing any covered path or touching the source.
                    with tempfile.TemporaryFile(dir=root.parent) as clock:
                        deadline = time.monotonic() + 2
                        while os.fstat(clock.fileno()).st_mtime_ns <= settled:
                            self.assertLess(time.monotonic(), deadline)
                            time.sleep(.001)
                            os.pwrite(clock.fileno(), b"x", 0)
                    stats.unlink()
                    with source.open("r+b") as stream, mmap.mmap(
                            stream.fileno(), 0, access=mmap.ACCESS_WRITE) as view:
                        view[:] = b"new"
                        view.flush()
                        self.assertGreater(source.stat().st_mtime_ns, settled)
                        result = worker.request(arguments)
                        self.assertEqual(result["returncode"], 0, result)
                        self.assertEqual(worker.process.pid, parent)
                        counters = json.loads(stats.read_text().splitlines()[0])["counters"]
                        self.assertGreater(counters.get("capsule.component.resident_roots", 0),
                                           0, counters)
                        self.assertGreater(counters.get("capsule.journal.typed_ordinary", 0),
                                           0, counters)
                        run = subprocess.run(["ninja", "-j1", "all"], cwd=root,
                                             capture_output=True, timeout=120)
                        self.assertEqual(run.returncode, 0, run)
                        self.assertEqual(output.read_text(), "second:new")
                        self.assertGreater(output.stat().st_mtime_ns, settled)
            finally:
                subprocess.run([str(BINARY), "--monitor", "stop"], cwd=root,
                               check=True, capture_output=True, timeout=10)

    def test_journal_typed_worker_rechecks_write_after_serialized_receipt(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-late-", dir="/dev/shm") as name, \
                running_monitor(name, "worker-late-receipt-daemon.log"):
            root = Path(name)
            env = dict(os.environ, OMKTR_WORKER_TEST_RECEIPT_BARRIER=str(root))
            stats = root / "stats.jsonl"
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", "--internal-capsule-validation=journal",
                         f"--stats-json={stats}", "all"]

            def recipe(value):
                return (".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                        f"\t@printf '%s' '{value}' > output; cat source >> output\n")

            def run(*cmd):
                result = subprocess.run(cmd, cwd=root, env=env, capture_output=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result)

            (root / "source").write_text("payload")
            makefile = root / "Makefile"
            makefile.write_text(recipe("seed:"))
            run(str(BINARY), *arguments)
            seed = json.loads(stats.read_text())["counters"]
            self.assertGreater(seed.get("capsule.paged.aggregate_capture_actions", 0), 0, seed)
            stats.unlink()
            for name in ("ready", "continue"):
                os.mkfifo(root / name)
            ready = os.open(root / "ready", os.O_RDWR | os.O_NONBLOCK)
            proceed = os.open(root / "continue", os.O_RDWR | os.O_NONBLOCK)
            try:
                with mock.patch.dict(os.environ, env, clear=True), \
                        CapsuleWorker(BINARY, root) as worker:
                    parent = worker.process.pid
                    makefile.write_text(recipe("child:"))
                    with ThreadPoolExecutor(max_workers=1) as executor:
                        pending = executor.submit(worker.request, arguments, update=True)
                        try:
                            self.assertTrue(select.select([ready], [], [], 10)[0],
                                            pending.result() if pending.done()
                                            else "no serialized worker receipt")
                            self.assertEqual(os.read(ready, 1), b"r")
                            self.assertFalse(pending.done())
                            child = json.loads(stats.read_text())
                            self.assertNotEqual(child["pid"], parent)
                            published = next((root / ".omktr-generations").glob("*/current"))
                            child_generation = published.resolve(strict=True)
                            child_manifest = (child_generation / "manifest").read_bytes()
                            run(sys.executable, "-c",
                                "import sys; from pathlib import Path; "
                                "Path('Makefile').write_text(sys.argv[1])",
                                recipe("late:"))
                        finally:
                            os.write(proceed, b"c")
                        result = pending.result(timeout=30)
                    self.assertEqual(result["returncode"], 0, result)
                    self.assertEqual(result["admission"], "adopted", result)
                    self.assertIn(result["admission_detail"],
                                  ("typed-owner-adopted:monitor-ordinary",
                                   "typed-owner-adopted:monitor-fallback"), result)
                    self.assertGreater(result["delta_bytes"], 0, result)
                    self.assertEqual(published.resolve(strict=True), child_generation)
                    self.assertEqual((child_generation / "manifest").read_bytes(), child_manifest)
                    stats.unlink()
                    following = worker.request(arguments)
                    self.assertEqual(following["returncode"], 0, following)
                    self.assertEqual(worker.process.pid, parent)
                    current = json.loads(stats.read_text())
                    self.assertNotIn(current["pid"], (parent, child["pid"]))
                    run("ninja", "-j1", "all")
                    self.assertEqual((root / "output").read_text(), "late:payload")
                    print(f"late receipt: parent={parent} child={child['pid']} "
                          f"following={current['pid']} admission={result['admission_detail']} "
                          "Ninja exit=0 output=late:payload", flush=True)
            finally:
                os.close(ready)
                os.close(proceed)

    @unittest.skipUnless(Path('/proc/self/fd').is_dir(), 'requires procfs')
    def test_typed_post_pin_competing_publication_preserves_parent(self):
        self.check_typed_post_pin_competing_publication(False)

    @unittest.skipUnless(Path('/proc/self/fd').is_dir(), 'requires procfs')
    def test_lifecycle_distinguishes_staged_refusal_from_adoption(self):
        self.check_typed_post_pin_competing_publication(True)

    @unittest.skipUnless(Path("/proc/self/fd").is_dir(), "requires procfs")
    def test_lifecycle_mixed_scope_refusal_checks_current_publication(self):
        for diagnostic, outcome in ((True, "succeeded"), (True, "failed"), (True, "implicit"),
                                    (True, "displaced"), (False, "succeeded"),
                                    (False, "displaced")):
            with self.subTest(diagnostic=diagnostic, outcome=outcome), tempfile.TemporaryDirectory(
                    prefix="omktr-worker-mixed-scope-") as name, running_monitor(
                        name, "mixed-scope-monitor.log") as monitor_env, ExitStack() as checks:
                root = Path(name)
                if outcome == "implicit":
                    barrier = Path(checks.enter_context(tempfile.TemporaryDirectory(
                        prefix="omktr-reconcile-fence-")))
                    for fifo in ("ready", "continue"):
                        os.mkfifo(barrier / fifo)
                    ready = os.open(barrier / "ready", os.O_RDWR | os.O_NONBLOCK)
                    checks.callback(os.close, ready)
                    proceed = os.open(barrier / "continue", os.O_RDWR | os.O_NONBLOCK)
                    checks.callback(os.close, proceed)
                    monitor_env["OMKTR_WORKER_TEST_RECONCILE_BARRIER"] = str(barrier)
                arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                             "--internal-capsule-recipe-identity=full", "--internal-capsule-engine=arena",
                             "--internal-capsule-snapshot=arena", "--internal-capsule-validation=journal",
                             "--internal-capsule-refresh=delta", "--internal-capsule-admission=forced",
                             "--internal-recipe-preparation=off", "--internal-incremental-emission=off",
                             "--internal-resolved-subgraphs=off", "-f", "Makefile", "all"]
                ordinary = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=off", "-f", "Makefile", "all"]
                overlay = root / "overlay.mk"
                output = root / "o0.cap"
                related = root / "o23.cap"
                goals = " ".join(f"o{i}.cap" for i in range(24))
                makefile = f"UNUSED = 0\nVALUE = base\n.PHONY: all\nall: {goals}\n"
                for i in range(24):
                    (root / f"s{i}").write_text("source\n")
                    prefix = "edit " if i == 0 else ""
                    makefile += (f'o{i}.cap: s{i}\n'
                                 f'\t@printf "{prefix}$(strip $(VALUE)) $+" > $@\n')
                (root / "Makefile").write_text(makefile + "include overlay.mk\n")
                overlay.write_text("# private evolving overlay\n")
                for path in [root / "Makefile", overlay, *root.glob("s*")]:
                    os.utime(path, ns=(1700000000000000000, 1700000000000000000))

                def run(argv, status=0):
                    result = subprocess.run(argv, cwd=root, env=monitor_env,
                                            capture_output=True, timeout=120)
                    self.assertEqual(result.returncode, status, result)
                    return result

                def stat_record(path):
                    return (path.read_bytes(), path.stat().st_mtime_ns)

                run([str(BINARY), *arguments])
                run(["ninja", "-j1", "all"])
                for _ in range(3):
                    run([str(BINARY), *arguments])
                with mock.patch.dict(os.environ, monitor_env, clear=True), W05Worker(
                        BINARY, root, monitor_root=root,
                        lifecycle_diagnostics=diagnostic) as worker:
                    self.assertEqual(worker.readiness, "legacy-resident")
                    parent = worker.process.pid
                    (root / "Makefile").write_text(
                        makefile.replace("VALUE = base", "VALUE = read") + "include overlay.mk\n")
                    prior = worker.request(arguments)
                    self.assertEqual(prior["returncode"], 0, prior)
                    self.assertEqual(prior["cache_admission"], "adopted", prior)
                    run(["ninja", "-j1", "all"])
                    previous = worker.refresh(arguments, base_generation=prior["published_generation"],
                                              execution_status="succeeded")
                    self.assertEqual(previous["cache_admission"], "reconciled-unchecked")
                    base_output = stat_record(output)
                    sibling_output = stat_record(related)
                    overlay.write_text("o0.cap: VALUE = scoped\n")
                    stats = root / "scope-stats.jsonl"
                    profile_args = [f"--stats-json={stats}"] if diagnostic else []
                    update = worker.request([*arguments, *profile_args])
                    self.assertEqual(update["returncode"], 0, update)
                    self.assertEqual(update["cache_admission"], "refused", update)
                    detail = "atom-scope-unsupported" + (":publication-verified" if diagnostic else "")
                    self.assertIn(update["admission_detail"], [
                        detail, detail + ":monitor-ordinary", detail + ":monitor-fallback",
                    ])
                    self.assertEqual(update["base_generation"], prior["adopted_generation"])
                    self.assertEqual(update["base_generation"], update["adopted_generation"])
                    self.assertEqual(update["delta_roots"], 1)
                    self.assertGreater(update["delta_bytes"], 0)
                    published = Path(update["published_generation"])
                    self.assertEqual(published, (root / "build.ninja").resolve().parent)
                    if diagnostic:
                        graph = update["lifecycle"]
                        self.assertEqual(graph["delta_stage"], "staged")
                        self.assertEqual(graph["delta_unit"], "legacy-staged-roots")
                        self.assertEqual(graph["delta_count"], 1)
                        self.assertEqual(graph["publication"], "activated")
                        self.assertEqual(graph["parent_pid"], parent)
                        self.assertEqual(graph["child_exit"], 0)
                        row, = [json.loads(line) for line in stats.read_text().splitlines()]
                        self.assertEqual(row["pid"], graph["child_pid"])
                        self.assertEqual(row["pid"], graph["useful_converter_pid"])
                        self.assertNotEqual(row["pid"], parent)
                        route = row["converter_route"]
                        self.assertEqual(
                            (route["schema"], route["role"], route["validation"]),
                            ("capsule-converter-route-v4", "update", "journal"))
                        self.assertEqual(route["parent_pid"], parent)
                        self.assertEqual(route["request"], graph["request_id"])
                        self.assertEqual(row["counters"]["converter.completed_ninja_generations"], 1)
                        self.assertGreater(route["events"]["capsule.consumer_producers"], 0)
                        checks = row["counters"]["capsule.fact_checks.legacy.rule_membership.completed"]
                        membership = route["fact_census"]["by_scope"]["typed-context"]["rule_membership"]
                        self.assertEqual(checks, 23, row)
                        self.assertEqual(membership["operations"], checks)
                        self.assertEqual(membership["unique"] + membership["repeated"], checks)
                        self.assertEqual(membership["unknown"], 0)
                        for counter in ("dependency.ordinary_resolver_entries",
                                        "recipe_preparation.constructor_entries",
                                        "capsule.consumer_entries", "capsule.consumer_producers"):
                            self.assertGreater(row["counters"].get(counter, 0), 0, (counter, row))
                        manifest = (published / "manifest").stat()
                        identity = (manifest.st_dev, manifest.st_ino, manifest.st_mode,
                                    manifest.st_size, *divmod(manifest.st_mtime_ns, 10**9),
                                    *divmod(manifest.st_ctime_ns, 10**9))
                        self.assertEqual(graph["manifest_identity"], ":".join(map(str, identity)))
                    else:
                        self.assertNotIn("lifecycle", update)
                        self.assertFalse(stats.exists())

                    manifest_sha = hashlib.sha256((published / "manifest").read_bytes()).hexdigest()
                    receipt = dict(diagnostic=diagnostic, outcome=outcome, parent=parent,
                                   previous=prior["adopted_generation"],
                                   published=str(published), manifest_sha256=manifest_sha,
                                   admission=update["cache_admission"],
                                   detail=update["admission_detail"], delta_roots=update["delta_roots"])
                    if diagnostic:
                        receipt.update(lifecycle=graph, counters=row["counters"], converter=route)
                    if outcome == "displaced":
                        overlay.write_text("o0.cap: VALUE = replaced\n")
                        run([str(BINARY), *ordinary])
                        self.assertNotEqual((root / "build.ninja").resolve().parent, published)
                        refused = worker.worker.request(
                            arguments, _reconcile=True, base_generation=update["adopted_generation"])
                        self.assertEqual(refused["returncode"], 2, refused)
                        self.assertEqual(refused["admission"], "refused-before-conversion")
                        self.assertIn("refused publication no longer current",
                                      refused["admission_detail"])
                        self.assertEqual(refused["adopted_generation"], update["adopted_generation"])
                        self.assertEqual(stat_record(output), base_output)
                        no_conversion = root / "unexpected-stats.jsonl"
                        blocked = worker.request(
                            [*arguments, *([f"--stats-json={no_conversion}"] if diagnostic else [])])
                        self.assertEqual(blocked["returncode"], 2, blocked)
                        self.assertEqual(blocked["cache_admission"], "refused-before-conversion")
                        self.assertFalse(no_conversion.exists())
                        if diagnostic:
                            self.assertIsNone(refused["lifecycle"]["child_pid"])
                            self.assertIsNone(blocked["lifecycle"]["child_pid"])
                        else:
                            self.assertNotIn("lifecycle", refused)
                            self.assertNotIn("lifecycle", blocked)
                        run(["ninja", "-j1", "all"])
                        self.assertIn(b"edit replaced ", output.read_bytes())
                        receipt.update(reconcile_exit=refused["returncode"],
                                       next_request_exit=blocked["returncode"],
                                       execution_used="independent-replacement")
                    else:
                        if outcome == "failed":
                            output.unlink()
                            output.mkdir()
                            os.utime(output, (1, 1))
                            failure = run(["ninja", "-j1", "all"], status=2)
                            self.assertIn(b"o0.cap", failure.stdout + failure.stderr)
                            output.rmdir()
                        else:
                            run(["ninja", "-j1", "all"])
                            self.assertIn(b"edit scoped ", output.read_bytes())
                            self.assertNotEqual(stat_record(output), base_output)
                            receipt["scoped_output"] = output.read_text()
                        self.assertEqual(published, (root / "build.ninja").resolve().parent)
                        self.assertEqual(hashlib.sha256(
                            (published / "manifest").read_bytes()).hexdigest(), manifest_sha)
                        if outcome != "implicit":
                            refreshed = worker.refresh(arguments, base_generation=str(published),
                                                       execution_status=outcome)
                            self.assertEqual(refreshed["returncode"], 0, refreshed)
                            self.assertEqual(refreshed["cache_admission"], "reconciled-unchecked")
                            self.assertEqual(refreshed["execution_status"], outcome)
                            self.assertTrue(refreshed["ordinary_validation_required"])
                            self.assertEqual(refreshed["adopted_generation"],
                                             update["adopted_generation"])
                        overlay.write_text("# remove scope for the next real request\n")
                        if outcome == "implicit":
                            import fcntl

                            with ThreadPoolExecutor(max_workers=1) as executor:
                                pending = executor.submit(worker.request, arguments)
                                try:
                                    self.assertTrue(select.select([ready], [], [], 4)[0],
                                                    "no implicit reconcile barrier")
                                    self.assertEqual(os.read(ready, 1), b"r")
                                    with (published.parent / ".writer").open("rb") as contender:
                                        with self.assertRaises(BlockingIOError):
                                            fcntl.flock(contender, fcntl.LOCK_EX | fcntl.LOCK_NB)
                                    self.assertEqual((root / "build.ninja").resolve().parent,
                                                     published)
                                    receipt["competing_writer_blocked"] = True
                                finally:
                                    os.write(proceed, b"c")
                                following = pending.result(timeout=120)
                        else:
                            following = worker.request(arguments)
                        self.assertEqual(following["returncode"], 0, following)
                        self.assertEqual(following["base_generation"], update["adopted_generation"])
                        if diagnostic:
                            if outcome == "implicit":
                                self.assertIn("implicit_reconcile_seconds",
                                              following["lifecycle"]["phases"])
                            else:
                                self.assertEqual(refreshed["lifecycle"]["related_update"],
                                                 graph["request_id"])
                                self.assertIsNone(refreshed["lifecycle"]["child_pid"])
                            self.assertNotEqual(following["lifecycle"]["child_pid"], graph["child_pid"])
                            self.assertEqual(following["lifecycle"]["child_exit"], 0)
                        else:
                            self.assertNotIn("lifecycle", refreshed)
                            self.assertNotIn("lifecycle", following)
                        run(["ninja", "-j1", "all"])
                        self.assertEqual(output.read_bytes(), base_output[0])
                        receipt.update(execution_used=outcome, next_request_exit=following["returncode"],
                                       reconcile_exit=(None if outcome == "implicit" else
                                                       refreshed["returncode"]))
                    self.assertEqual(worker.process.pid, parent)
                    self.assertEqual(stat_record(related), sibling_output)
                    receipt.update(output=output.read_text(),
                                   unchanged_sha256=hashlib.sha256(sibling_output[0]).hexdigest(),
                                   unchanged_mtime_ns=sibling_output[1])
                    if outcome == "implicit":
                        overlay.write_text("o0.cap: VALUE = replaced\n")
                        replacement = run([str(BINARY), *ordinary])
                        selected = (root / "build.ninja").resolve().parent
                        self.assertNotEqual(selected, Path(following["published_generation"]))
                        run(["ninja", "-j1", "all"])
                        self.assertEqual(output.read_text(), "edit replaced s0")
                        self.assertEqual(stat_record(related), sibling_output)
                        receipt.update(competing_writer_exit=replacement.returncode,
                                       competing_publication=str(selected),
                                       competing_output=output.read_text())
                    print("stock mixed publication:", json.dumps(receipt, sort_keys=True))

    def check_typed_post_pin_competing_publication(self, lifecycle):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-typed-race-") as name:
            root = Path(name)
            env = dict(os.environ, OMKTR_WORKER_TEST_PIN_BARRIER=name)
            env.pop("r", None)
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                         "--internal-capsule-refresh=delta", "all"]

            def recipe(value):
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                    f"\t@printf '%s' '{value}' > output; cat source >> output\n")

            def convert():
                result = subprocess.run([str(BINARY), *arguments], cwd=root,
                                        env=env, capture_output=True, timeout=120)
                self.assertEqual(result.returncode, 0, result)

            for fifo in ("ready", "continue"):
                os.mkfifo(root / fifo)
            ready = os.open(root / "ready", os.O_RDWR | os.O_NONBLOCK)
            proceed = os.open(root / "continue", os.O_RDWR | os.O_NONBLOCK)
            (root / "source").write_text("payload")
            (root / "output").write_text("old")
            os.utime(root / "output", (1, 1))
            recipe("seed:")
            try:
                convert()
                with mock.patch.dict(os.environ, env, clear=True), CapsuleWorker(
                        BINARY, root, lifecycle_diagnostics=lifecycle) as worker:
                    parent = worker.process.pid
                    recipe("child:")
                    with ThreadPoolExecutor(max_workers=1) as executor:
                        pending = executor.submit(worker.request, arguments, update=True)
                        try:
                            signaled = select.select([ready], [], [], 4)[0]
                            self.assertTrue(signaled, pending.result(timeout=1)
                                            if pending.done() else "no pin barrier")
                            self.assertEqual(os.read(ready, 1), b"r")
                            recipe("replacement:")
                            convert()
                        finally:
                            os.write(proceed, b"c")
                        result = pending.result(timeout=30)
                    self.assertEqual(result["returncode"], 0, result)
                    self.assertTrue(result["published_generation"], result)
                    self.assertEqual(result["admission"], "refused", result)
                    self.assertIn("current-selection-refused", result["admission_detail"])
                    self.assertEqual(result["adopted_generation"], "0", result)
                    if lifecycle:
                        trace = result["lifecycle"]
                        self.assertEqual(trace["publication"], "activated")
                        self.assertEqual(trace["delta_stage"], "staged")
                        self.assertIsNone(trace["delta_unit"])
                        self.assertIsNone(trace["delta_count"])
                        self.assertEqual(trace["base_generation"], trace["adopted_generation"])
                        self.assertNotEqual(Path(trace["selected_generation"]),
                                            (root / "build.ninja").resolve().parent)
                    self.assertEqual(worker.process.pid, parent)
                    following = worker.request(arguments)
                    self.assertEqual(following["returncode"], 0, following)
                    self.assertEqual(worker.process.pid, parent)
                    actual = subprocess.run(["ninja", "-j1", "all"], cwd=root,
                                            env=env, capture_output=True, timeout=120)
                    self.assertEqual(actual.returncode, 0, actual)
                    self.assertEqual((root / "output").read_text(), "replacement:payload")
            finally:
                os.close(ready)
                os.close(proceed)

    def test_update_shell_does_not_inherit_private_descriptors(self):
        self.check_update_shell_does_not_inherit_private_descriptors(False)

    def test_lifecycle_auxiliary_channel_is_not_inherited(self):
        self.check_update_shell_does_not_inherit_private_descriptors(True)

    def check_update_shell_does_not_inherit_private_descriptors(self, lifecycle):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-fds-") as temporary:
            directory = Path(temporary)
            (directory / "probe.py").write_text(
                "import os\n"
                "paths = []\n"
                "for name in os.listdir('/proc/self/fd'):\n"
                "    if int(name) > 2:\n"
                "        try: paths.append(os.readlink('/proc/self/fd/' + name))\n"
                "        except FileNotFoundError: pass\n"
                "open('inherited-fds', 'w').write('\\n'.join(paths))\n")
            (directory / "input").write_text("input")
            def write(value):
                (directory / "Makefile").write_text(
                    "$(shell python3 probe.py)\n"
                    "result.cap: input\n\t@printf '%s' " + value + " > $@\n")
            arguments = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "result.cap"]
            write("initial")
            for _ in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               check=True, capture_output=True, timeout=120)
            with CapsuleWorker(BINARY, directory, lifecycle_diagnostics=lifecycle) as worker:
                write("changed")
                (directory / "inherited-fds").unlink()
                result = worker.request(arguments, update=True)
                self.assertEqual(result["returncode"], 0, result)
                self.assertTrue(result["published_generation"], result)
                if lifecycle:
                    self.assertEqual(result["lifecycle"]["publication"], "activated")
                self.assertNotIn("(deleted)",
                                 (directory / "inherited-fds").read_text())

    def test_complete_ordinary_last_root_removal_and_readd(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-last-") as temporary:
            directory = Path(temporary)
            (directory / "input").write_text("input")
            def write(value=None):
                text = "all:\n"
                if value is not None:
                    text += "result.cap: input\n\t@printf '%s' " + value + " > $@\n"
                (directory / "Makefile").write_text(text)
            arguments = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "result.cap"]
            write("old")
            for attempt in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               check=True, capture_output=True, timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "result.cap"],
                                   cwd=directory, check=True,
                                   capture_output=True, timeout=120)
            with CapsuleWorker(BINARY, directory) as worker:
                parent = worker.process.pid
                write()
                removed = worker.request(arguments, update=True)
                self.assertEqual(removed["returncode"], 0, removed)
                self.assertEqual(removed["admission"], "adopted", removed)
                self.assertIn(":removed", removed["admission_detail"], removed)
                again = worker.request(arguments, update=True)
                self.assertEqual(again["returncode"], 0, again)
                self.assertTrue(again["published_generation"])
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               check=True, capture_output=True, timeout=120)
                self.assertNotIn("old", (directory / "build.ninja").read_text())
                (directory / "result.cap").unlink()
                write("new")
                readded = worker.request(arguments, update=True)
                self.assertEqual(readded["returncode"], 0, readded)
                self.assertEqual(readded["admission"], "adopted", readded)
                self.assertEqual(worker.process.pid, parent)
                subprocess.run(["ninja", "-j1", "result.cap"], cwd=directory,
                               check=True, capture_output=True, timeout=120)
                self.assertEqual((directory / "result.cap").read_text(), "new")

    def test_removed_root_and_later_readded_root(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-removed-") as temporary:
            directory = Path(temporary)
            (directory / "a.in").write_text("a")
            (directory / "b.in").write_text("b")
            def write(a_value, b_value=None):
                text = "a.cap: a.in\n\t@printf '%s' " + a_value + " > $@\n"
                if b_value is not None:
                    text += "b.cap: b.in\n\t@printf '%s' " + b_value + " > $@\n"
                (directory / "Makefile").write_text(text)
            arguments = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "a.cap", "b.cap"]
            write("old-a", "old-b")
            for attempt in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               check=True, capture_output=True, timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "a.cap", "b.cap"],
                                   cwd=directory, check=True,
                                   capture_output=True, timeout=120)
            with CapsuleWorker(BINARY, directory) as worker:
                parent = worker.process.pid
                write("new-a")  # Existing b.cap becomes a leaf, not a rule.
                removed = worker.request(arguments, update=True)
                self.assertEqual(removed["returncode"], 0, removed)
                self.assertEqual(removed["admission"], "adopted", removed)
                self.assertIn(":evicted", removed["admission_detail"])
                write("newer-a")
                second = worker.request(arguments, update=True)
                self.assertEqual(second["returncode"], 0, second)
                self.assertEqual(second["admission"], "adopted", second)
                stats = directory / "reopen-stats.jsonl"
                subprocess.run([str(BINARY), *arguments,
                                f"--stats-json={stats}"], cwd=directory,
                               check=True, capture_output=True, timeout=120)
                counters = {}
                for line in stats.read_text().splitlines():
                    counters.update(json.loads(line).get("counters", {}))
                self.assertGreater(counters.get("capsule.store.loaded_records", 0),
                                   0, counters)
                self.assertNotIn("old-b", (directory / "build.ninja").read_text())
                (directory / "b.cap").unlink()
                write("newer-a", "new-b")
                readded = worker.request(arguments, update=True)
                self.assertEqual(readded["returncode"], 0, readded)
                self.assertEqual(readded["admission"], "adopted", readded)
                self.assertEqual(worker.process.pid, parent)
                subprocess.run(["ninja", "-j1", "a.cap", "b.cap"],
                               cwd=directory, check=True,
                               capture_output=True, timeout=120)
                self.assertEqual((directory / "b.cap").read_text(), "new-b")

    def test_worker_monitor_source_root_interval(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-source-",
                                         dir="/dev/shm") as temporary:
            directory = Path(temporary)
            source = directory / "source"
            source.mkdir()
            (source / "input.mk").write_text("SOURCE_VALUE := input\n")
            makefile = ("ifneq ($(OMKTR_WORKER_MONITOR_ROOT),make-visible)\n"
                        "$(error Make environment changed)\nendif\n"
                        "include source/input.mk\n"
                        "result.cap: source/input.mk\n"
                        "\t@printf '%s' initial > $@\n")
            (directory / "Makefile").write_text(makefile)
            arguments = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "result.cap"]
            seed_env = dict(os.environ, OMKTR_WORKER_MONITOR_ROOT="make-visible")
            for attempt in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               env=seed_env, check=True, capture_output=True,
                               timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "result.cap"],
                                   cwd=directory, check=True,
                                   capture_output=True, timeout=120)
            subprocess.run([str(BINARY), "--monitor", "start"], cwd=source,
                           check=True, capture_output=True, timeout=10)
            (directory / ".openmktr").mkdir(exist_ok=True)
            (directory / ".openmktr/monitor.sock").symlink_to(
                source / ".openmktr/monitor.sock")
            try:
                with mock.patch.dict(os.environ, {
                        "OMKTR_WORKER_MONITOR_ROOT": "make-visible"}):
                    with CapsuleWorker(BINARY, directory,
                                       monitor_root=source) as worker:
                        (directory / "Makefile").write_text(
                            makefile.replace("initial", "changed"))
                        result = worker.request(arguments, update=True)
                        self.assertEqual(result["returncode"], 0, result)
                        self.assertEqual(result["admission"], "adopted", result)
                        self.assertTrue(result["admission_detail"].endswith(
                            ":monitor-ordinary"), result)
                        self.assertTrue(worker.refresh(
                            arguments, execution_status="unknown")
                                        ["ordinary_validation_required"])
            finally:
                subprocess.run([str(BINARY), "--monitor", "stop"], cwd=source,
                               check=True, capture_output=True, timeout=10)

    def test_worker_monitor_topology_fallback_uses_ordinary_validation(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-monitor-",
                                         dir="/dev/shm") as temporary:
            directory = Path(temporary)
            (directory / "input").write_text("input")
            makefile = ("result.cap: input\n"
                        "\t@printf '%s' initial > $@\n")
            (directory / "Makefile").write_text(makefile)
            arguments = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "result.cap"]
            for attempt in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               check=True, capture_output=True, timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "result.cap"],
                                   cwd=directory, check=True,
                                   capture_output=True, timeout=120)
            subprocess.run([str(BINARY), "--monitor", "start"], cwd=directory,
                           check=True, capture_output=True, timeout=10)
            try:
                with CapsuleWorker(BINARY, directory) as worker:
                    (directory / "Makefile").write_text(
                        makefile.replace("initial", "changed"))
                    result = worker.request(arguments, update=True)
                    self.assertEqual(result["returncode"], 0, result)
                    self.assertEqual(result["admission"], "adopted", result)
                    self.assertTrue(result["admission_detail"].endswith(
                        ":monitor-fallback"), result)
                    self.assertTrue(worker.refresh(
                        arguments, execution_status="unknown")
                                    ["ordinary_validation_required"])
            finally:
                subprocess.run([str(BINARY), "--monitor", "stop"], cwd=directory,
                               check=True, capture_output=True, timeout=10)

    def test_harness_adapter_keeps_receipt_and_revision_distinct(self):
        fake = mock.Mock()
        fake.request.return_value = {"published_generation": "generation-dir",
                                     "adopted_generation": "7",
                                     "admission": "adopted",
                                     "worker_seconds": 1.0}
        fake.refresh.return_value = {"admission": "reconciled-unchecked"}
        with mock.patch("capsule_worker.CapsuleWorker", return_value=fake):
            adapter = W05Worker("binary", "directory")
        result = adapter.request(["--emit-ninja=.", "--no-cache"])
        self.assertEqual(result["cache_admission"], "adopted")
        with self.assertRaises(ValueError):
            adapter.refresh(["--emit-ninja=.", "--no-cache"], base_generation="7")
        result = adapter.refresh(["--emit-ninja=.", "--no-cache"], base_generation="generation-dir",
                                 execution_status="failed")
        fake.refresh.assert_called_once_with(["--emit-ninja=.", "--no-cache"], env=None,
                                             base_generation="7",
                                             execution_status="failed")
        self.assertEqual(result["cache_admission"], "reconciled-unchecked")
        fake.request.return_value["published_generation"] = ""
        adapter.request(["--emit-ninja=.", "--no-cache"])
        with self.assertRaises(ValueError):
            adapter.refresh(["--emit-ninja=.", "--no-cache"], base_generation="")
    def test_legacy_response_shapes(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-protocol-") as temporary:
            worker = CapsuleWorker.__new__(CapsuleWorker)
            worker.directory = str(Path(temporary).resolve())
            worker.binary = str(BINARY)
            owner = os.stat(worker.directory)
            worker.workspace_identity = (owner.st_dev, owner.st_ino)
            worker.binary_identity = _identity(os.stat(worker.binary))
            worker.caller_profile = ("profile",)
            worker.loader_environment = ()
            worker.worker_profile = b"profile"
            worker.resident_generation = "0"
            worker.delta_mode = False
            worker.process = types.SimpleNamespace(stdin=io.BytesIO())
            common = [b"0", b"0", b"0", b"0", b"0", b"", b""]
            with mock.patch("capsule_worker._caller_profile", return_value=("profile",)), \
                 mock.patch("capsule_worker._fixed_environment", return_value=()), \
                 mock.patch("capsule_worker._umask", return_value=0):
                worker._read = lambda: fields([b"capsule-worker-response-v1", *common])
                self.assertEqual(worker.request(["--emit-ninja=.", "--no-cache", "all"])["returncode"], 0)
                worker._read = lambda: fields([b"capsule-worker-response-v2", *common,
                                               b"0", b"", b"0", b"not-staged",
                                               b"0", b"0", b"0", b"0", b"0"])
                response = worker.request(["--emit-ninja=.", "--no-cache", "all"], update=True)
                self.assertEqual(response["admission"], "not-staged")
                self.assertEqual(response["admission_detail"], "")

    def test_lifecycle_ordinary_useful_conversion_and_failed_execution(self):
        flags = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena"]
        with tempfile.TemporaryDirectory(prefix="omktr-worker-lifecycle-") as name:
            root = Path(name)
            stats = root / "stats.jsonl"
            arguments = [*flags, f"--stats-json={stats}", "all"]
            makefile = root / "Makefile"
            effects = root / "conversions"
            makefile.write_text("$(file >>conversions,one)\nall: output\n"
                                "output:\n\t@printf 'first' > output\n")
            with W05Worker(BINARY, root, lifecycle_diagnostics=True,
                           measure_lifecycle=True) as worker:
                self.assertEqual(worker.readiness, "ordinary-missing-seed")
                refused = worker.request([*flags, "--output-dir=other", "all"])
                self.assertEqual(refused["returncode"], 2)
                self.assertEqual(refused["cache_admission"], "refused-before-conversion")
                self.assertEqual(refused["lifecycle"]["publication"], "not-run")
                self.assertIsNone(refused["lifecycle"]["child_pid"])
                self.assertFalse(effects.exists())

                useful = worker.request(arguments)
                trace = useful["lifecycle"]
                self.assertEqual(useful["returncode"], 0, useful["stderr"])
                self.assertEqual(useful["cache_admission"], "ordinary")
                self.assertEqual(effects.read_text(), "one\n")
                raw, = stats.read_text().splitlines()
                self.assertEqual(trace["useful_converter_pid"], json.loads(raw)["pid"])
                self.assertNotEqual(trace["useful_converter_pid"], worker.process.pid)
                self.assertEqual(trace["publication"], "activated")
                self.assertEqual(trace["delta_stage"], "inapplicable")
                self.assertIsNone(trace["delta_count"])
                generation = Path(useful["published_generation"])
                self.assertEqual(generation, (root / "build.ninja").resolve().parent)
                dev, ino, mode, size, mtime, ctime = _identity((generation / "manifest").stat())
                manifest_identity = ":".join(map(str, (dev, ino, mode, size,
                                                        *divmod(mtime, 10**9),
                                                        *divmod(ctime, 10**9))))
                self.assertEqual(trace["manifest_identity"], manifest_identity)
                subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                               check=True, timeout=120, capture_output=True)
                self.assertEqual((root / "output").read_text(), "first")

                makefile.write_text("$(file >>conversions,one)\nall: output\n"
                                    "output:\n\t@exit 9\n")
                failed_execution = worker.request([*flags, "all"])
                self.assertEqual(failed_execution["returncode"], 0)
                ninja = subprocess.run(["sh", "./ninja.sh", "-j1", "all"], cwd=root,
                                       timeout=120, capture_output=True)
                self.assertNotEqual(ninja.returncode, 0)
                checked = worker.refresh([*flags, "all"],
                                         base_generation=failed_execution["published_generation"],
                                         execution_status="failed")
                linked = checked["lifecycle"]
                self.assertEqual(linked["related_update"],
                                 failed_execution["lifecycle"]["request_id"])
                self.assertEqual(checked["cache_admission"], "ordinary-reconciled")
                self.assertEqual(checked["execution_status"], "failed")
                self.assertTrue(checked["ordinary_validation_required"])
                self.assertIsNone(linked["useful_converter_pid"])
                self.assertEqual(linked["parent_pid"], worker.process.pid)
                self.assertEqual(effects.read_text(), "one\none\n")

                makefile.write_text("$(error deliberate conversion failure)\n")
                failed_conversion = worker.request([*flags, "all"])
                self.assertNotEqual(failed_conversion["returncode"], 0)
                lost = failed_conversion["lifecycle"]
                self.assertEqual(lost["publication"], "not-attempted")
                self.assertEqual(lost["child_exit"], failed_conversion["returncode"])
                self.assertIsNotNone(lost["useful_converter_pid"])
                self.assertIsNone(lost["selected_generation"])
                self.assertEqual(lost["adopted_generation"], linked["adopted_generation"])
            lifecycle = worker.lifecycle
            self.assertEqual(lifecycle["scope"], "capsule-worker-client-partial-v1")
            self.assertFalse(lifecycle["complete_cost"])
            self.assertEqual(lifecycle["requests"], 4)
            self.assertEqual(lifecycle["failed_requests"], 2)
            self.assertEqual(lifecycle["reconciliations"], 1)
            self.assertEqual(lifecycle["failed_reconciliations"], 0)
            self.assertEqual(lifecycle["partitioned_requests"] +
                             lifecycle["unpartitioned_requests"], 4)
            self.assertGreater(lifecycle["partitioned_requests"], 0)
            self.assertGreaterEqual(lifecycle["unpartitioned_requests"], 1)
            self.assertAlmostEqual(
                lifecycle["partitioned_request_seconds"],
                lifecycle["converter_wait_seconds"] +
                lifecycle["parent_followup_seconds"] +
                lifecycle["other_request_seconds"], places=6)
            self.assertLessEqual(lifecycle["partitioned_request_seconds"],
                                 lifecycle["request_seconds"])
            for field in ("startup_seconds", "request_seconds", "reconcile_seconds",
                          "shutdown_seconds"):
                self.assertIsNotNone(lifecycle[field])
                self.assertGreaterEqual(lifecycle[field], 0)
            print(json.dumps(dict(
                witness="client-disjoint-lifecycle", totals=lifecycle,
                requests=[refused["lifecycle"], trace, failed_execution["lifecycle"], lost],
                reconcile=linked, failed_ninja_exit=ninja.returncode),
                sort_keys=True), flush=True)

    def test_lifecycle_distinguishes_skipped_and_failed_publication(self):
        arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                     "--internal-capsule-engine=arena", "all"]
        with tempfile.TemporaryDirectory(prefix="omktr-publication-lifecycle-") as name:
            root = Path(name)
            (root / "Makefile").write_text("all:\n\t@:\n")
            with W05Worker(BINARY, root, lifecycle_diagnostics=True) as worker:
                skipped = worker.request([*arguments[:-1], "-c", "all"])
                self.assertEqual(skipped["returncode"], 0, skipped["stderr"])
                self.assertEqual(skipped["lifecycle"]["publication"], "not-attempted")
                self.assertIsNotNone(skipped["lifecycle"]["useful_converter_pid"])
                (root / ".omktr-generations").write_text("generation root blocked by a file")
                failed = worker.request(arguments)
                self.assertNotEqual(failed["returncode"], 0, failed)
                self.assertEqual(failed["lifecycle"]["publication"], "failed")
                self.assertIsNone(failed["lifecycle"]["selected_generation"])
                self.assertEqual(failed["adopted_generation"], "0")
                self.assertFalse((root / "build.ninja").exists())
            with W05Worker(BINARY, root) as legacy:
                old_frame = legacy.request([*arguments[:-1], "-c", "all"])
                self.assertEqual(old_frame["returncode"], 0, old_frame["stderr"])
                self.assertNotIn("lifecycle", old_frame)

    def test_one_conversion_and_conservative_admission(self):
        self.check_one_conversion_and_conservative_admission(False)

    def test_lifecycle_reports_legacy_staged_root_count(self):
        self.check_one_conversion_and_conservative_admission(True)

    def check_one_conversion_and_conservative_admission(self, lifecycle):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-delta-") as temporary:
            directory = Path(temporary)
            (directory / "input").write_text("input")
            makefile = ("$(file >>conversion-count,x)\n"
                        ".PHONY: all\nall: result.cap\nresult.cap: mid\n"
                        "\t@printf '%s' initial > $@\n"
                        "mid: input\n\t@cp $< $@\n")
            (directory / "Makefile").write_text(makefile)
            arguments = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "result.cap"]
            for attempt in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               check=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "result.cap"],
                                   cwd=directory, check=True,
                                   stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=120)
            before_start = (directory / "conversion-count").read_text()
            with W05Worker(BINARY, directory) as automatic:
                self.assertEqual(automatic.readiness, "legacy-resident")
                self.assertEqual((directory / "conversion-count").read_text(), before_start)
            with CapsuleWorker(BINARY, directory, lifecycle_diagnostics=lifecycle) as worker:
                parent = worker.process.pid
                unchanged_first = worker.request(arguments, update=True)
                self.assertEqual(unchanged_first["returncode"], 0,
                                 unchanged_first["stderr"])
                self.assertTrue(unchanged_first["published_generation"])
                self.assertEqual(unchanged_first["admission"], "not-staged",
                                 unchanged_first)
                (directory / "Makefile").write_text("$(error refresh ran Main)\n")
                first_refresh = worker.refresh(arguments, base_generation="0",
                                               execution_status="unknown")
                self.assertEqual(first_refresh["admission"], "reconciled-unchecked")
                self.assertEqual(worker.process.pid, parent)
                (directory / "Makefile").write_text(
                    makefile.replace("initial", "changed"))
                conversions_before = (directory / "conversion-count").read_text()
                update_stats = directory / "update-stats.jsonl"
                update_arguments = [*arguments[:-1],
                                    f"--stats-json={update_stats}",
                                    arguments[-1]]
                result = worker.request(update_arguments, update=True)
                conversions_after = (directory / "conversion-count").read_text()
                self.assertEqual(conversions_after,
                                 conversions_before + "x\n")
                update_counters = {}
                for line in update_stats.read_text().splitlines():
                    update_counters.update(json.loads(line)["counters"])
                self.assertEqual(result["returncode"], 0, result["stderr"])
                self.assertEqual(worker.process.pid, parent)
                self.assertEqual(result["base_generation"], "0")
                self.assertEqual(result["adopted_generation"], "1",
                                 (result, update_counters))
                self.assertEqual(result["admission"], "adopted", result)
                self.assertGreater(result["delta_bytes"], 0)
                self.assertGreater(result["delta_roots"], 0)
                if lifecycle:
                    trace = result["lifecycle"]
                    self.assertEqual(trace["publication"], "activated")
                    self.assertEqual(trace["delta_stage"], "staged")
                    self.assertEqual(trace["delta_unit"], "legacy-staged-roots")
                    self.assertEqual(trace["delta_count"], result["delta_roots"])
                self.assertGreater(result["delta_values"], 0)
                self.assertTrue(result["published_generation"])
                self.assertIn("changed", (directory / "build.ninja").read_text())
                unchanged = worker.request(arguments, update=True)
                self.assertEqual(unchanged["returncode"], 0, unchanged["stderr"])
                self.assertTrue(unchanged["published_generation"])
                self.assertEqual(unchanged["admission"], "not-staged", unchanged)
                self.assertEqual(unchanged["adopted_generation"], "1")
                syntax = worker.request([*arguments[:-1], "-c", arguments[-1]],
                                        update=True)
                self.assertEqual(syntax["returncode"], 0, syntax["stderr"])
                self.assertEqual(syntax["published_generation"], "")
                self.assertEqual(syntax["adopted_generation"], "1")
                self.assertEqual(syntax["admission"], "not-staged")
                stats = directory / "next-stats.jsonl"
                followup = worker.request([*arguments[:-1],
                                           f"--stats-json={stats}",
                                           arguments[-1]])
                self.assertEqual(followup["returncode"], 0, followup["stderr"])
                counters = {}
                for line in stats.read_text().splitlines():
                    counters.update(json.loads(line)["counters"])
                self.assertGreater(counters.get("capsule.accepted_packets", 0),
                                   0, counters)
                self.assertEqual(worker.process.pid, parent)
                subprocess.run(["ninja", "-j1", "result.cap"], cwd=directory,
                               check=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, timeout=120)
                self.assertEqual((directory / "result.cap").read_text(), "changed")
                (directory / "Makefile").write_text("$(error refresh ran Main)\n")
                for status in ("failed", "interrupted", "unknown", "succeeded"):
                    refreshed = worker.refresh(arguments, base_generation="1",
                                               execution_status=status)
                    self.assertEqual(refreshed["admission"], "reconciled-unchecked")
                    self.assertTrue(refreshed["ordinary_validation_required"])
                    self.assertEqual(refreshed["execution_status"], status)
                    self.assertEqual(worker.process.pid, parent)
                (directory / "Makefile").write_text(
                    makefile.replace("initial", "changed"))
                for _ in range(2):  # The second request deliberately skips refresh.
                    (directory / "result.cap").unlink()
                    checked = worker.request(arguments)
                    self.assertEqual(checked["returncode"], 0, checked["stderr"])
                    subprocess.run(["ninja", "-j1", "result.cap"], cwd=directory,
                                   check=True, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=120)
                    self.assertEqual((directory / "result.cap").read_text(),
                                     "changed")
                stale = fields([b"capsule-worker-update-v1", os.fsencode(directory),
                                fields([os.fsencode(arg) for arg in arguments]),
                                fields([os.fsencode(k + "=" + v)
                                        for k, v in os.environ.items()]),
                                worker.worker_profile, str(_umask()).encode(), b"0"])
                worker.process.stdin.write(struct.pack(">I", len(stale)) + stale)
                worker.process.stdin.flush()
                rejected = decode(worker._read())
                self.assertEqual(rejected[11], b"refused-before-conversion")
                self.assertEqual(rejected[10], b"1")
                stale_refresh = fields([
                    b"capsule-worker-reconcile-v1", os.fsencode(directory),
                    fields([os.fsencode(arg) for arg in arguments]),
                    fields([os.fsencode(k + "=" + v)
                            for k, v in os.environ.items()]),
                    worker.worker_profile, str(_umask()).encode(), b"0", b"succeeded"])
                worker.process.stdin.write(struct.pack(">I", len(stale_refresh)) +
                                           stale_refresh)
                worker.process.stdin.flush()
                rejected_refresh = decode(worker._read())
                self.assertEqual(rejected_refresh[11], b"refused-before-conversion")
                self.assertEqual(rejected_refresh[10], b"1")
                with self.assertRaises(ValueError):
                    worker.request(arguments, update=True, base_generation="0")
                self.assertEqual(worker.process.pid, parent)

    def test_failed_conversion_and_ninja_require_current_validation(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-failed-") as temporary:
            directory = Path(temporary)
            (directory / "input").write_text("input")
            makefile = directory / "Makefile"
            text = ("result.cap: input\n"
                    "\t@printf '%s' initial > $@\n")
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "result.cap"]
            ninja = ["ninja", "-j1", "result.cap"]
            makefile.write_text(text)
            for attempt in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory, check=True,
                               capture_output=True, timeout=120)
                if attempt == 0:
                    subprocess.run(ninja, cwd=directory, check=True,
                                   capture_output=True, timeout=120)
            graph = directory / "build.ninja"
            original = graph.read_bytes()
            with CapsuleWorker(BINARY, directory) as worker:
                parent = worker.process.pid
                makefile.write_text("$(error intentional conversion failure)\n")
                failed = worker.request(arguments, update=True)
                self.assertNotEqual(failed["returncode"], 0, failed)
                self.assertIn(b"intentional conversion failure", failed["stderr"])
                self.assertEqual(failed["published_generation"], "", failed)
                self.assertEqual(failed["adopted_generation"], "0", failed)
                self.assertEqual(graph.read_bytes(), original)

                makefile.write_text(text.replace(
                    "@printf '%s' initial", "@test -f allow && printf '%s' changed"))
                updated = worker.request(arguments, update=True)
                self.assertEqual(updated["returncode"], 0, updated)
                self.assertEqual(updated["admission"], "adopted", updated)
                self.assertEqual(updated["adopted_generation"], "1", updated)
                build = subprocess.run(ninja, cwd=directory, capture_output=True,
                                       timeout=120)
                self.assertNotEqual(build.returncode, 0, build)
                self.assertIn(b"test -f allow", build.stdout + build.stderr)
                self.assertEqual((directory / "result.cap").read_text(), "initial")
                reconciled = worker.refresh(arguments, execution_status="failed")
                self.assertEqual(reconciled["adopted_generation"], "1", reconciled)
                self.assertTrue(reconciled["ordinary_validation_required"], reconciled)

                (directory / "allow").touch()
                (directory / "result.cap").unlink()
                final = worker.request(arguments)
                self.assertEqual(final["returncode"], 0, final)
                self.assertEqual(worker.process.pid, parent)
                subprocess.run(ninja, cwd=directory, check=True,
                               capture_output=True, timeout=120)
                self.assertEqual((directory / "result.cap").read_text(), "changed")

    def test_changed_overlay_does_not_reuse_other_root_fact(self):
        with tempfile.TemporaryDirectory(prefix="omktr-worker-mixed-") as temporary:
            directory = Path(temporary)
            (directory / "a.in").write_text("a")
            (directory / "b.in").write_text("old")
            text = ("a.cap: a.mid\n\t@cp $< $@\n"
                    "b.cap: b.mid\n\t@cp $< $@\n"
                    "%.mid: %.in\n\t@cp $< $@\n"
                    "%.mid: %.alt\n\t@cp $< $@\n" +
                    "unused:\n\t@printf '%s' '" + "x" * 600 + "' >/dev/null\n")
            (directory / "Makefile").write_text(text)
            common = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                      "--internal-capsule-engine=arena"]
            for attempt in range(3):
                subprocess.run([str(BINARY), *common, "a.cap", "b.cap"],
                               cwd=directory, check=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "a.cap", "b.cap"],
                                   cwd=directory, check=True,
                                   stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=120)
            with CapsuleWorker(BINARY, directory) as worker:
                (directory / "Makefile").write_text(
                    text.replace("@cp $< $@", "@cat $< > $@", 1))
                stats = directory / "mixed-update-stats.jsonl"
                updated = worker.request([*common, f"--stats-json={stats}",
                                          "a.cap", "b.cap"], update=True)
                counters = {}
                for line in stats.read_text().splitlines():
                    counters.update(json.loads(line)["counters"])
                self.assertEqual(updated["admission"], "adopted",
                                 (updated, counters))
                (directory / "b.in").unlink()
                (directory / "b.alt").write_text("new")
                followup = worker.request([*common, "a.cap", "b.cap"])
                self.assertEqual(followup["returncode"], 0, followup["stderr"])
                subprocess.run(["ninja", "-j1", "b.cap"], cwd=directory,
                               check=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, timeout=120)
                self.assertEqual((directory / "b.cap").read_text(), "new")

    def test_hundred_updates_compact_and_run_one_conversion_each(self):
        import fcntl
        with tempfile.TemporaryDirectory(prefix="omktr-worker-twenty-") as temporary:
            directory = Path(temporary)
            (directory / "input").write_text("input")
            def write(value):
                (directory / "Makefile").write_text(
                    "$(file >>conversion-count,x)\n"
                    "result.cap: mid\n\t@printf '%s' '" + str(value) + "' > $@\n"
                    "mid: input\n\t@cp $< $@\n")
            arguments = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "result.cap"]
            write(0)
            for attempt in range(3):
                subprocess.run([str(BINARY), *arguments], cwd=directory,
                               check=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, timeout=120)
                if attempt == 0:
                    subprocess.run(["ninja", "-j1", "result.cap"],
                                   cwd=directory, check=True,
                                   stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=120)
            with ExitStack() as held:
                seed_directory = (directory / "build.ninja").resolve().parent
                seed_manifest = (seed_directory / "manifest").read_bytes()
                seed_lease = held.enter_context((seed_directory / ".lease").open("a+b"))
                fcntl.flock(seed_lease, fcntl.LOCK_SH)
                worker = held.enter_context(CapsuleWorker(BINARY, directory))
                parent = worker.process.pid
                before = (directory / "conversion-count").read_text()
                delta_bytes = 0
                compactions = 0
                compaction_receipts = []
                first_directory = None
                for revision in range(1, 101):
                    write(revision)
                    result = worker.request(arguments, update=True)
                    self.assertEqual(result["returncode"], 0, result)
                    self.assertEqual(result["admission"], "adopted",
                                     (revision, result))
                    self.assertEqual(result["adopted_generation"], str(revision))
                    self.assertEqual(worker.process.pid, parent)
                    if "known-owners-refused" in result["admission_detail"]:
                        print(json.dumps({"worker_compaction_refusal": {
                            "revision": revision, "detail": result["admission_detail"]}}),
                              flush=True)
                    delta_bytes += result["delta_bytes"]
                    compactions += int("atom-compacted" in result["admission_detail"])
                    if "atom-compacted" in result["admission_detail"]:
                        compaction_receipts.append({
                            "revision": revision, "detail": result["admission_detail"],
                            "delta_bytes": result["delta_bytes"]})
                    if revision == 1:
                        first_directory = Path(result["published_generation"])
                        first_manifest = (first_directory / "manifest").read_bytes()
                        first_lease = held.enter_context((first_directory / ".lease").open("a+b"))
                        fcntl.flock(first_lease, fcntl.LOCK_SH)
                self.assertGreater(delta_bytes, 0)
                self.assertGreater(compactions, 0)
                self.assertEqual((seed_directory / "manifest").read_bytes(), seed_manifest)
                self.assertEqual((first_directory / "manifest").read_bytes(), first_manifest)
                self.assertNotEqual((directory / "build.ninja").resolve().parent, first_directory)
                self.assertEqual((directory / "conversion-count").read_text(),
                                 before + "x\n" * 100)
                followup = worker.request(arguments)
                self.assertEqual(followup["returncode"], 0, followup["stderr"])
                subprocess.run(["ninja", "-j1", "result.cap"], cwd=directory,
                               check=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, timeout=120)
                self.assertEqual((directory / "result.cap").read_text(), "100")
                print(json.dumps({"worker_compaction": {
                    "updates": 100, "conversions": 100, "restarts": 0,
                    "parent": parent, "delta_bytes": delta_bytes,
                    "compactions": compaction_receipts,
                    "held_generations": 2}}, sort_keys=True))


if __name__ == "__main__":
    unittest.main()

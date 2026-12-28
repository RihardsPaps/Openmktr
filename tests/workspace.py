#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Version-independent source synchronization, Ninja reuse and compression."""

import hashlib
import importlib.util
import fcntl
import io
import json
import os
from pathlib import Path
import shutil
import shlex
import signal
import subprocess
import tarfile
import tempfile
import time
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
TOOL = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()
HELPER = ROOT / "tools/omktr_workspace.py"


class Workspace(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="omktr workspace ")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.cache = self.root / "cache"
        self.source = self.root / "package-1.0"
        self.source.mkdir()
        (self.source / "Makefile").write_text(
            "all: app\napp: a.o b.o\n\t@cat a.o b.o > $@\n"
            "a.o: a.c common.h\n\t@cat a.c common.h > $@; printf a >> runs\n"
            "b.o: b.c\n\t@cat b.c > $@; printf b >> runs\n")
        for name, value in (("a.c", "one\n"), ("b.c", "stable\n"), ("common.h", "header\n")):
            (self.source / name).write_text(value)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("KATI_") and
                    k not in ("MAKEFLAGS", "MAKEOVERRIDES", "OMKTR_WORKSPACE_ROOT")}
        self.env.update(CC="clang", CXX="clang++")

    def command(self, action, *args, env=None, success=True):
        command = [str(TOOL), "--workspace", action, "--root", str(self.cache),
                   "--name", "category/package", *map(str, args)]
        result = subprocess.run(command, env=env or self.env, text=True,
                                capture_output=True, timeout=30)
        if success:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def build(self, source=None, *args, env=None):
        options = ["--source", source] if source else []
        return self.command("run", *options, *args, "--", str(TOOL), "--ninja", "-j4", env=env)

    def directory(self):
        return Path(self.command("path").stdout.strip())

    def profile(self):
        return self.directory().parent.parent

    def auxiliary(self, action, *args, success=True, env=None):
        result = subprocess.run([os.sys.executable, HELPER, action, *map(str, args)],
                                env=dict(env or self.env, OMKTR_WORKSPACE_TOOL=str(TOOL)),
                                text=True, capture_output=True, timeout=30)
        if not success:
            self.assertNotEqual(result.returncode, 0)
            return result
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_diagnose_checks_paths_without_invoking_the_compiler(self):
        shadow = self.root / "bin"
        shadow.mkdir()
        for name in ("clang", "omktr"):
            command = shadow / name
            command.write_text("#!/bin/sh\nexit 5\n")
            command.chmod(0o755)
        env = dict(self.env, PATH=str(shadow), CC="clang", CXX="custom-tool", MAKEFLAGS="-j3")
        data = self.auxiliary("diagnose", env=env)
        self.assertTrue(data["shadowed"])
        self.assertEqual(data["binary"], str(TOOL))
        self.assertEqual(data["version"]["name"], "omktr")
        self.assertEqual(data["jobs"]["requested"], 3)
        self.assertIsNone(data["ninja"])
        self.assertFalse(data["ninja_required"])
        self.assertTrue(data["compilers"]["CC"]["recognized"])
        self.assertFalse(data["compilers"]["CXX"]["recognized"])
        for mode in ("managed", "standalone"):
            result = self.auxiliary("diagnose", "--mode", mode, env=env, success=False)
            self.assertTrue(json.loads(result.stdout)["ninja_required"])
            self.assertIn("ninja --version", result.stderr)
        self.assertFalse(self.cache.exists())

    def test_graph_shape_counts_order_only_edges_and_deep_chains(self):
        m = self.source / "Makefile"
        m.write_text("all: left right | stamp\nleft right: common\nstamp common:\n")
        stats = self.auxiliary("graph", "--source", self.source, "--", "all")
        self.assertEqual((stats["nodes"], stats["edges"], stats["depth"], stats["width"]), (5, 5, 3, 2))
        self.assertGreater(stats["serialized_json_bytes"], 0)
        self.assertFalse((self.source / ".openmktr").exists())
        m.write_text("".join(f"n{i}: n{i+1}\n" for i in range(1500)) + "n1500:\n")
        stats = self.auxiliary("graph", "--source", self.source)
        self.assertEqual((stats["depth"], stats["width"]), (1501, 1))
        names = " ".join(f"leaf{i}" for i in range(1500))
        m.write_text(f"all: {names}\n{names}:\n")
        stats = self.auxiliary("graph", "--source", self.source)
        self.assertEqual((stats["depth"], stats["width"], stats["edges"]), (2, 1500, 1500))
        self.auxiliary("graph", "--source", self.source, "--", "-t", success=False)

    def test_measure_distinguishes_compiles_links_sync_and_profile_switches(self):
        (self.source / "Makefile").write_text(
            "all: app\napp: app.o\n\t@clang $< -o $@\napp.o: a.c\n\t@clang -c $< -o $@\n")
        (self.source / "a.c").write_text("int main(void) { return 0; }\n")
        def measured(count, changed, flags="-O0"):
            self.build(self.source, "--measure", env=dict(self.env, CFLAGS=flags))
            result = json.loads(self.command("status").stdout)
            stats = result["last_build"]
            self.assertEqual(stats["work"], {"compile": count, "link": count, "other": 0})
            self.assertEqual(stats["switched"], changed)
            self.assertGreater(stats["elapsed_ns"], 0)
            self.assertGreater(stats["synchronization_ns"], 0)
            self.assertGreaterEqual(stats["estimated_ready_wait_ms"], 0)
            self.assertTrue(stats["succeeded"])
        measured(1, True)
        measured(0, False)
        (self.source / "a.c").write_text("int main(void) { return 1; }\n")
        measured(1, False)
        measured(1, True, "-O2")
        measured(0, True)
        self.command("run", "--measure", "--", "/bin/true", env=dict(self.env, CFLAGS="-O0"), success=False)
        self.assertFalse(json.loads(self.command("status").stdout)["last_build"]["succeeded"])

    def test_memory_policy_limits_plain_builds_and_preserves_explicit_parallelism(self):
        args = ("--memory-per-job=1048576", "--memory-budget=1048576")
        self.command("run", "--source", self.source, *args)
        report = json.loads(self.command("status").stdout)["last_build"]
        self.assertEqual(report["job_policy"]["jobs"], 1)
        self.assertTrue(report["job_policy"]["applied"])
        self.assertIn("peak_child_rss_kib", report)
        self.build(self.source, *args)
        self.assertFalse(json.loads(self.command("status").stdout)["last_build"]["job_policy"]["applied"])
        self.command("run", "--memory-budget=0", success=False)
        self.command("run", "--memory-per-job=-1", success=False)
        helper = importlib.util.spec_from_file_location("workspace_test", HELPER)
        mod = importlib.util.module_from_spec(helper)
        helper.loader.exec_module(mod)
        for flags in ("--jobserver-auth=fifo:/parent", "--jobs 2", "sj4", "-j"):
            with mock.patch.dict(os.environ, OMKTR_WORKSPACE_TOOL=str(TOOL), MAKEFLAGS=flags):
                command = [str(TOOL), "--ninja"]
                actual, detail = mod.limit_jobs(command, 1, 2)
                self.assertEqual(actual, command)
                if "jobserver" in flags:
                    self.assertEqual(detail["reason"], "inherited jobserver")

    def test_inherited_single_token_survives_nested_failure_and_recovery(self):
        fifo = self.root / "token"
        os.mkfifo(fifo)
        fd = os.open(fifo, os.O_NONBLOCK | os.O_RDWR)
        self.addCleanup(os.close, fd)
        env = dict(self.env, KATI_JOBSERVER_FIFO=str(fifo), KATI_JOBSERVER_RESERVED="0", KATI_JOBS="2")
        (self.source / "Makefile").write_text("all:\n\t@$(MAKE) -f Child child\n")
        args = ("run", "--source", self.source, "--memory-per-job=100", "--memory-budget=200")
        for success in (False, True):
            (self.source / "Child").write_text("child:\n\t@" + ("echo ok > done" if success else "false") + "\n")
            os.write(fd, b"x")
            result = self.command(*args, env=env, success=success)
            self.assertEqual(result.returncode == 0, success)
            self.assertEqual(os.read(fd, 8), b"x")
            stats = json.loads(self.command("status").stdout)["last_build"]
            self.assertEqual(stats["job_policy"]["reason"], "inherited jobserver")
            self.assertEqual(stats["succeeded"], success)
        self.assertEqual((self.directory() / "done").read_text(), "ok\n")

    def test_budget_plan_explains_protection_and_refuses_a_stale_review(self):
        self.build(self.source)
        first = self.profile()
        self.build(self.source, "--context", "two")
        args = ("prune", "--max-bytes=0", "--idle-seconds=0")
        initial = json.loads(self.command(*args).stdout)
        self.assertEqual(initial["protected"]["expanded"]["count"], 2)
        self.assertEqual(initial["protected"]["current"]["count"], 1)
        self.assertEqual(initial["minimum_bytes"], initial["bytes_before"])
        offer, = [row for row in initial["profiles"] if row["packable"]]
        self.assertEqual(offer["profile"], first.name)
        self.command("pack", "--profile", first.name)
        review = json.loads(self.command(*args).stdout)
        self.assertEqual(review["minimum_bytes"], review["bytes_after"])
        self.assertGreater(review["selected_allocated_bytes"], 0)
        archive = first / "content.tar.xz"
        os.utime(archive, (1, 1))
        self.assertNotEqual(self.command(*args, "--apply", "--review-id", review["review_id"],
                                         success=False).returncode, 0)
        review = json.loads(self.command(*args).stdout)
        with (first.parent / ".lock").open() as stream:
            fcntl.flock(stream, fcntl.LOCK_EX)
            locked = json.loads(self.command(*args).stdout)
            self.assertIsNone(locked["minimum_bytes"])
            self.assertIsNone(locked["protected"]["locked_packages"]["bytes"])
            self.command(*args, "--apply", "--review-id", review["review_id"], success=False)
        self.build(self.source, "--context", "three")
        self.command(*args, "--apply", "--review-id", review["review_id"], success=False)
        self.assertTrue(first.exists())
        reviewed = json.loads(self.command(*args).stdout)
        self.command(*args, "--apply", "--review-id", reviewed["review_id"])
        self.assertFalse(first.exists())

    def test_collect_recipe_packs_preserves_readers_and_rejects_changed_inventory(self):
        (self.source / "Makefile").write_text("include cfg\nall: app\napp: cfg\n\t@echo $(V) > $@\n")
        def build(n):
            (self.source / "cfg").write_text(f"V={n}\n")
            subprocess.run([TOOL, "--ninja", "all"], cwd=self.source, check=True, capture_output=True, timeout=20)
        def storage(*extra, success=True):
            return self.auxiliary("tree-storage", "--source", self.source, *extra, success=success)
        build(0)
        graph = self.source / ".openmktr/ninja"
        shutil.copy(graph / "ninja.sh", self.source / "saved.sh")
        with next(graph.glob(".omktr-generations/*/g-*/.lease")).open("rb") as stream:
            fcntl.flock(stream, fcntl.LOCK_SH)
            for i in range(1, 5):
                build(i)
            old = storage()["collection"]
            build(5)
            storage("--collect-review", old["review_id"], success=False)
            plan = storage()["collection"]
            self.assertGreater(len(plan["candidate_packs"]), 0)
            self.assertEqual(plan["live_descriptors"], 3)
            with (self.source / ".openmktr/build.lock").open("r+b") as lock:
                fcntl.lockf(lock, fcntl.LOCK_EX)
                self.assertIn("collection_unavailable", storage())
                storage("--collect-review", plan["review_id"], success=False)
            # Simulate interruption after descriptor removal, before pack deletion.
            (graph / ".kati_recipes" / plan["candidate_descriptors"][0]).unlink()
            fresh = storage()["collection"]
            self.assertTrue(storage("--collect-review", fresh["review_id"])["collected"])
            self.assertFalse(storage()["collection"]["candidate_packs"])
            # Opt-in long run keeps a live older launcher across a thousand
            # edits. Count regular files as well as filesystem allocation.
            steps = 1000 if os.environ.get("OMKTR_TEST_RECIPE_RETENTION") else 5
            plateau = None
            for i in range(6, steps + 1):
                build(i)
                self.assertEqual((self.source / "app").read_text(), f"{i}\n")
                if i % 100 == 0:
                    review = storage()["collection"]
                    storage("--collect-review", review["review_id"])
                    result = storage()
                    self.assertEqual(result["collection"]["descriptors"], 3)
                    self.assertFalse(result["collection"]["candidate_packs"])
                    size = result["recipes"][0]["allocated_bytes"]
                    plateau = plateau or size
                    self.assertLessEqual(size, plateau + 4096)
            (self.source / "app").unlink()
            subprocess.run(["sh", "saved.sh"], cwd=self.source, check=True, capture_output=True, timeout=20)
            self.assertEqual((self.source / "app").read_text(), "0\n")
        build(steps + 1)
        self.assertEqual((self.source / "app").read_text(), f"{steps+1}\n")
        review = storage()["collection"]["review_id"]
        (graph / "build.ninja").write_text("# truncated\n")
        self.assertIn("collection_unavailable", storage())
        storage("--collect-review", review, success=False)

    def test_recipe_collection_accepts_only_regular_lookup_proofs(self):
        with (self.source / "Makefile").open("a") as makefile:
            makefile.write("VPATH = inputs\n")
        subprocess.run([TOOL, "--ninja", "all"], cwd=self.source, check=True,
                       capture_output=True, timeout=20)
        graph = self.source / ".openmktr/ninja"
        proof = (graph / "build.ninja").resolve().with_name(".kati_stamp.vpath")
        self.assertTrue(proof.is_file())
        self.assertIn("collection", self.auxiliary("tree-storage", "--source", self.source))
        saved = self.root / "saved"
        proof.rename(saved)
        proof.symlink_to(saved)
        self.assertIn("collection_unavailable",
                      self.auxiliary("tree-storage", "--source", self.source))

    def test_nonregular_workspace_metadata_is_rejected_without_waiting(self):
        self.build(self.source)
        base = self.profile().parent
        for name in (".lock", "index.json"):
            metadata = base / name
            metadata.rename(base / "saved")
            metadata.symlink_to(base / "saved")
            self.assertNotEqual(self.command("storage", success=False).returncode, 0)
            metadata.unlink()
            os.mkfifo(metadata)
            self.assertNotEqual(self.command("storage", success=False).returncode, 0)
            metadata.unlink()
            (base / "saved").rename(metadata)


    def test_sync_reports_retention_and_why_configuration_switched(self):
        self.build(self.source)
        first = json.loads(self.command("status").stdout)["last_sync"]
        self.assertEqual(first["copied_files"], 4)
        self.assertEqual(first["retained_files"], 0)
        (self.source / "a.c").write_text("changed")
        self.build(self.source)
        again = json.loads(self.command("status").stdout)["last_sync"]
        self.assertEqual(again["retained_files"], 3)
        self.assertEqual(again["copied_files"], 1)
        self.assertEqual(again["copied_bytes"], len("changed"))
        self.build(self.source, env=dict(self.env, CFLAGS="-DPRIVATE_VALUE"))
        result = self.command("storage").stdout
        self.assertNotIn("PRIVATE_VALUE", result)
        current, = [p for p in json.loads(result)["profiles"] if p["current"]]
        self.assertIn("CFLAGS", current["selection"]["changed"])

    def test_storage_budget_is_a_preview_and_protects_current_and_busy_profiles(self):
        self.assertEqual(json.loads(self.command("storage").stdout)["bytes"], 0)
        self.assertFalse(self.cache.exists())
        self.build(self.source)
        old = self.profile()
        self.command("pack")
        self.build(self.source, "--context", "other")
        current = self.profile()
        self.command("pack")
        storage = json.loads(self.command("storage", "--idle-seconds=0").stdout)
        archived, = [p for p in storage["profiles"] if p["eligible"]]
        self.assertEqual(archived["profile"], old.name)
        self.assertGreater(archived["archive_bytes"], 0)
        args = ("prune", "--idle-seconds=0", "--max-bytes=0")
        preview = json.loads(self.command(*args).stdout)
        self.assertEqual([p["profile"] for p in preview["selected"]], [old.name])
        self.assertTrue(old.exists())
        with (old.parent / ".lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            busy = json.loads(self.command(*args, "--apply").stdout)
            self.assertTrue(busy["busy_packages"])
            self.assertTrue(old.exists())
        applied = json.loads(self.command(*args, "--apply").stdout)
        self.assertEqual(applied["selected"], preview["selected"])
        self.assertFalse(applied["within_limit"])
        self.assertFalse(old.exists())
        self.assertTrue(current.exists())
        self.assertEqual(len(json.loads(self.command("list").stdout)), 1)
        self.command("unpack")
        self.assertTrue((self.directory() / "app").is_file())

    def test_prune_rejects_unsafe_options_and_extra_data(self):
        self.assertNotEqual(self.command("prune", "--apply", success=False).returncode, 0)
        self.assertNotEqual(self.command("storage", "--apply", success=False).returncode, 0)
        self.assertNotEqual(self.command("prune", "--max-bytes=-1", success=False).returncode, 0)
        self.build(self.source)
        old = self.profile()
        self.command("pack")
        (old / "unexpected").touch()
        self.build(self.source, "--context", "second")
        self.command("prune", "--apply", "--idle-seconds=0", "--max-bytes=0")
        self.assertTrue((old / "unexpected").is_file())

    def test_named_list_and_gc_do_not_touch_other_packages(self):
        for name in ("alpha", "beta"):
            self.command("run", "--name", name, "--source", self.source)
        rows = json.loads(self.command("list", "--name", "alpha").stdout)
        self.assertEqual([row["name"] for row in rows], ["alpha"])
        result = self.command("gc", "--name", "alpha", "--idle-seconds", 0)
        self.assertEqual(json.loads(result.stdout)["packed_workspaces"], 1)
        for name in ("alpha", "beta"):
            self.assertEqual(json.loads(self.command("status", "--name", name).stdout)["packed"], name == "alpha")

    def test_rejected_switch_preserves_selection_and_profile_round_trip(self):
        self.build(self.source)
        index = next(self.cache.glob("*/index.json"))
        before = index.read_bytes()
        result = self.command("run", "--context", "debug", success=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--source", result.stderr)
        self.assertEqual(index.read_bytes(), before)
        self.command("run")
        status = json.loads(self.command("status").stdout)
        for field in ("profile", "profile_id"):
            again = json.loads(self.command("status", "--profile", status[field]).stdout)
            self.assertEqual(again["profile_id"], status["profile_id"])
        for key in ("unknown", "/other/" + status["profile_id"]):
            result = self.command("status", "--profile", key, success=False)
            self.assertIn("unknown workspace profile", result.stderr)

    def test_run_help_and_executable_hint(self):
        help_text = self.command("run", "--help").stdout
        self.assertIn("-- omktr --ninja -j2 all", help_text)
        self.assertNotIn("--mode", help_text)
        for args in (("all",), ("-j2", "all")):
            result = self.command("run", "--source", self.source, "--", *args, success=False)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("-- omktr --ninja", result.stderr)

    def test_profile_enumeration_and_explicit_maintenance(self):
        self.assertEqual(json.loads(self.command("list").stdout), [])
        self.assertFalse(self.cache.exists())
        self.build(self.source)
        first = self.profile().name
        self.build(self.source, "--context", "second")
        second = self.profile().name
        profiles = json.loads(self.command("list").stdout)
        self.assertEqual({p["profile"] for p in profiles}, {first, second})
        before = next(self.cache.glob("*/index.json")).read_bytes()
        self.command("pack", "--profile", first)
        self.assertTrue(json.loads(self.command("status", "--profile", first).stdout)["packed"])
        self.command("unpack", "--profile", first)
        self.assertEqual(next(self.cache.glob("*/index.json")).read_bytes(), before)
        self.assertNotEqual(self.command("status", "--profile", "../outside", success=False).returncode, 0)

    def test_list_and_gc_validate_metadata_before_packing(self):
        self.build(self.source)
        profile = self.profile()
        base = profile.parent
        for directory in (base, profile):
            directory.chmod(0o750)
        self.command("list")
        for directory in (base, profile):
            self.assertEqual(directory.stat().st_mode & 0o777, 0o750)
        for path in (base / "index.json", profile / "state.json"):
            external = self.root / path.name
            path.rename(external)
            path.symlink_to(external)
            for action in ("list", "gc"):
                result = self.command(action, "--idle-seconds=0", success=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("symlink", result.stderr)
                self.assertTrue((profile / "content").exists())
            path.unlink()
            external.rename(path)

    def test_workspace_target_runs_directly(self):
        (self.source / "Makefile").write_text("workspace:\n\t@printf target > result\n")
        subprocess.run([str(TOOL), "workspace"], cwd=self.source, env=self.env,
                       check=True, capture_output=True, timeout=10)
        self.assertEqual((self.source / "result").read_text(), "target")

    def test_cache_is_private_even_with_a_permissive_build_umask(self):
        self.cache.mkdir(mode=0o755)
        subprocess.run([str(TOOL), "--workspace", "run", "--root", str(self.cache),
                        "--name", "category/package", "--source", str(self.source),
                        "--", str(TOOL), "--ninja", "-j1"],
                       env=self.env, umask=0, capture_output=True, check=True, timeout=30)
        directory = self.directory()
        profile, base = directory.parent.parent, directory.parent.parent.parent
        self.assertEqual(base.stat().st_mode & 0o077, 0)
        self.assertEqual(profile.stat().st_mode & 0o077, 0)
        base.chmod(0o777)
        result = self.command("status", success=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not be writable by other users", result.stderr)

    def test_generated_source_ages_and_build_changes_survive_resynchronization(self):
        (self.source / "Makefile").write_text(
            "all: generated\ngenerated: template\n"
            "\t@cat template > generated; printf x >> generator-runs\n")
        for mode in ("direct", "ninja"):
            with self.subTest(mode=mode):
                (self.source / "template").write_text("old\n")
                (self.source / "generated").write_text("old\n")
                (self.source / "generated").chmod(0o644)
                os.utime(self.source / "template", ns=(100, 100))
                os.utime(self.source / "generated", ns=(200, 200))
                name = "generated/" + mode
                build = [str(TOOL), *(["--ninja", "--adopt-current"] if mode == "ninja" else []), "-j4"]

                def synchronize_and_build():
                    self.command("run", "--name", name, "--source", self.source, "--", *build)

                synchronize_and_build()
                directory = Path(self.command("path", "--name", name).stdout.strip())
                self.assertFalse((directory / "generator-runs").exists(),
                                 "a current distributed generated source was unnecessarily rebuilt")
                (self.source / "template").write_text("new\n")
                os.utime(self.source / "template", ns=(300, 300))
                synchronize_and_build()
                self.assertEqual((directory / "generated").read_text(), "new\n")
                synchronize_and_build()
                self.assertEqual((directory / "generated").read_text(), "new\n")
                self.assertEqual((directory / "generator-runs").read_text(), "x")
                (self.source / "generated").chmod(0o755)
                synchronize_and_build()
                self.assertEqual((directory / "generated").read_text(), "new\n")
                self.assertEqual((directory / "generated").stat().st_mode & 0o777, 0o755)
                self.assertEqual((directory / "generator-runs").read_text(), "x")

    def test_source_directory_mode_changes_retain_generated_outputs(self):
        nested = self.source / "nested"
        nested.mkdir()
        (nested / "input").write_text("source\n")
        (self.source / "Makefile").write_text(
            "all: nested/output\nnested/output: nested/input\n\t@cat $< > $@\n")
        for mode in ("direct", "ninja"):
            with self.subTest(mode=mode):
                nested.chmod(0o755)
                name = "directory/" + mode
                build = [str(TOOL), *(["--ninja"] if mode == "ninja" else []), "-j4"]
                self.command("run", "--name", name, "--source", self.source, "--", *build)
                directory = Path(self.command("path", "--name", name).stdout.strip())
                stamp = (directory / "nested/output").stat().st_mtime_ns
                nested.chmod(0o750)
                self.command("run", "--name", name, "--source", self.source, "--", *build)
                self.assertEqual((directory / "nested/output").stat().st_mtime_ns, stamp)
                self.assertEqual((directory / "nested").stat().st_mode & 0o777, 0o750)

    def test_same_directory_and_new_version_reuse_unchanged_objects(self):
        self.build(self.source)
        directory = self.directory()
        base = directory.parents[2]
        metadata = [base / name for name in ("index.json", "compilers.json")]
        stamps = [path.stat().st_mtime_ns for path in metadata]
        before = {p: (directory / p).stat().st_mtime_ns for p in ("a.o", "b.o", "app")}
        self.build()
        self.assertEqual([path.stat().st_mtime_ns for path in metadata], stamps)
        manifest = directory.parents[1] / "inputs.json"
        stamp = manifest.stat().st_mtime_ns
        self.build(self.source)
        self.assertEqual(manifest.stat().st_mtime_ns, stamp)
        self.assertEqual(before, {p: (directory / p).stat().st_mtime_ns for p in before})
        upgraded = self.root / "package-2.0"
        shutil.copytree(self.source, upgraded)
        # Release timestamps differ; identical inputs must retain workspace mtimes.
        for p in upgraded.iterdir():
            os.utime(p, ns=(123000000000, 123000000000))
        self.build(upgraded)
        self.assertEqual(directory, self.directory())
        self.assertEqual(before, {p: (directory / p).stat().st_mtime_ns for p in before})
        self.assertEqual(sorted((directory / "runs").read_text()), ["a", "b"])
        # A content change with a preserved source timestamp must still rebuild.
        stamp = (upgraded / "a.c").stat()
        (upgraded / "a.c").write_text("two\n")
        os.utime(upgraded / "a.c", ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.build(upgraded)
        self.assertGreater((directory / "a.o").stat().st_mtime_ns, before["a.o"])
        self.assertEqual((directory / "b.o").stat().st_mtime_ns, before["b.o"])
        self.assertEqual((directory / "app").read_text(), "two\nheader\nstable\n")

    def test_header_changes_and_removed_sources_update_the_graph(self):
        self.build(self.source)
        directory = self.directory()
        other = (directory / "b.o").stat().st_mtime_ns
        (self.source / "common.h").write_text("new header\n")
        self.build(self.source)
        self.assertEqual((directory / "b.o").stat().st_mtime_ns, other)
        (self.source / "Makefile").write_text("all: app\napp: a.c\n\t@cat a.c > $@\n")
        (self.source / "b.c").unlink()
        self.build(self.source)
        self.assertFalse((directory / "b.c").exists())
        self.assertEqual((directory / "app").read_text(), "one\n")

    def test_changed_source_links_rebuild_even_with_older_referents(self):
        outside = self.root / "outside"
        outside.mkdir()
        for root in (self.source, outside):
            for name, value in (("one", "one\n"), ("two", "two\n")):
                folder = root / name
                folder.mkdir()
                (folder / "input").write_text(value)
        external_stamps = {p: p.stat().st_mtime_ns for p in outside.glob("*/input")}
        link = self.source / "selected"
        for mode in ("direct", "ninja"):
            for kind in ("file", "directory", "external"):
                with self.subTest(mode=mode, kind=kind):
                    link.unlink(missing_ok=True)
                    suffix = "/input" if kind == "directory" else ""
                    (self.source / "Makefile").write_text(
                        f"all: output\noutput: selected{suffix}\n\t@cat $< > $@\n")

                    def referent(version):
                        return (outside / version / "input" if kind == "external" else
                                Path(version) if kind == "directory" else Path(version) / "input")

                    link.symlink_to(referent("one"))
                    name = f"links/{mode}/{kind}"
                    build = [str(TOOL), *(["--ninja"] if mode == "ninja" else []), "-j4"]

                    def run():
                        self.command("run", "--name", name, "--source", self.source, "--", *build)

                    run()
                    directory = Path(self.command("path", "--name", name).stdout.strip())
                    output = directory / "output"
                    self.assertEqual(output.read_text(), "one\n")
                    before = output.stat().st_mtime_ns
                    run()
                    self.assertEqual(output.stat().st_mtime_ns, before)
                    self.command("pack", "--name", name)
                    run()
                    self.assertEqual(output.stat().st_mtime_ns, before)
                    self.command("pack", "--name", name)
                    link.unlink()
                    link.symlink_to(referent("two"))
                    run()
                    self.assertEqual(output.read_text(), "two\n")
                    after = output.stat().st_mtime_ns
                    run()
                    self.assertEqual(output.stat().st_mtime_ns, after)
        self.assertEqual(external_stamps, {p: p.stat().st_mtime_ns for p in external_stamps})

    def test_removed_input_directory_never_follows_generated_parent_link(self):
        (self.source / "folder/empty").mkdir(parents=True)
        self.build(self.source)
        directory = self.directory()
        outside = self.root / "outside"
        (outside / "empty").mkdir(parents=True)
        shutil.rmtree(directory / "folder")
        (directory / "folder").symlink_to(outside)
        shutil.rmtree(self.source / "folder")
        result = self.command("run", "--source", self.source, "--", "true", success=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("outside managed workspace", result.stderr)
        self.assertTrue((outside / "empty").is_dir())

    def test_configuration_flags_and_compiler_identity_select_separate_lanes(self):
        self.build(self.source)
        first = self.directory()
        self.build(self.source, env={**self.env, "CFLAGS": "-O0"})
        self.assertNotEqual(first, self.directory())
        self.build(self.source)
        self.assertEqual(first, self.directory())
        compiler = self.root / "compiler"
        compiler.write_text("#!/bin/sh\nexit 0\n")
        compiler.chmod(0o755)
        env = {**self.env, "CC": shlex.quote(str(compiler))}
        self.build(self.source, env=env)
        old = self.directory()
        stamp = compiler.stat()
        compiler.write_text("#!/bin/sh\nexit 1\n")
        os.utime(compiler, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.build(self.source, env=env)
        self.assertNotEqual(old, self.directory())

    def test_compression_restores_ninja_state_and_nanosecond_timestamps(self):
        (self.source / "large-source").write_bytes(b"retained source line\n" * 100_000)
        (self.source / "alias").symlink_to("a.c")
        self.build(self.source)
        directory, profile = self.directory(), self.profile()
        before = {p: (directory / p).stat().st_mtime_ns for p in ("a.c", "a.o", "b.o", "app", "runs")}
        result = json.loads(self.command("pack").stdout)
        self.assertLess(result["compressed_bytes"], result["original_bytes"] / 4)
        self.assertFalse((directory / "a.o").exists())
        self.assertTrue((profile / "content.tar.xz").exists())
        self.build()
        self.assertEqual(before, {p: (directory / p).stat().st_mtime_ns for p in before})
        self.assertEqual(os.readlink(directory / "alias"), "a.c")
        self.assertFalse((profile / "content.tar.xz").exists())

    def test_explicit_formats_and_legacy_archives_restore_build_state(self):
        (self.source / "alias").symlink_to("a.c")
        (self.source / "a.c").chmod(0o751)
        self.build(self.source)
        directory, profile = self.directory(), self.profile()
        expected_runs = (directory / "runs").read_text()
        for compression, suffix in (("xz", "xz"), ("zstd", "zst")):
            with self.subTest(compression=compression):
                before = {p.name: (p.lstat().st_mode, p.lstat().st_mtime_ns)
                          for p in directory.iterdir()}
                result = json.loads(self.command("pack", "--compression=" + compression).stdout)
                self.assertEqual(result["compression"], compression)
                archive = profile / ("content.tar." + suffix)
                self.assertTrue(archive.exists())
                state_path = profile / "state.json"
                state = json.loads(state_path.read_text())
                self.assertEqual(state["archive_format"], compression)
                if compression == "xz":
                    # A pre-upgrade workspace has no archive_format field.
                    state.pop("archive_format")
                    state_path.write_text(json.dumps(state))
                self.command("unpack")
                self.assertEqual(before, {p.name: (p.lstat().st_mode, p.lstat().st_mtime_ns)
                                          for p in directory.iterdir()})
                self.assertEqual(os.readlink(directory / "alias"), "a.c")
                self.assertFalse(archive.exists())
                self.build()
                self.assertEqual((directory / "runs").read_text(), expected_runs)

    def test_zstd_corruption_and_unknown_format_preserve_archive(self):
        self.build(self.source)
        profile = self.profile()
        self.command("pack", "--compression=zstd")
        archive = profile / "content.tar.zst"
        state_path = profile / "state.json"
        state = json.loads(state_path.read_text())
        state["archive_format"] = "unknown"
        state_path.write_text(json.dumps(state))
        self.assertIn("unsupported workspace archive format",
                      self.command("unpack", success=False).stderr)
        self.assertIn("unsupported workspace archive format",
                      self.command("pack", success=False).stderr)
        state["archive_format"] = "zstd"
        state_path.write_text(json.dumps(state))
        archive.write_bytes(b"corrupt" + archive.read_bytes()[7:])
        self.assertIn("checksum mismatch", self.command("unpack", success=False).stderr)
        self.assertTrue(archive.exists())
        self.assertFalse((profile / "content/source/app").exists())

    def test_zstd_distribution_command_roundtrip_and_failed_publication(self):
        self.build(self.source)
        profile = self.profile()
        state_path = profile / "state.json"
        original_state = state_path.read_bytes()
        spec = importlib.util.spec_from_file_location("workspace_helper", HELPER)
        helper = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(helper)
        with mock.patch.object(helper, "has_zstd_module", return_value=False):
            state = json.loads(original_state)
            with mock.patch.object(helper.shutil, "which", return_value=None):
                with self.assertRaisesRegex(RuntimeError, "compression.zstd module or the zstd command"):
                    helper.pack(profile, state, "zstd")
            self.assertEqual(original_state, state_path.read_bytes())
            with mock.patch.object(helper.subprocess, "run", return_value=mock.Mock(
                    returncode=1, stderr=b"injected compressor failure")):
                with self.assertRaisesRegex(RuntimeError, "injected compressor failure"):
                    helper.pack(profile, state, "zstd")
            self.assertEqual(original_state, state_path.read_bytes())
            self.assertFalse((profile / "content.tar.zst").exists())
            before = {str(p.relative_to(profile / "content")): (p.read_bytes(), p.stat().st_mtime_ns)
                      for p in (profile / "content").rglob("*") if p.is_file()}
            helper.pack(profile, state, "zstd")
        # Exercise CLI -> stdlib and stdlib -> CLI interoperability wherever
        # Python supplies the module; Alpine exercises CLI in both directions.
        helper.unpack(profile, state)
        helper.pack(profile, state, "zstd")
        with mock.patch.object(helper, "has_zstd_module", return_value=False):
            helper.unpack(profile, state)
        self.assertEqual(before, {str(p.relative_to(profile / "content")): (p.read_bytes(), p.stat().st_mtime_ns)
                                  for p in (profile / "content").rglob("*") if p.is_file()})

    def test_subsecond_inputs_rebuild_with_a_shell_rejecting_test_nt(self):
        temporary_shell = tempfile.TemporaryDirectory(prefix="omktr-precision-")
        self.addCleanup(temporary_shell.cleanup)
        shell = Path(temporary_shell.name) / "shell"
        shell.write_text("#!/bin/sh\ncase \"$*\" in *' -nt '*) exit 92 ;; esac\nexec /bin/sh \"$@\"\n")
        shell.chmod(0o755)
        (self.source / "Makefile").write_text(
            f"SHELL := {shell}\nall: result\nresult: input\n\t@cat input > result\n")
        (self.source / "input").write_text("old")
        self.build(self.source)
        directory = self.directory()
        (directory / "input").write_text("new")
        stamp = time.time_ns() // 10**9 * 10**9 - 10**9
        os.utime(directory / "result", ns=(stamp + 100_000_000, stamp + 100_000_000))
        os.utime(directory / "input", ns=(stamp + 200_000_000, stamp + 200_000_000))
        with (directory / "Makefile").open("a") as makefile:
            makefile.write("\n# Regenerate while the previous output exists.\n")
        self.build()
        self.assertEqual((directory / "result").read_text(), "new")

    def test_interrupted_pack_keeps_expanded_files_and_metadata(self):
        self.build(self.source)
        directory, profile = self.directory(), self.profile()
        state_path = profile / "state.json"
        before = state_path.read_bytes()
        spec = importlib.util.spec_from_file_location("workspace_helper", HELPER)
        helper = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(helper)
        for compression in ("xz", "zstd"):
            with self.subTest(compression=compression):
                with mock.patch.object(helper, "restore_archive", side_effect=KeyboardInterrupt):
                    with self.assertRaises(KeyboardInterrupt):
                        helper.pack(profile, json.loads(before), compression)
                self.assertEqual(before, state_path.read_bytes())
                self.assertTrue((directory / "app").is_file())
                self.assertEqual(list(profile.glob(".archive-*")), [])
                self.assertEqual(list(profile.glob("content.tar.*")), [])

    def test_compression_options_are_validated_before_using_workspace(self):
        result = self.command("pack", "--compression=invalid", success=False)
        self.assertEqual(result.returncode, 2)
        result = self.command("run", "--compression=zstd", success=False)
        self.assertEqual(result.returncode, 2)

    def test_gc_records_selected_format_without_implicitly_repacking(self):
        self.build(self.source)
        profile = self.profile()
        self.command("gc", "--idle-seconds=0", "--compression=zstd")
        archive = profile / "content.tar.zst"
        before = archive.read_bytes()
        self.assertEqual(json.loads(self.command("status").stdout)["archive_format"], "zstd")
        result = json.loads(self.command("pack", "--compression=xz").stdout)
        self.assertEqual(result, dict(already_packed=True, compression="zstd"))
        self.assertEqual(before, archive.read_bytes())
        self.build()

    def test_corrupt_archive_fails_without_publishing_partial_restore(self):
        self.build(self.source)
        profile = self.profile()
        self.command("pack")
        archive = profile / "content.tar.xz"
        archive.write_bytes(b"corrupt" + archive.read_bytes()[7:])
        result = self.command("unpack", success=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("checksum mismatch", result.stderr)
        self.assertFalse((profile / "content/source/app").exists())
        self.assertTrue(archive.exists())

    def test_hard_linked_outputs_are_retained_without_lossy_compression(self):
        self.build(self.source)
        directory, profile = self.directory(), self.profile()
        os.link(directory / "app", directory / "alias")
        result = self.command("pack", success=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("hard-linked", result.stderr)
        self.assertEqual((directory / "app").stat().st_ino, (directory / "alias").stat().st_ino)
        self.assertFalse((profile / "content.tar.xz").exists())

    def test_archive_path_traversal_is_rejected(self):
        self.build(self.source)
        profile = self.profile()
        self.command("pack")
        archive = profile / "content.tar.xz"
        manifest = dict(entries={"../escape": dict(kind="file", mode=0o644,
                                                 identity=[0, 0, 0, 1], sha256="bad")}, inputs={})
        with tarfile.open(archive, "w:xz") as out:
            data = json.dumps(manifest).encode()
            member = tarfile.TarInfo("manifest.json")
            member.size = len(data)
            out.addfile(member, io.BytesIO(data))
            member = tarfile.TarInfo("payload/../escape")
            member.size = 1
            out.addfile(member, io.BytesIO(b"x"))
        state = json.loads((profile / "state.json").read_text())
        with archive.open("rb") as stream:
            state["archive_sha256"] = hashlib.file_digest(stream, "sha256").hexdigest()
        (profile / "state.json").write_text(json.dumps(state))
        self.assertNotEqual(self.command("unpack", success=False).returncode, 0)
        self.assertFalse((profile / "escape").exists())
        self.assertFalse((profile / "content/source/app").exists())

    def test_child_status_and_failed_configuration_are_preserved(self):
        result = self.command("run", "--source", self.source, "--configure", "exit 7",
                              "--", "sh", "-c", "printf bad > ran", success=False)
        self.assertEqual(result.returncode, 7)
        self.assertFalse((self.directory() / "ran").exists())
        retry = self.command("run", "--", "sh", "-c", "printf bad > ran", success=False)
        self.assertEqual(retry.returncode, 7)
        self.assertFalse((self.directory() / "ran").exists())
        self.build(self.source, "--configure", "printf configured > configured")
        self.assertTrue((self.directory() / "configured").exists())
        result = self.command("run", "--configure", "exit 9", "--", "true", success=False)
        self.assertEqual(result.returncode, 9)
        self.assertEqual(self.command("run", "--", "true", success=False).returncode, 9)
        self.build(None, "--configure", "")

    def test_real_compiler_depfiles_recipe_changes_and_restored_noop(self):
        makefile = (
            "BIAS := 0\nall: app\napp: a.o b.o\n\t@$(CC) a.o b.o -o app\n"
            "a.o: .KATI_DEPFILE = a.d\na.o: a.c\n"
            "\t@$(CC) -MMD -MF a.d -c a.c -o a.o\n"
            "b.o: .KATI_DEPFILE = b.d\nb.o: b.c\n"
            "\t@$(CC) -MMD -MF b.d -DBIAS=$(BIAS) -c b.c -o b.o\n")
        (self.source / "Makefile").write_text(makefile)
        (self.source / "a.c").write_text(
            '#include "common.h"\n#include <stdio.h>\n'
            'int b(void); int main(void) { printf("%d\\n", VALUE + b()); }\n')
        (self.source / "b.c").write_text("int b(void) { return 2 + BIAS; }\n")
        (self.source / "common.h").write_text("#define VALUE 1\n")
        self.build(self.source)
        directory = self.directory()
        before = {p: (directory / p).stat().st_mtime_ns for p in ("a.o", "b.o", "app")}
        self.command("pack")
        self.build()
        self.assertEqual(before, {p: (directory / p).stat().st_mtime_ns for p in before})
        upgraded = self.root / "package-2.0"
        shutil.copytree(self.source, upgraded)
        (upgraded / "common.h").write_text("#define VALUE 3\n")
        self.build(upgraded)
        self.assertGreater((directory / "a.o").stat().st_mtime_ns, before["a.o"])
        self.assertEqual((directory / "b.o").stat().st_mtime_ns, before["b.o"])
        (upgraded / "Makefile").write_text(makefile.replace("BIAS := 0", "BIAS := 7"))
        self.build(upgraded)
        self.assertEqual(subprocess.check_output([str(directory / "app")], text=True), "12\n")
        self.command("run", "--name", "fresh/control", "--source", upgraded,
                     "--", str(TOOL), "--ninja", "-j4")
        fresh = Path(self.command("path", "--name", "fresh/control").stdout.strip())
        for name in ("a.o", "b.o", "app"):
            self.assertEqual((directory / name).read_bytes(), (fresh / name).read_bytes())

    def test_global_exports_invalidate_retained_recipe_outputs(self):
        for depfile in (False, True):
            with self.subTest(depfile=depfile):
                name = "exports/" + str(depfile)

                def build():
                    self.command("run", "--name", name, "--source", self.source,
                                 "--", str(TOOL), "--ninja", "-j4")

                for value in ("old", "new", "third", "quoted '$ \\ slash\nlast line\n"):
                    metadata = "output: .KATI_DEPFILE = output.d\n" if depfile else ""
                    dependency = "; printf 'output: input\\n' > output.d" if depfile else ""
                    definition = value.replace("$", "$$")
                    (self.source / "Makefile").write_text(
                        f"define VALUE\n{definition}\nendef\nexport VALUE\nall: output\n{metadata}"
                        "output: input\n\t@printf '%s' \"$$VALUE\" > output; "
                        f"printf x >> runs{dependency}\n")
                    (self.source / "input").write_text("unchanged\n")
                    build()
                    directory = Path(self.command("path", "--name", name).stdout.strip())
                    self.assertEqual((directory / "output").read_text(), value)
                    stamp = (directory / "output").stat().st_mtime_ns
                    runs = (directory / "runs").read_text()
                    build()
                    self.assertEqual((directory / "output").stat().st_mtime_ns, stamp)
                    self.assertEqual((directory / "runs").read_text(), runs)
                self.assertEqual((directory / "runs").read_text(), "xxxx")
                self.command("pack", "--name", name)
                build()
                self.assertEqual((directory / "output").stat().st_mtime_ns, stamp)
                self.assertEqual((directory / "runs").read_text(), "xxxx")

    def test_elided_dummy_recipe_retains_identity_for_later_changes(self):
        (self.source / "Makefile").write_text("all: output\noutput:\n\t@:\n")
        (self.source / "output").write_text("distributed\n")
        self.build(self.source)
        directory = self.directory()
        stamp = (directory / "output").stat().st_mtime_ns
        subprocess.run(["ninja", "-f", ".openmktr/ninja/build.ninja", "-t", "clean"],
                       cwd=directory, check=True, capture_output=True)
        self.assertEqual((directory / "output").stat().st_mtime_ns, stamp)
        self.command("pack")
        self.build()
        self.assertEqual((directory / "output").stat().st_mtime_ns, stamp)
        (self.source / "Makefile").write_text(
            "all: output\noutput:\n\t@printf rebuilt > output; printf x >> runs\n")
        self.build(self.source)
        self.assertEqual((directory / "output").read_text(), "rebuilt")
        self.build(self.source)
        self.assertEqual((directory / "runs").read_text(), "x")

    def test_global_export_tracking_preserves_compiler_depfile_inference(self):
        (self.source / "Makefile").write_text(
            "export LABEL := retained\nall: a.o\na.o: a.c\n"
            "\t@$(CC) -MMD -MF a.d -c a.c -o a.o\n")
        (self.source / "a.c").write_text('#include "common.h"\nint value = VALUE;\n')
        (self.source / "common.h").write_text("#define VALUE 1\n")

        def build():
            self.command("run", "--source", self.source, "--", str(TOOL),
                         "--ninja", "-j4")

        build()
        directory = self.directory()
        self.assertRegex((directory / ".openmktr/ninja/build.ninja").read_text(),
                         r"omktr_depfile = .*\.kati-inferred-deps[^\n]*\.tmp\n")
        original = (directory / "a.o").read_bytes()
        stamp = (directory / "a.o").stat().st_mtime_ns
        build()
        self.assertEqual((directory / "a.o").stat().st_mtime_ns, stamp)
        (self.source / "common.h").write_text("#define VALUE 2\n")
        build()
        self.assertNotEqual((directory / "a.o").read_bytes(), original)

    def test_out_of_tree_configuration_reuses_unchanged_release(self):
        configure = ('printf x >> configurations; '
                     'printf "all: app\\napp: ../source/a.c\\n\\t@cat ../source/a.c > app\\n" > Makefile')
        self.build(self.source, "--out-of-tree", "--configure", configure)
        directory = self.directory()
        self.assertEqual(directory.name, "build")
        stamp = (directory / "app").stat().st_mtime_ns
        upgraded = self.root / "package-2.0"
        shutil.copytree(self.source, upgraded)
        self.build(upgraded)
        self.assertEqual((directory / "configurations").read_text(), "x")
        self.assertEqual((directory / "app").stat().st_mtime_ns, stamp)
        (upgraded / "a.c").write_text("changed\n")
        self.build(upgraded)
        self.assertEqual((directory / "configurations").read_text(), "xx")
        self.assertEqual((directory / "app").read_text(), "changed\n")

    def test_active_build_excludes_gc_and_forwards_cancellation(self):
        self.build(self.source)
        directory = self.directory()
        process = subprocess.Popen(
            [str(TOOL), "--workspace", "run", "--root", str(self.cache),
             "--name", "category/package", "--", "sh", "-c",
             "trap 'printf stopped > stopped; exit 0' TERM; "
             "printf ready > ready; while :; do sleep 1; done"],
            env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.addCleanup(lambda: process.kill() if process.poll() is None else None)
        deadline = time.monotonic() + 10
        while not (directory / "ready").exists() and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertTrue((directory / "ready").exists())
        result = json.loads(self.command("gc", "--idle-seconds", "0").stdout)
        self.assertEqual(result["packed_workspaces"], 0)
        self.assertTrue((directory / "app").exists())
        process.send_signal(signal.SIGTERM)
        stdout, stderr = process.communicate(timeout=10)
        self.assertEqual(process.returncode, 143, stdout + stderr)
        self.assertEqual((directory / "stopped").read_text(), "stopped")
        result = json.loads(self.command("gc", "--idle-seconds", "0").stdout)
        self.assertEqual(result["packed_workspaces"], 1)
        self.build()
        self.assertTrue((directory / "app").exists())

    def test_portage_phase_refreshes_idle_age_without_releasing_ownership(self):
        builddir = self.root / "portage/package-1"
        builddir.parent.mkdir()
        lockfile = builddir.parent / ".package-1.portage_lockfile"
        env = dict(self.env, CATEGORY="category", PN="lease", SLOT="0", CHOST="target",
                   CBUILD="target", EAPI="8", EPREFIX="", S=str(self.source), B=str(self.source),
                   WORKDIR=str(self.root), PORTAGE_BUILDDIR=str(builddir), DEPEND="", BDEPEND="")
        with lockfile.open("w") as lock:
            fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            source = Path(self.command("portage-prepare", env=env).stdout.splitlines()[0])
            statefile = source.parent.parent / "state.json"
            state = json.loads(statefile.read_text())
            state["last_used"] = 0  # Simulate a source phase lasting over an hour.
            statefile.write_text(json.dumps(state))
            started = time.time()
            self.command("portage-enter", env={**env, "EBUILD_PHASE": "install"})
            state = json.loads(statefile.read_text())
            self.assertGreaterEqual(state["last_used"], started)
            self.assertEqual(state["owner"], str(lockfile))
        self.assertEqual(json.loads(self.command("gc", "--idle-seconds", "3600").stdout),
                         {"packed_workspaces": 0})

    def test_interrupted_source_sync_requires_recovery_and_removes_partial_inputs(self):
        self.build(self.source)
        directory = self.directory()
        before = (directory / "runs").read_text()
        upgraded = self.root / "package-2.0"
        shutil.copytree(self.source, upgraded)
        (upgraded / "00-new.c").write_text("new input\n")
        (upgraded / "a.c").write_text("two\n")
        startup = self.root / "fault-injection"
        startup.mkdir()
        (startup / "sitecustomize.py").write_text(
            "import os, signal\n"
            "replace = os.replace\n"
            "count = 0\n"
            "def interrupt(source, target):\n"
            "    global count\n"
            "    replace(source, target)\n"
            "    if os.path.basename(source).startswith('.input-'):\n"
            "        count += 1\n"
            "        if count == 2: os.kill(os.getpid(), signal.SIGTERM)\n"
            "os.replace = interrupt\n")
        result = self.command("run", "--source", upgraded, "--", str(TOOL), "--ninja",
                              env={**self.env, "PYTHONPATH": str(startup)}, success=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue((directory / "00-new.c").exists())
        self.assertEqual((directory / "a.c").read_text(), "two\n")
        self.assertTrue(json.loads(self.command("status").stdout)["synchronization_pending"])
        result = self.command("run", "--", str(TOOL), "--ninja", success=False)
        self.assertIn("source synchronization incomplete", result.stderr)
        self.assertNotEqual(self.command("pack", success=False).returncode, 0)
        self.assertEqual((directory / "runs").read_text(), before)
        # A rollback must restore the original input even though its incoming
        # hash equals the last successful synchronization's hash.
        self.build(self.source)
        self.assertEqual((directory / "app").read_text(), "one\nheader\nstable\n")
        self.assertFalse((directory / "00-new.c").exists())
        result = self.command("run", "--source", upgraded, "--", str(TOOL), "--ninja",
                              env={**self.env, "PYTHONPATH": str(startup)}, success=False)
        self.assertNotEqual(result.returncode, 0)
        recovered = self.root / "package-3.0"
        shutil.copytree(self.source, recovered)
        (recovered / "a.c").write_text("three\n")
        (recovered / "b.c").write_text("new stable\n")
        self.build(recovered)
        self.assertFalse((directory / "00-new.c").exists())
        self.assertFalse((directory.parent.parent / ".sync").exists())
        self.assertEqual((directory / "app").read_text(), "three\nheader\nnew stable\n")


if __name__ == "__main__":
    unittest.main()

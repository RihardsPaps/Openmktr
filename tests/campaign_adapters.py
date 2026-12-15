#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Portable safety/contract tests; no external project builds or GNU tools."""

import hashlib
import json
import os
import signal
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "validation"))
from campaign_adapters import Adapter, AdapterBlocked, PROJECTS, SCENARIOS, contained, inventory


class Adapters(unittest.TestCase):
    def setUp(self):
        # Pure fixture tests do not claim official local-storage qualification.
        self.storage_guard = patch("campaign_adapters.require_local_path", lambda path: Path(path).absolute())
        self.storage_guard.start()
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.config = dict(candidate="/tools/omktr", make="/tools/gmake", archives=str(self.root / "archives"),
                           environment={"CAMPAIGN_TEST": "yes"})
        self.calls = []
        self.adapter = Adapter("synthetic", self.config, self.root / "fixture", self.runner)

    def tearDown(self):
        self.temp.cleanup()
        self.storage_guard.stop()

    def runner(self, argv, cwd, env, category):
        self.calls.append((argv, cwd, env, category))
        return dict(status=0)

    def seed(self):
        state = self.adapter.prepare("candidate", 8)
        self.build_fixture(state)
        self.adapter.verify(state, {}, "clean")
        self.adapter.checkpoint(state)
        return state

    def build_fixture(self, state):
        source, build = state["source"], state["build"]
        for stem in ("first", "second"):
            (build / (stem + ".o")).write_bytes((source / (stem + ".txt")).read_bytes() +
                                               (source / "shared.h").read_bytes())
        if not (build / "unrelated.o").exists():
            (build / "unrelated.o").write_text("unrelated\n")
        (build / "result").write_bytes((build / "first.o").read_bytes() + (build / "second.o").read_bytes())

    def test_plain_aggressive_command_and_baseline(self):
        state = self.adapter.prepare("candidate", 8)
        candidate = self.adapter.commands(state, "candidate", 8, "clean")[0]
        self.assertEqual(candidate[:4], ["/tools/omktr", "build", "--graph_optimizations=aggressive", "-j8"])
        self.assertNotIn("--use_ninja_phony_output", candidate)
        baseline = self.adapter.prepare("baseline", 8)
        command = self.adapter.commands(baseline, "baseline", 8, "clean")[0]
        self.assertEqual(command[:2], ["/tools/gmake", "-j8"])
        self.assertNotIn("build", command)

    def test_checkpoint_restores_entire_private_and_source_state(self):
        state = self.seed()
        cache = state["build"] / ".openmktr"
        cache.mkdir()
        (cache / "private-state").write_text("uncheckpointed")
        self.adapter.transition(state, "source")
        self.assertIn("campaign", (state["source"] / "first.txt").read_text())
        self.adapter.restore(state)
        self.assertEqual((state["source"] / "first.txt").read_text(), "first\n")
        self.assertFalse(cache.exists())
        self.assertEqual(self.adapter.artifacts(state), state["checkpoint_artifacts"])

    def test_missed_source_rebuild_and_stale_artifact_are_rejected(self):
        state = self.seed()
        before = self.adapter.snapshot(state)
        self.adapter.transition(state, "source")
        with self.assertRaisesRegex(RuntimeError, "missed expected"):
            self.adapter.verify(state, before, "source")
        (state["build"] / "first.o").write_text("wrong\n")
        with self.assertRaisesRegex(RuntimeError, "stale input"):
            self.adapter.verify(state, before, "source")

    def test_header_content_mutation_and_unexpected_source_write(self):
        state = self.seed()
        before = self.adapter.snapshot(state)
        self.adapter.transition(state, "header")
        self.assertIn("campaign", (state["source"] / "shared.h").read_text())
        self.build_fixture(state)
        self.adapter.verify(state, before, "header")
        (state["source"] / "unintended").write_text("build output")
        with self.assertRaisesRegex(RuntimeError, "changed release source"):
            self.adapter.verify(state, before, "header")

    def test_noop_rebuild_is_rejected(self):
        state = self.seed()
        before = self.adapter.snapshot(state)
        self.adapter.transition(state, "warm-noop")
        self.adapter.verify(state, before, "warm-noop")
        (state["build"] / "first.o").write_text("unnecessary")
        with self.assertRaisesRegex(RuntimeError, "rebuilt objects"):
            self.adapter.verify(state, before, "warm-noop")

    def test_clean_removes_all_build_state(self):
        state = self.seed()
        self.adapter.transition(state, "clean")
        self.assertEqual(list(state["build"].iterdir()), [])
        self.assertEqual((state["source"] / "first.txt").read_text(), "first\n")

    def test_missing_and_relink_transitions(self):
        state = self.seed()
        before = self.adapter.snapshot(state)
        self.adapter.transition(state, "missing")
        self.assertFalse((state["build"] / "first.o").exists())
        self.assertEqual(state["expected"], ["first.o"])
        with self.assertRaisesRegex(RuntimeError, "missed expected"):
            self.adapter.verify(state, before, "missing")
        self.adapter.restore(state)
        self.adapter.transition(state, "relink")
        self.assertFalse((state["build"] / "result").exists())
        self.assertTrue((state["build"] / "first.o").exists())

    def test_load_checks_environment_and_completed_checkpoint(self):
        state = self.seed()
        loaded = self.adapter.load("candidate", 8)
        self.assertEqual(loaded["source"], state["source"])
        self.adapter.restore(loaded)
        self.config["environment"]["CAMPAIGN_TEST"] = "changed"
        with self.assertRaisesRegex(AdapterBlocked, "environment changed"):
            self.adapter.load("candidate", 8)

    def test_partial_setup_is_not_resumable_or_overwritten(self):
        state = self.adapter.prepare("candidate", 8)
        with self.assertRaisesRegex(AdapterBlocked, "checkpoint"):
            self.adapter.load("candidate", 8)
        with self.assertRaisesRegex(AdapterBlocked, "already exists"):
            self.adapter.prepare("candidate", 8)

    def test_paths_cannot_escape_or_delete_workspace_root(self):
        for name in ("../other", ".", "/outside"):
            with self.assertRaises(ValueError):
                contained(self.root, name)
        self.root.joinpath("safe").mkdir()
        self.assertEqual(contained(self.root, "safe"), self.root / "safe")

    def test_all_six_adapters_pin_releases_and_expose_blockers(self):
        pins = {"ffmpeg": "9.0.2", "linux": "7.3", "libreoffice": "26.8.2.2",
                "gcc": "16.2.0", "uboot": "2026.10", "buildroot": "2026.08.1"}
        for project in PROJECTS:
            adapter = Adapter(project, self.config, self.root / project, self.runner)
            self.assertEqual(adapter.release["version"], pins[project])
            self.assertEqual(set(adapter.capabilities()["scenarios"]), set(SCENARIOS))
            self.assertTrue(adapter.capabilities()["qualification_blockers"])

    def test_gcc_bootstrap_is_explicit_and_retains_stages(self):
        adapter = Adapter("gcc", self.config, self.root / "gcc", self.runner)
        state = dict(source=self.root / "source", build=self.root / "build", env=adapter.environment(),
                     work=self.root / "gcc" / "candidate-j24", variant="candidate", jobs=24)
        command = adapter.preparation_commands(state)[0]
        self.assertIn("--enable-bootstrap", command)
        self.assertIn("--enable-languages=c,c++", command)
        self.assertNotIn("--disable-bootstrap", command)
        build = adapter.commands(state, "candidate", 24, "clean")[-1]
        self.assertEqual(build[-1], "bootstrap")
        self.assertNotIn("bootstrap-lean", build)

    def test_unprepared_buildroot_package_transition_blocks(self):
        adapter = Adapter("buildroot", self.config, self.root / "buildroot", self.runner)
        for scenario in ("source", "header", "missing", "repeated"):
            with self.assertRaisesRegex(AdapterBlocked, "requires generated configuration"):
                adapter.transition(dict(source=self.root, build=self.root), scenario)

    def test_out_of_tree_build_does_not_generate_graph_in_release_source(self):
        for project in ("uboot", "buildroot"):
            adapter = Adapter(project, self.config, self.root / project, self.runner)
            state = dict(source=self.root / "source", build=self.root / "build", env=adapter.environment(),
                         work=self.root / project / "candidate-j24", variant="candidate", jobs=24)
            configure = adapter.preparation_commands(state)[0]
            self.assertIn("-C", configure)
            build = adapter.commands(state, "candidate", 24, "clean")[-1]
            self.assertNotIn("-C", build)
            self.assertNotIn(str(state["source"]), build)

    def test_environment_is_curated_and_execution_controls_cannot_be_hidden(self):
        with patch.dict(os.environ, {"HOSTNAME": "changing-container", "SECRET_TOKEN": "secret",
                                     "MAKEFLAGS": "-j999", "KATI_GRAPH_SETTINGS": "hidden"}):
            environment = self.adapter.environment()
        for key in ("HOSTNAME", "SECRET_TOKEN", "MAKEFLAGS", "KATI_GRAPH_SETTINGS"):
            self.assertNotIn(key, environment)
        self.assertEqual(environment["CCACHE_DISABLE"], "1")
        self.config["environment"]["MAKEFLAGS"] = "-j999"
        with self.assertRaisesRegex(ValueError, "execution controls"):
            self.adapter.environment()

    def test_graph_requires_a_new_dependency_witness(self):
        state = self.seed()
        before = self.adapter.snapshot(state)
        self.adapter.transition(state, "graph")
        graph = (state["source"] / "Makefile").read_text()
        self.assertIn("all: .campaign-graph-witness", graph)
        with self.assertRaisesRegex(RuntimeError, "required witness"):
            self.adapter.verify(state, before, "graph")
        (state["build"] / ".campaign-graph-witness").write_text("graph-1\n")
        self.adapter.verify(state, before, "graph")

    def enable_oracle(self):
        for tool in ("candidate", "make"):
            path = self.root / tool
            path.write_text(tool)
            self.config[tool] = str(path)
        original = self.adapter.runner

        def runner(argv, cwd, env, category):
            if category == "oracle-build":
                source = Path(next(x.split("=", 1)[1] for x in argv if x.startswith("SOURCE=")))
                self.build_fixture(dict(source=source, build=cwd))
            return original(argv, cwd, env, category)
        self.adapter.runner = runner

    def test_oracle_uses_exact_paths_preserves_original_inodes_and_reuses_receipt(self):
        self.enable_oracle()
        state = self.seed()
        (state["build"] / "private-cache").write_text("preserve")
        original_inode = (state["build"] / "first.o").stat().st_ino
        original_source_inode = (state["source"] / "first.txt").stat().st_ino
        receipt = self.adapter.oracle(state, "source")
        self.assertTrue(receipt["passed"])
        self.assertEqual((state["build"] / "first.o").stat().st_ino, original_inode)
        self.assertEqual((state["source"] / "first.txt").stat().st_ino, original_source_inode)
        self.assertEqual((state["build"] / "private-cache").read_text(), "preserve")
        oracle_calls = [call for call in self.calls if call[3] == "oracle-build"]
        self.assertEqual(oracle_calls[0][1], state["build"])
        self.assertEqual(self.adapter.oracle(state, "source"), receipt)
        self.assertEqual(self.adapter.oracle(state, "missing"), receipt)
        self.assertEqual(len([call for call in self.calls if call[3] == "oracle-build"]), 1)

    def test_oracle_failure_restores_original_and_produces_no_receipt(self):
        self.enable_oracle()
        state = self.seed()
        products = self.adapter.artifacts(state)

        def fail(argv, cwd, env, category):
            raise RuntimeError("deliberate failed oracle")
        self.adapter.runner = fail
        with self.assertRaisesRegex(RuntimeError, "deliberate failed oracle"):
            self.adapter.oracle(state, "source")
        self.assertEqual(self.adapter.artifacts(state), products)
        self.assertEqual(list((self.adapter.root / "oracle-receipts").iterdir()), [])
        self.assertFalse((state["work"] / "oracle-transaction.json").exists())

    def test_oracle_detects_stale_mutated_output(self):
        self.enable_oracle()
        state = self.seed()
        self.adapter.transition(state, "source")
        with self.assertRaisesRegex(RuntimeError, "oracle artifact mismatch"):
            self.adapter.oracle(state, "source")
        self.assertIn("campaign", (state["source"] / "first.txt").read_text())

    def test_load_recovers_interrupted_oracle_before_workspace_resume(self):
        state = self.seed()
        saved = state["work"] / "oracle-saved-source"
        state["source"].rename(saved)
        (state["work"] / "oracle-transaction.json").write_text(json.dumps({"project": "synthetic"}))
        loaded = self.adapter.load("candidate", 8)
        self.assertEqual((loaded["source"] / "first.txt").read_text(), "first\n")
        self.assertFalse(saved.exists())

    def test_repeated_steps_are_lazy_and_mutate_between_invocations(self):
        state = self.seed()
        sequence = self.adapter.steps(state, "repeated", 2)
        self.assertNotIn("campaign", (state["source"] / "first.txt").read_text())
        for index, commands in enumerate(sequence):
            self.assertEqual(len(commands), 1)
            text = (state["source"] / "first.txt").read_text()
            self.assertIn(f"campaign-{6 + index}", text)
            self.assertNotIn(f"campaign-{7 + index}", text)
            before = self.adapter.snapshot(state)
            self.build_fixture(state)
            self.adapter.verify(state, before, "repeated")
        self.assertEqual(index, 2)

    @unittest.skipUnless(os.name == "posix", "kernel boot supervisor uses POSIX pipes")
    def test_kernel_boot_supervisor_stops_on_evidence_and_rejects_wrong_version(self):
        qemu = self.root / "fixture-qemu"
        qemu.write_text(f"#!{sys.executable}\nimport time\n"
                        "print('Linux version 7.3 fixture', flush=True)\n"
                        "print('VFS: Unable to mount root fs', flush=True)\n"
                        "time.sleep(120)\n")
        qemu.chmod(0o700)
        self.config["projects"] = {"linux": {"qemu": str(qemu)}}

        def runner(argv, cwd, env, category):
            process = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, timeout=8, check=True)
            return dict(status=process.returncode)
        adapter = Adapter("linux", self.config, self.root / "linux", runner)
        work = self.root / "linux" / "candidate-j8"
        kernel = work / "build" / "arch/x86/boot/bzImage"
        kernel.parent.mkdir(parents=True)
        kernel.write_bytes(b"fixture kernel")
        state = dict(work=work, build=work / "build", cwd=work / "build", env=adapter.environment())
        start = time.monotonic()
        receipt = adapter.kernel_boot(state)
        self.assertTrue(receipt["passed"])
        self.assertFalse(receipt["userspace_verified"])
        self.assertLess(time.monotonic() - start, 5)
        qemu.write_text(f"#!{sys.executable}\n"
                        "print('Linux version 0.0 fixture', flush=True)\n"
                        "print('VFS: Unable to mount root fs', flush=True)\n")
        with self.assertRaises(subprocess.CalledProcessError):
            adapter.kernel_boot(state)

    def test_missing_qemu_remains_a_named_blocker(self):
        self.config["projects"] = {"linux": {"qemu": "/missing/campaign-qemu"}}
        adapter = Adapter("linux", self.config, self.root / "linux", self.runner)
        with self.assertRaisesRegex(AdapterBlocked, "qemu-system-x86_64 is unavailable"):
            adapter.kernel_boot(dict(env=adapter.environment()))

    def test_storage_guard_runs_before_root_resolution(self):
        with patch("campaign_adapters.require_local_path", side_effect=ValueError("remote path")) as guard:
            with self.assertRaisesRegex(ValueError, "remote path"):
                Adapter("synthetic", self.config, self.root / "elsewhere", self.runner)
            guard.assert_called_once()

    def test_libreoffice_end_to_end_reads_languages_after_timed_configure(self):
        self.config["projects"] = {"libreoffice": {"downloads": str(self.root / "downloads")}}
        adapter = Adapter("libreoffice", self.config, self.root / "libreoffice", self.runner)
        work = self.root / "libreoffice" / "candidate-j24"
        source, build = work / "source", work / "build"
        source.mkdir(parents=True)
        build.mkdir()
        state = dict(work=work, source=source, build=build, cwd=build, env=adapter.environment(),
                     variant="candidate", jobs=24, pending=[])
        adapter.transition(state, "end-to-end")
        commands = adapter.commands(state, "candidate", 24, "end-to-end")
        configure = next(commands)
        self.assertTrue(configure[0].endswith("/source/configure"))
        (build / "config_host_lang.mk").write_text("ALL_LANGS=en-US de\n")
        bootstrap = next(commands)
        self.assertIn("bootstrap", bootstrap)
        self.assertIn("ALL_LANGS=en-US de", bootstrap)
        final = next(commands)
        self.assertEqual(final[:3], ["/tools/omktr", "build", "--graph_optimizations=aggressive"])
        self.assertEqual(final[-1], "build")
        with self.assertRaises(StopIteration):
            next(commands)

    def test_libreoffice_artifacts_cover_libraries_and_symlinks(self):
        adapter = Adapter("libreoffice", self.config, self.root / "libreoffice", self.runner)
        installed = self.root / "build/instdir/program"
        installed.mkdir(parents=True)
        (installed / "soffice.bin").write_text("binary")
        (installed / "libswlo.so").write_text("library")
        products = adapter.artifacts(dict(build=self.root / "build"))
        self.assertIn("instdir/program/libswlo.so", products)

    def test_libreoffice_recursive_uses_upstream_wrapper_for_both_tools(self):
        adapter = Adapter("libreoffice", self.config, self.root / "libreoffice", self.runner)
        source, build = self.root / "source", self.root / "build"
        source.mkdir()
        build.mkdir()
        (source / "Makefile.gbuild").write_text("build:\n\t@echo application\n")
        (build / "Makefile").write_text(
            "build:\n\t$(MAKE) -rs -f $(SRCDIR)/Makefile.gbuild build\n")
        original = (inventory(source), inventory(build))
        commands = {}
        for variant, tool in (("baseline", "/tools/gmake"), ("candidate", "/tools/omktr")):
            state = dict(work=self.root, source=source, build=build, cwd=build,
                         env=adapter.environment(), variant=variant, jobs=24,
                         all_langs="en-US de", pending=[["pending-preparation"]])
            commands[variant] = adapter.commands(state, variant, 24, "recursive")
            prefix = [tool] if variant == "baseline" else [tool, "build", "--graph_optimizations=aggressive"]
            self.assertEqual(commands[variant], [["pending-preparation"],
                             [*prefix, "-j24", "-rs", "-f", str(build / "Makefile"),
                              "MAKE=" + tool, "ALL_LANGS=en-US de", "build"]])
            # Other scenarios retain the direct gbuild entry point.
            ordinary = adapter.commands(state, variant, 24, "warm-noop")[-1]
            self.assertEqual(ordinary[ordinary.index("-f") + 1], str(source / "Makefile.gbuild"))
        self.assertEqual((inventory(source), inventory(build)), original)
        self.assertEqual(self.calls, [])
        self.assertNotIn("recursive", adapter.capabilities()["inapplicable"])

    def test_libreoffice_recursive_requires_generated_wrapper_without_fallback(self):
        adapter = Adapter("libreoffice", self.config, self.root / "libreoffice", self.runner)
        build = self.root / "build"
        build.mkdir()
        state = dict(build=build, variant="candidate", jobs=24, all_langs="en-US")
        with self.assertRaisesRegex(AdapterBlocked, "configured top-level Makefile"):
            adapter.commands(state, "candidate", 24, "recursive")
        (build / "other.mk").write_text("build:\n")
        (build / "Makefile").symlink_to("other.mk")
        with self.assertRaisesRegex(AdapterBlocked, "configured top-level Makefile"):
            adapter.commands(state, "candidate", 24, "recursive")
        self.assertEqual(self.calls, [])

    def test_libreoffice_missing_pdf_reader_blocks_semantic_claim(self):
        adapter = Adapter("libreoffice", self.config, self.root / "libreoffice", self.runner)
        with patch("campaign_adapters.importlib.util.find_spec", return_value=None):
            with self.assertRaisesRegex(AdapterBlocked, "pypdf"):
                adapter.libreoffice_smoke({})

    def test_gcc_stage_observer_records_real_sampled_boundaries(self):
        adapter = Adapter("gcc", self.config, self.root / "gcc", self.runner)
        build = self.root / "build"
        build.mkdir()
        state = dict(build=build)
        with adapter.observe(state, "clean"):
            for stage in ("stage1", "stage2", "stage3"):
                (build / "stage_current").write_text(stage)
                time.sleep(0.12)
        receipt = state["stage_timing_receipt"]
        self.assertTrue(receipt["completed"])
        self.assertTrue(receipt["all_three_stages_observed"])
        self.assertEqual([x["stage"] for x in receipt["stage_intervals"]], ["stage1", "stage2", "stage3"])
        self.assertEqual(receipt["sample_interval_seconds"], 0.1)

    def test_gcc_stage_observer_does_not_invent_unseen_stages(self):
        adapter = Adapter("gcc", self.config, self.root / "gcc", self.runner)
        build = self.root / "build"
        build.mkdir()
        (build / "stage_current").write_text("stage3")
        state = dict(build=build)
        with adapter.observe(state, "warm-noop"):
            pass
        self.assertFalse(state["stage_observation"]["all_three_stages_observed"])
        self.assertNotIn("stage_timing_receipt", state)

    def test_gcc_rejects_partial_and_lean_bootstraps(self):
        adapter = Adapter("gcc", self.config, self.root / "gcc", self.runner)
        work = adapter.root / "active-j24"
        build = work / "build"
        build.mkdir(parents=True)
        adapter._write_owner(work, "candidate", 24)
        state = dict(build=build, work=work, cwd=build, layout="sequential-canonical-v1",
                     env=adapter.environment(), jobs=24, variant="candidate")
        with self.assertRaisesRegex(AdapterBlocked, "stage_final"):
            adapter.gcc_bootstrap_verify(state)
        (build / "stage2-lean").touch()
        with self.assertRaisesRegex(RuntimeError, "lean stages"):
            adapter.gcc_bootstrap_verify(state)

    @unittest.skipUnless(os.name == "posix", "serial supervisor uses POSIX process groups")
    def test_generic_boot_supervisor_requires_all_serial_proofs(self):
        def runner(argv, cwd, env, category):
            result = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, timeout=8, check=True)
            return dict(status=result.returncode)
        adapter = Adapter("synthetic", self.config, self.root / "fixture", runner)
        state = dict(cwd=self.root, env=adapter.environment())
        child = [sys.executable, "-c", "import time;print('banner',flush=True);print('login:',flush=True);time.sleep(120)"]
        adapter._supervise_boot(state, child, [["banner"], ["login:"]], 3)
        wrong = [sys.executable, "-c", "print('banner')"]
        with self.assertRaises(subprocess.CalledProcessError):
            adapter._supervise_boot(state, wrong, [["banner"], ["login:"]], 3)

    def test_firmware_missing_emulator_is_not_a_pass(self):
        self.config["projects"] = {"uboot": {"qemu": "/missing/campaign-qemu"}}
        adapter = Adapter("uboot", self.config, self.root / "uboot", self.runner)
        with self.assertRaisesRegex(AdapterBlocked, "qemu-system-aarch64"):
            adapter.image_boot(dict(env=adapter.environment()))
        adapter = Adapter("buildroot", self.config, self.root / "buildroot", self.runner)
        with self.assertRaisesRegex(AdapterBlocked, "host QEMU"):
            adapter.image_boot(dict(build=self.root / "build"))

    def test_header_owners_are_read_from_depfiles_and_kbuild_records(self):
        state = self.seed()
        header = state["source"] / "shared.h"
        (state["build"] / "first.d").write_text(f"first.o: {header} \\\n  {state['source'] / 'first.txt'}\n")
        (state["build"] / ".second.o.cmd").write_text(f"deps_second.o := \\\n  {header} \\\n\nsecond.o: $(deps_second.o)\n")
        owners = self.adapter._header_owners(state, [header])
        self.assertEqual(owners[str(header)], ["first.o", "second.o"])
        self.adapter.transition(state, "header")
        self.assertEqual(state["expected"], ["first.o", "second.o"])
        before = self.adapter.snapshot(state)
        (state["build"] / "first.o").write_text("only one owner rebuilt")
        with self.assertRaisesRegex(RuntimeError, "missed expected"):
            self.adapter.verify(state, before, "header")

    def test_buildroot_uses_package_rebuild_before_image_regeneration(self):
        adapter = Adapter("buildroot", self.config, self.root / "buildroot", self.runner)
        source, build = self.root / "source", self.root / "build"
        source.mkdir()
        build.mkdir()
        (build / ".config").write_text('BR2_LINUX_KERNEL_CUSTOM_VERSION_VALUE="6.18.7"\n')
        package = build / "build/linux-6.18.7"
        (package / "init").mkdir(parents=True)
        (package / "init/main.c").write_text("int main(void) { return 0; }\n")
        state = dict(source=source, build=build, work=self.root / "buildroot/candidate-j24",
                     cwd=build, env=adapter.environment(), variant="candidate", jobs=24)
        adapter.transition(state, "source")
        self.assertIn("Openmktr campaign mutation", (package / "init/main.c").read_text())
        commands = adapter.commands(state, "candidate", 24, "source")
        self.assertEqual([command[-1] for command in commands], ["linux-rebuild", "all"])
        self.assertEqual(state["expected"], ["build/linux-6.18.7/init/main.o"])
        self.assertIn("init/main.c", state["package_mutations"])

    def test_buildroot_configuration_uses_public_olddefconfig(self):
        adapter = Adapter("buildroot", self.config, self.root / "buildroot", self.runner)
        source, build = self.root / "source", self.root / "build"
        source.mkdir()
        build.mkdir()
        (build / ".config").write_text('BR2_TARGET_GENERIC_HOSTNAME="buildroot"\n')
        state = dict(source=source, build=build, work=self.root / "buildroot/candidate-j24",
                     cwd=build, env=adapter.environment(), variant="candidate", jobs=24)
        adapter.transition(state, "configuration")
        commands = adapter.commands(state, "candidate", 24, "configuration")
        self.assertEqual(commands[0][-1], "olddefconfig")
        self.assertIn('BR2_TARGET_GENERIC_HOSTNAME="campaign"', (build / ".config").read_text())
        self.assertIn("BR2_DL_DIR=" + str(adapter.root / "downloads"), commands[0])
        self.assertNotIn("BR2_DL_DIR=" + str(source / "dl"), commands[0])

    @unittest.skipUnless(os.name == "posix", "owned process groups require POSIX")
    def test_bounded_program_shares_helpers_owned_group(self):
        output = []

        def runner(argv, cwd, env, category):
            child = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, timeout=8, check=True)
            output.append(json.loads(child.stdout))
            return dict(status=0)
        adapter = Adapter("synthetic", self.config, self.root / "fixture", runner)
        state = dict(cwd=self.root, env=adapter.environment())
        adapter._bounded_run(state, [sys.executable, "-c",
                                    "import json,os;print(json.dumps([os.getpgrp(),os.getppid()]))"], 2)
        self.assertEqual(output[0][0], output[0][1])

    @unittest.skipUnless(os.name == "posix", "owned process groups require POSIX")
    def test_outer_group_cancellation_reaches_bounded_program(self):
        pidfile = self.root / "child.pid"

        def runner(argv, cwd, env, category):
            parent = subprocess.Popen(argv, cwd=cwd, env=env, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, start_new_session=True)
            try:
                deadline = time.monotonic() + 3
                while not pidfile.exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertTrue(pidfile.exists())
                child_pid = int(pidfile.read_text())
                os.killpg(parent.pid, signal.SIGKILL)
                parent.communicate(timeout=3)
                status = Path("/proc", str(child_pid), "status")
                def observed_status():
                    try:
                        return status.read_text()
                    except FileNotFoundError:
                        return None
                deadline = time.monotonic() + 1
                observation = observed_status()
                while observation and "State:\tZ" not in observation and time.monotonic() < deadline:
                    time.sleep(0.01)
                    observation = observed_status()
                self.assertTrue(observation is None or "State:\tZ" in observation)
            finally:
                try:
                    os.killpg(parent.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                parent.communicate(timeout=3)
            return dict(status=0)
        adapter = Adapter("synthetic", self.config, self.root / "fixture", runner)
        state = dict(cwd=self.root, env=adapter.environment())
        script = "import os,time;from pathlib import Path;Path(" + repr(str(pidfile)) + ").write_text(str(os.getpid()));time.sleep(120)"
        adapter._bounded_run(state, [sys.executable, "-c", script], 90)

    def seed_variant(self, variant):
        state = self.adapter.prepare(variant, 8)
        self.build_fixture(state)
        (state["build"] / "private-cache").write_text(variant)
        self.adapter.verify(state, {}, "clean")
        self.adapter.checkpoint(state)
        return state

    def test_both_variants_use_exact_same_paths_and_switch_preserves_inodes(self):
        baseline = self.seed_variant("baseline")
        baseline_inode = (baseline["build"] / "first.o").stat().st_ino
        candidate = self.seed_variant("candidate")
        candidate_inode = (candidate["build"] / "first.o").stat().st_ino
        for field in ("work", "source", "build", "cwd"):
            self.assertEqual(baseline[field], candidate[field])
        self.assertEqual(self.adapter.snapshot(baseline)["first.o"][0],
                         (baseline["build"] / "first.o").stat().st_mtime_ns)
        self.assertEqual((baseline["build"] / "first.o").stat().st_ino, baseline_inode)
        self.assertEqual((baseline["build"] / "private-cache").read_text(), "baseline")
        self.adapter.snapshot(candidate)
        self.assertEqual((candidate["build"] / "first.o").stat().st_ino, candidate_inode)
        self.assertEqual((candidate["build"] / "private-cache").read_text(), "candidate")

    def test_load_activates_the_requested_complete_checkpoint(self):
        self.seed_variant("baseline")
        self.seed_variant("candidate")
        resumed = Adapter("synthetic", self.config, self.adapter.root, self.runner)
        loaded = resumed.load("baseline", 8)
        self.assertEqual((loaded["build"] / "private-cache").read_text(), "baseline")
        resumed.restore(loaded)
        self.assertEqual((loaded["build"] / "private-cache").read_text(), "baseline")

    def test_interrupted_activation_recovers_without_discarding_either_variant(self):
        self.seed_variant("baseline")
        candidate = self.seed_variant("candidate")
        marker = self.adapter.root / "activation-j8.json"
        marker.write_text(json.dumps({"from": "candidate", "to": "baseline"}))
        candidate["work"].rename(self.adapter.root / "candidate-j8")
        baseline = self.adapter.load("baseline", 8)
        self.assertEqual((baseline["build"] / "private-cache").read_text(), "baseline")
        candidate = self.adapter.load("candidate", 8)
        self.assertEqual((candidate["build"] / "private-cache").read_text(), "candidate")
        self.assertFalse(marker.exists())

    def test_activation_refuses_ambiguous_duplicate_workspaces(self):
        baseline = self.seed_variant("baseline")
        candidate = self.seed_variant("candidate")
        shutil.copytree(candidate["work"], self.adapter.root / "candidate-j8", symlinks=True)
        with self.assertRaisesRegex(AdapterBlocked, "Both active and parked"):
            self.adapter.restore(baseline)
        self.assertTrue((self.adapter.root / "baseline-j8/checkpoint").is_dir())

    def test_canonical_variants_reuse_the_same_exact_gnu_oracle_receipt(self):
        self.enable_oracle()
        baseline = self.seed_variant("baseline")
        receipt = self.adapter.oracle(baseline, "warm-noop")
        candidate = self.seed_variant("candidate")
        self.assertEqual(self.adapter.oracle(candidate, "missing"), receipt)
        self.assertEqual(len([call for call in self.calls if call[3] == "oracle-build"]), 1)
        self.assertEqual(json.loads((candidate["work"] / "campaign-owner.json").read_text())["variant"], "candidate")

    def test_candidate_oracle_preserves_both_workspace_owners_and_original_inodes(self):
        self.enable_oracle()
        baseline = self.seed_variant("baseline")
        baseline_inode = (baseline["build"] / "first.o").stat().st_ino
        candidate = self.seed_variant("candidate")
        candidate_inode = (candidate["build"] / "first.o").stat().st_ino
        self.assertTrue(self.adapter.oracle(candidate, "source")["passed"])
        self.assertEqual((candidate["build"] / "private-cache").read_text(), "candidate")
        self.assertEqual((candidate["build"] / "first.o").stat().st_ino, candidate_inode)
        parked = self.adapter.root / "baseline-j8/build"
        self.assertEqual((parked / "private-cache").read_text(), "baseline")
        self.assertEqual((parked / "first.o").stat().st_ino, baseline_inode)
        self.assertEqual(json.loads((candidate["work"] / "campaign-owner.json").read_text())["variant"], "candidate")
        self.assertEqual(len([call for call in self.calls if call[3] == "oracle-build"]), 1)

    def test_partial_checkpoint_cannot_replace_intact_active_work(self):
        state = self.adapter.prepare("candidate", 8)
        self.build_fixture(state)
        inode = (state["build"] / "first.o").stat().st_ino
        checkpoint = state["work"] / "checkpoint"
        checkpoint.mkdir()
        shutil.copytree(state["source"], checkpoint / "source")
        with self.assertRaisesRegex(AdapterBlocked, "No completed checkpoint"):
            self.adapter.load("candidate", 8)
        with self.assertRaisesRegex(AdapterBlocked, "No completed checkpoint"):
            self.adapter.restore(state)
        self.assertEqual((state["build"] / "first.o").stat().st_ino, inode)

    def test_checkpoint_identity_and_both_trees_are_validated_before_restore(self):
        state = self.seed()
        inode = (state["build"] / "first.o").stat().st_ino
        shutil.rmtree(state["checkpoint"] / "build")
        with self.assertRaisesRegex(AdapterBlocked, "missing a whole workspace tree"):
            self.adapter.restore(state)
        self.assertEqual((state["build"] / "first.o").stat().st_ino, inode)

    def test_corrupt_cached_oracle_artifact_claim_is_rejected(self):
        self.enable_oracle()
        state = self.seed()
        receipt = self.adapter.oracle(state, "source")
        path = self.adapter.root / "oracle-receipts" / (receipt["identity_sha256"] + ".json")
        corrupt = {**receipt, "artifacts": {"result": "different"}}
        path.write_text(json.dumps(corrupt))
        with self.assertRaisesRegex(AdapterBlocked, "receipt is incomplete or corrupt"):
            self.adapter.oracle(state, "missing")

    def test_gcc_final_active_compiler_must_be_the_verified_third_stage(self):
        adapter = Adapter("gcc", self.config, self.root / "gcc", self.runner)
        work = adapter.root / "active-j24"
        build = work / "build"
        build.mkdir(parents=True)
        adapter._write_owner(work, "candidate", 24)
        (build / "stage_final").write_text("stage3\n")
        for stage in ("stage1", "stage2", "stage3"):
            folder = build / (stage + "-gcc")
            folder.mkdir()
            (folder / "proof.o").write_text("object")
            for name in ("xgcc", "xg++", "cc1", "cc1plus"):
                (folder / name).write_text(stage + name)
        (build / "gcc").mkdir()
        for name in ("xgcc", "xg++"):
            shutil.copyfile(build / "stage3-gcc" / name, build / "gcc" / name)
        (build / "gcc/cc1").write_text("wrong-stage-c")
        (build / "gcc/cc1plus").write_text("wrong-stage-c++")
        timing = dict(completed=True, ordered_three_stages_observed=True, scenario="clean")
        state = dict(build=build, work=work, cwd=build, layout="sequential-canonical-v1",
                     env=adapter.environment(), jobs=24, variant="candidate",
                     stage_observation=timing, stage_timing_receipt=timing)
        stages = {"stage3": {name + "_sha256": hashlib.sha256((build / "stage3-gcc" / name).read_bytes()).hexdigest()
                             for name in ("xgcc", "xg++", "cc1", "cc1plus")}}
        with patch.object(adapter, "_gcc_comparison", return_value=(stages, {}, work)), \
                self.assertRaisesRegex(RuntimeError, "does not match the verified third stage"):
            adapter.gcc_bootstrap_verify(state, "clean")


if __name__ == "__main__":
    unittest.main()

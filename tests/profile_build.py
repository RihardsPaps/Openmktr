#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""GNU-free graph-generation checks; no Openmktr build or PGO training."""

import importlib.util
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("gen_profile_build", ROOT / "tools/gen_profile_build.py")
profile_build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(profile_build)
TEMPLATE = (ROOT / "build.ninja").read_text(encoding="utf-8")
TOOLS = {"fixture": "no compiler invocation"}


class ProfileBuildTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="omktr-profile-build-")
        self.addCleanup(self.temporary.cleanup)
        # Spaces, shell syntax and dollars must survive Ninja/shell quoting.
        self.root = Path(self.temporary.name) / "source $tree's space"
        self.root.mkdir()
        (self.root / "build.ninja").write_text(TEMPLATE, encoding="utf-8")
        for _, inputs in profile_build.validate_template(TEMPLATE).values():
            for name in inputs:
                if not name.startswith("out/"):
                    target = self.root / name
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_text("// fixture\n", encoding="utf-8")
        (self.root / "src/header.h").write_text("// fixture header\n", encoding="utf-8")
        self.profile = Path(self.temporary.name) / "sample $profile's data.profdata"
        self.profile.write_bytes(b"profile fixture; graph tests do not consume it")
        self.raw = Path(self.temporary.name) / "raw $profile's directory"

    def generate(self, mode="baseline", **kwargs):
        return profile_build.generate(self.root, mode, toolchain=TOOLS,
                                      revision="fixture-revision", **kwargs)

    def ninja(self, mode, *args):
        completed = subprocess.run(
            ["ninja", "-f", f"out/profile/{mode}/build.ninja", "-t", *args],
            cwd=self.root, text=True, capture_output=True, check=False)
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        return completed.stdout

    def test_every_mode_isolates_all_outputs_and_ninja_state(self):
        original = (self.root / "build.ninja").read_bytes()
        all_outputs = set()
        for mode, options in [("baseline", {}), ("instrumented", {"profile_dir": self.raw}),
                              ("use", {"profile_data": self.profile})]:
            with self.subTest(mode=mode):
                metadata = self.generate(mode, **options)
                graph = (self.root / f"out/profile/{mode}/build.ninja").read_text()
                outputs = {line[6:].split(": ", 1)[0] for line in graph.splitlines()
                           if line.startswith("build ")}
                self.assertTrue(all(p.startswith(f"out/profile/{mode}") for p in outputs))
                self.assertFalse(outputs & all_outputs)
                all_outputs |= outputs
                self.assertIn(f"builddir = out/profile/{mode}\n", graph)
                self.assertIn(f"default out/profile/{mode}/omktr\n", graph)
                self.assertIn(f"out/profile/{mode}/version_generated.cc", outputs)
                self.assertIn(f"out/profile/{mode}/version_generated.o", outputs)
                self.assertIn(f"out/profile/{mode}/session_test", outputs)
                self.assertEqual(metadata["binary"], f"out/profile/{mode}/omktr")
                parsed = self.ninja(mode, "targets", "all")
                self.assertEqual({line.split(": ", 1)[0] for line in parsed.splitlines()}, outputs)
                self.assertEqual(sum(" || " in line for line in graph.splitlines()),
                                 sum(" || " in line for line in TEMPLATE.splitlines()))
        self.assertEqual((self.root / "build.ninja").read_bytes(), original)
        self.assertFalse((self.root / "omktr").exists())
        self.assertFalse((self.root / ".ninja_log").exists())

    def test_compile_and_link_flags_and_profile_quoting(self):
        for mode, options in [("baseline", {}), ("instrumented", {"profile_dir": self.raw}),
                              ("use", {"profile_data": self.profile})]:
            with self.subTest(mode=mode):
                metadata = self.generate(mode, **options)
                commands = self.ninja(mode, "commands", metadata["binary"]).splitlines()
                compiler_commands = [shlex.split(c) for c in commands if c.startswith("clang++ ")]
                self.assertGreater(len(compiler_commands), 2)
                for command in compiler_commands:
                    expected = profile_build.COMPILE_FLAGS if "-c" in command else profile_build.LINK_FLAGS
                    self.assertEqual(command[1:1 + len(shlex.split(expected))], shlex.split(expected))
                    extras = [x for x in command if x.startswith("-fprofile-")]
                    self.assertEqual(extras, metadata["extra_compile_and_link_flags"])
                    if mode == "use":
                        # The implicit profile prerequisite is not a compiler source input.
                        self.assertNotIn(metadata["profile"]["snapshot"], command)
                version = [c for c in commands if "tools/gen_version.py" in c]
                self.assertEqual(len(version), 1)
                self.assertIn("OMKTR_SOURCE_REVISION=fixture-revision", version[0])
                self.assertIn(f"out/profile/{mode}/version_generated.cc", version[0])

    def test_runtime_selection_and_overrides(self):
        compiler = self.root / "clang++"
        compiler.write_text(
            '#!/bin/sh\n'
            'case "$*" in\n'
            '  *" -o /dev/null") exit "$PROBE_STATUS" ;;\n'
            '  *) printf "%s\\n" "$@" ;;\n'
            'esac\n')
        compiler.chmod(0o755)
        for graph, status, static in [("build.ninja", 0, True), ("build.ninja", 1, False),
                                      ("dynamic.ninja", 0, False), ("local.ninja", 1, True)]:
            with self.subTest(graph=graph, probe=status):
                if graph != "build.ninja":
                    shutil.copy(ROOT / graph, self.root)
                command = subprocess.check_output(
                    ["ninja", "-f", graph, "-t", "commands", "omktr"],
                    cwd=self.root, text=True).splitlines()[-1]
                env = dict(os.environ, PROBE_STATUS=str(status),
                           PATH=str(self.root) + os.pathsep + os.environ["PATH"])
                args = subprocess.check_output(
                    ["sh", "-c", command], cwd=self.root, env=env, text=True).splitlines()
                self.assertIn("-stdlib=libc++", args)
                self.assertEqual("-static-libstdc++" in args, static)

    def test_profile_use_snapshots_input_and_detects_changed_reuse(self):
        metadata = self.generate("use", profile_data=self.profile)
        snapshot = Path(metadata["profile"]["snapshot"])
        self.assertEqual(snapshot.read_bytes(), self.profile.read_bytes())
        original = snapshot.read_bytes()
        self.generate("use", profile_data=self.profile)  # Identical rerun is harmless.
        self.profile.write_bytes(b"changed original")
        with self.assertRaisesRegex(profile_build.ProfileBuildError, "configuration already exists"):
            self.generate("use", profile_data=self.profile)
        self.assertEqual(snapshot.read_bytes(), original)

    def test_source_and_profile_provenance_is_content_based(self):
        metadata = self.generate("use", profile_data=self.profile)
        self.assertIn("src/header.h", metadata["source_inputs"])
        self.assertIn("tools/gen_version.py", metadata["source_inputs"])
        test_source = "tests/capsule_atom_store_test.cc"
        self.assertEqual(metadata["source_inputs"][test_source],
                         profile_build.digest((self.root / test_source).read_bytes()))
        self.assertEqual(metadata["profile"]["sha256"], profile_build.digest(self.profile.read_bytes()))
        graph = self.root / "out/profile/use/build.ninja"
        self.assertEqual(metadata["graph_sha256"], profile_build.digest(graph.read_bytes()))
        self.assertEqual(json.loads(graph.with_name("build.json").read_text()), metadata)
        (self.root / "src/header.h").write_text("// changed\n")
        with self.assertRaisesRegex(profile_build.ProfileBuildError, "configuration already exists"):
            self.generate("use", profile_data=self.profile)

    def test_template_provenance_hashes_original_crlf_bytes(self):
        original = TEMPLATE.replace("\n", "\r\n").encode()
        (self.root / "build.ninja").write_bytes(original)
        metadata = self.generate()
        self.assertEqual(metadata["source_inputs"]["build.ninja"], profile_build.digest(original))
        self.ninja("baseline", "targets", "all")

    def test_unsupported_template_changes_fail_before_writing(self):
        mutations = [TEMPLATE.replace("-O2", "-O3"), TEMPLATE.replace("-flto=thin", ""),
                     TEMPLATE.replace("command = mkdir -p $out", "command = other $out"),
                     TEMPLATE.replace("|| out", "|| elsewhere", 1),
                     TEMPLATE.replace("default omktr", "default tests"),
                     TEMPLATE + "include another.ninja\n", TEMPLATE + "build stray: link out/main.o\n",
                     TEMPLATE + "build out/main.o: cxx src/main.cc || out\n",
                     TEMPLATE.replace("  deps = gcc", "  deps = msvc"),
                     TEMPLATE.replace("build out/version_generated.cc:", "build src/version_generated.cc:"),
                     TEMPLATE.replace("build out/main.o:", "build src/main.o:"),
                     TEMPLATE.replace("src/main.cc", "tests/main.cc"),
                     TEMPLATE.replace("tests/capsule_atom_store_test.cc", "tests/../src/main.cc"),
                     TEMPLATE.replace("rule link", "rule link2")]
        for source in mutations:
            with self.subTest(source=source[-80:]):
                (self.root / "build.ninja").write_text(source)
                with self.assertRaises(profile_build.ProfileBuildError):
                    self.generate()
                self.assertFalse((self.root / "out").exists())

    def test_profile_and_output_arguments_are_explicit_and_safe(self):
        cases = [("instrumented", {}), ("use", {}),
                 ("baseline", {"profile_dir": self.raw}),
                 ("baseline", {"profile_data": self.profile}),
                 ("instrumented", {"profile_dir": "relative"}),
                 ("use", {"profile_data": "relative"}),
                 ("use", {"profile_data": self.root / "missing"}),
                 ("baseline", {"output_root": "out"}),
                 ("baseline", {"output_root": "out/../../escape"}),
                 ("baseline", {"output_root": str(self.root / "elsewhere")})]
        for mode, options in cases:
            with self.subTest(mode=mode, options=options):
                with self.assertRaises(profile_build.ProfileBuildError):
                    self.generate(mode, **options)
                self.assertFalse((self.root / "out").exists())

    def test_symlinked_output_cannot_escape(self):
        elsewhere = Path(self.temporary.name) / "elsewhere"
        elsewhere.mkdir()
        (self.root / "out").symlink_to(elsewhere, target_is_directory=True)
        with self.assertRaisesRegex(profile_build.ProfileBuildError, "escapes"):
            self.generate()
        self.assertEqual(list(elsewhere.iterdir()), [])

    def test_missing_source_is_rejected_without_output(self):
        (self.root / "src/main.cc").unlink()
        with self.assertRaisesRegex(profile_build.ProfileBuildError, "source input missing"):
            self.generate()
        self.assertFalse((self.root / "out").exists())

    def test_resolved_profile_paths_reject_control_characters(self):
        parent = Path(self.temporary.name)
        for name in ("newline\n", "return\r", "tab\t", "delete\x7f"):
            with self.subTest(name=name):
                target = parent / name
                target.mkdir()
                link = parent / "clean-link"
                link.symlink_to(target, target_is_directory=True)
                try:
                    with self.assertRaisesRegex(profile_build.ProfileBuildError, "invalid resolved"):
                        self.generate("instrumented", profile_dir=link)
                    data = target / "input.profdata"
                    data.write_bytes(b"fixture")
                    with self.assertRaisesRegex(profile_build.ProfileBuildError, "invalid resolved"):
                        self.generate("use", profile_data=link / "input.profdata")
                finally:
                    link.unlink()
                self.assertFalse((self.root / "out").exists())

    def test_profile_directory_is_literal_not_a_runtime_pattern(self):
        parent = Path(self.temporary.name)
        raw = parent / "raw-%p"
        raw.mkdir()
        link = parent / "clean-link"
        link.symlink_to(raw, target_is_directory=True)
        for path in (raw, link):
            with self.subTest(path=path):
                with self.assertRaisesRegex(profile_build.ProfileBuildError, "pattern modifiers"):
                    self.generate("instrumented", profile_dir=path)
                self.assertFalse((self.root / "out").exists())

    def test_resolved_source_root_rejects_control_characters(self):
        renamed = self.root.with_name("bad\nroot")
        self.root.rename(renamed)
        self.root.symlink_to(renamed, target_is_directory=True)
        for root in (self.root, renamed):
            with self.subTest(root=root):
                with self.assertRaisesRegex(profile_build.ProfileBuildError, "invalid source root"):
                    profile_build.generate(root, "baseline", toolchain=TOOLS)
                self.assertFalse((renamed / "out").exists())

    def test_internal_output_symlink_rejects_control_characters(self):
        bad = self.root / "out" / "bad\nname"
        bad.mkdir(parents=True)
        (self.root / "out/alias").symlink_to(bad, target_is_directory=True)
        with self.assertRaisesRegex(profile_build.ProfileBuildError, "invalid resolved output"):
            self.generate("use", output_root="out/alias", profile_data=self.profile)
        self.assertEqual(list(bad.iterdir()), [])

    def test_mixed_llvm_releases_are_rejected(self):
        versions = ["clang version 22.1.8", "LLVM version 21.1.0", "LLD 22.1.8", "1.13.2"]
        with mock.patch.object(profile_build.shutil, "which", return_value="/tools/llvm"), \
             mock.patch.object(profile_build.subprocess, "run", side_effect=[
                 subprocess.CompletedProcess([], 0, v, "") for v in versions]):
            with self.assertRaisesRegex(profile_build.ProfileBuildError, "releases differ"):
                profile_build.toolchain_identity()

    def test_missing_llvm_tool_is_reported(self):
        with mock.patch.object(profile_build.shutil, "which", return_value=None):
            with self.assertRaisesRegex(profile_build.ProfileBuildError, "required tool missing"):
                profile_build.toolchain_identity()


if __name__ == "__main__":
    if not shutil.which("ninja"):
        raise SystemExit("profile build checks require Ninja; no compiler or GNU Make is used")
    unittest.main()

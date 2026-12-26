#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Generation-pinned guards: real invalidation and unchanged-command coverage."""
import os
from pathlib import Path
import shutil
import shlex
import struct
import subprocess
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


@unittest.skipUnless(os.name == "posix" and Path("/proc").is_dir(), "requires Linux sealed contexts")
class PinnedRecipes(unittest.TestCase):
    @staticmethod
    def fields(data):
        values = []
        while data:
            length, = struct.unpack_from("<Q", data)
            values.append(data[8:8 + length])
            data = data[8 + length:]
        return values

    @staticmethod
    def field(value):
        value = value.encode() if isinstance(value, str) else value
        return struct.pack("<Q", len(value)) + value

    def binary_identity(self):
        stat = BINARY.stat()
        return ":".join(map(str, [stat.st_dev, stat.st_ino, stat.st_mode, stat.st_size,
                                  stat.st_mtime_ns // 10**9, stat.st_mtime_ns % 10**9,
                                  stat.st_ctime_ns // 10**9, stat.st_ctime_ns % 10**9]))

    def snapshot(self, records, version=2, binary=None):
        header = self.field(f"runtime-context-snapshot-v{version}") + self.field(
            binary or self.binary_identity())
        data = b"".join(b"".join(self.field(value) for value in row) for row in records)
        if version == 1:
            return header + data
        index = b""
        offset = 0
        for row in records:
            length = sum(8 + len(value) for value in row)
            index += struct.pack("<QQ", offset, length)
            offset += length
        return header + struct.pack("<Q", len(records)) + index + data

    def snapshot_recipe(self):
        graph = (self.root / ".openmktr/ninja/build.ninja").resolve()
        outer = self.fields((graph.parent / ".kati_dispatch-build.pinned.ninja").read_bytes())
        records = self.fields(outer[2])
        self.assertEqual(records[0], b"pinned-recipes-v2")
        words = shlex.split(self.command().splitlines()[-1])
        position = next(i for i, word in enumerate(words)
                        if word.startswith("--internal-run-") and "recipe" in word)
        return tuple(records[1:4]), words[position:position + 6]

    def invoke_snapshot(self, payload, arguments, sealed=True):
        import fcntl
        descriptor = os.memfd_create("index-test", os.MFD_ALLOW_SEALING)
        try:
            os.write(descriptor, payload)
            if sealed:
                seals = fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL
                fcntl.fcntl(descriptor, fcntl.F_ADD_SEALS, seals)
            return subprocess.run([str(BINARY), *arguments], cwd=self.root,
                                  env=dict(self.env, KATI_RUNTIME_CONTEXT_FD=str(descriptor),
                                           KATI_NINJA_RECURSION_STATE=str(self.root / "manual-admission")),
                                  pass_fds=(descriptor,), text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, timeout=10)
        finally:
            os.close(descriptor)

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="pinned-recipes-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.env = dict(os.environ, LC_ALL="C", TZ="UTC")
        for name in list(self.env):
            if name.startswith(("KATI_", "OMKTR_")) or name in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL"):
                self.env.pop(name)
        (self.root / "input").write_text("first")
        for index in range(10):
            (self.root / f"header{index}").write_text("header")
        self.write_makefile()

    def write_makefile(self, body=None):
        dependencies = " ".join(f"header{i}" for i in range(10))
        body = body or "cp input output"
        self.source = ("MODE = CMD\nCMD = " + body +
                       '; printf "output: ' + dependencies + '\\n" > output.d\n'
                       "all: output\n-include output.d\noutput: input\n\t@$($(MODE))\n")
        (self.root / "Makefile").write_text(self.source)

    def run_tool(self, *args, **kwargs):
        result = subprocess.run([str(BINARY), *args], cwd=self.root,
                                env=kwargs.pop("env", self.env), text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=20, **kwargs)
        self.assertEqual(result.returncode, 0, result.stdout)
        return result.stdout

    def build(self, **kwargs):
        return self.run_tool("--ninja", "--internal-enable-graph-optimization=pinned_recipes", "-j4", "all", **kwargs)

    def command(self, graph=None):
        graph = graph or str((self.root / ".openmktr/ninja/build.ninja").resolve().parent /
                             "build.pinned.ninja")
        return subprocess.check_output(["ninja", "-f", graph, "-t", "commands", "output"],
                                       cwd=self.root, text=True)

    def test_discovered_dependencies_keep_command_and_validate_later_edits(self):
        self.build()
        before = self.command()
        record, _ = self.snapshot_recipe()
        fields = self.fields(record[2])
        self.assertNotIn(b"--internal-low-resolution-", fields[3])
        self.assertEqual(self.fields(fields[6]),
                         [b"--internal-low-resolution-up-to-date", b"output", b"1", b"0", b"input"])
        stamp = (self.root / "output").stat().st_mtime_ns
        output = self.build()
        record, _ = self.snapshot_recipe()
        fields = self.fields(record[2])
        self.assertNotIn(b"--internal-low-resolution-", fields[3])
        self.assertEqual(self.fields(fields[6])[:3],
                         [b"--internal-low-resolution-manifest-current", b"output", b"0"])
        self.assertIn("@omktr-pinned-recipe", before)
        self.assertEqual(self.command(), before)
        self.assertIn("no work to do", output)
        self.assertEqual((self.root / "output").stat().st_mtime_ns, stamp)
        time.sleep(.02)
        (self.root / "header9").write_text("changed")
        self.build()
        self.assertGreater((self.root / "output").stat().st_mtime_ns, stamp)
        (self.root / "input").write_text("second")
        self.build()
        self.assertEqual((self.root / "output").read_text(), "second")

    def test_adopt_prebuilt_without_normal_inputs_and_recheck_recipe(self):
        output = self.root / "output"
        output.write_text("existing")
        for flags in ([], ["--internal-enable-graph-optimization=pinned_recipes"]):
            with self.subTest(flags=flags):
                (self.root / "Makefile").write_text(
                    "all: output\noutput: | input\n\t@printf new > output\n")
                self.run_tool("--ninja", "--adopt-current", *flags, "all")
                self.assertEqual(output.read_text(), "existing")
                raw = self.command(".openmktr/ninja/build.ninja")
                self.assertIn("--internal-low-resolution-up-to-date", raw)
                (self.root / "Makefile").write_text(
                    "all: output\noutput: | input\n\t@printf changed > output\n")
                self.run_tool("--ninja", "--adopt-current", *flags, "all")
                self.assertEqual(output.read_text(), "changed")
                shutil.rmtree(self.root / ".openmktr")
                output.write_text("existing")

    def test_recipe_changes_and_missing_outputs_still_rebuild(self):
        self.build()
        self.build()
        before = self.command()
        self.write_makefile("printf replacement > output")
        self.build()
        self.assertNotEqual(self.command(), before)
        self.assertEqual((self.root / "output").read_text(), "replacement")
        (self.root / "output").unlink()
        self.build()
        self.assertEqual((self.root / "output").read_text(), "replacement")

    def test_environment_and_automatic_variables_remain_observable(self):
        self.write_makefile("printf '%s' '$(VALUE):$^' > output")
        self.build(env=dict(self.env, VALUE="one"))
        self.build(env=dict(self.env, VALUE="one"))
        self.assertIn("header9", (self.root / "output").read_text())
        self.build(env=dict(self.env, VALUE="two"))
        self.assertTrue((self.root / "output").read_text().startswith("two:"))

    def test_unexported_include_bindings_invalidate_without_newer_inputs(self):
        config = self.root / "config.mk"
        config.write_text("VALUE := one\n")
        self.write_makefile("printf '%s' '$(VALUE)' > output")
        with (self.root / "Makefile").open("a") as out:
            out.write("include config.mk\n")
        self.build()
        self.build()
        self.assertEqual((self.root / "output").read_text(), "one")
        before = self.command()
        stamp = config.stat()
        config.write_text("VALUE := two\n")
        os.utime(config, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.build()
        self.assertNotEqual(self.command(), before)
        self.assertEqual((self.root / "output").read_text(), "two")

    def test_legacy_graph_keeps_raw_execution(self):
        self.run_tool("--emit-ninja=.", "--internal-enable-graph-optimization=pinned_recipes", "all")
        self.assertNotIn("@omktr-pinned-recipe", self.command("build.ninja"))
        for _ in range(2):
            result = subprocess.run(["ninja", "all"], cwd=self.root, env=self.env,
                                    text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual((self.root / "output").read_text(), "first")

    def test_public_build_graph_supports_raw_execution_without_snapshot(self):
        self.build()
        self.assertNotIn("@omktr-pinned-recipe", self.command(".openmktr/ninja/build.ninja"))
        (self.root / "output").unlink()
        result = subprocess.run(["ninja", "-f", ".openmktr/ninja/build.ninja", "all"],
                                cwd=self.root, env=self.env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual((self.root / "output").read_text(), "first")

    def test_corrupt_dispatch_bundle_is_repaired_or_rejected(self):
        self.build()
        graph = (self.root / ".openmktr/ninja/build.ninja").resolve()
        dispatch = graph.parent / ".kati_dispatch-build.pinned.ninja"
        self.assertTrue(dispatch.is_file())
        self.assertFalse((self.root / ".openmktr/ninja/.kati_dispatch-build.pinned.ninja").exists())
        dispatch.write_bytes(b"broken")
        (self.root / "output").unlink()
        result = subprocess.run([str(BINARY), "--ninja", "--internal-enable-graph-optimization=pinned_recipes", "all"],
                                cwd=self.root, env=self.env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
        if result.returncode == 0:
            self.assertEqual((self.root / "output").read_text(), "first")
        else:
            self.assertFalse((self.root / "output").exists())

    def test_running_generation_keeps_its_recipe_during_publication(self):
        gate = (".PHONY: gate\noutput: gate\ngate:\n"
                "\t@printf started > started; while [ ! -f ready ]; do sleep .01; done\n")
        self.write_makefile("printf old > output")
        (self.root / "Makefile").write_text(self.source + gate)
        process = subprocess.Popen([str(BINARY), "--ninja", "--internal-enable-graph-optimization=pinned_recipes", "all"],
                                   cwd=self.root, env=self.env, text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(lambda: process.kill() if process.poll() is None else None)
        deadline = time.monotonic() + 10
        while not (self.root / "started").exists() and time.monotonic() < deadline:
            time.sleep(.01)
        self.assertTrue((self.root / "started").exists())
        self.assertFalse((self.root / "output").exists())
        for value in ("new1", "new2", "new3"):
            self.write_makefile(f"printf {value} > output")
            (self.root / "Makefile").write_text(self.source + gate)
            self.run_tool("--internal-managed",
                          "--output-dir=.openmktr/ninja", "--internal-enable-graph-optimization=pinned_recipes", "all")
        (self.root / "ready").touch()
        output = process.communicate(timeout=10)[0]
        self.assertEqual(process.returncode, 0, output)
        self.assertEqual((self.root / "output").read_text(), "old")
        self.build()
        self.assertEqual((self.root / "output").read_text(), "new3")

    def test_nested_launcher_releases_inherited_snapshot_descriptor(self):
        import fcntl
        import sys
        descriptor = os.memfd_create("old-parent-snapshot", os.MFD_ALLOW_SEALING)
        os.write(descriptor, b"old snapshot")
        seals = fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL
        fcntl.fcntl(descriptor, fcntl.F_ADD_SEALS, seals)
        inherited = fcntl.fcntl(descriptor, fcntl.F_DUPFD, 64)
        os.close(descriptor)
        self.addCleanup(os.close, inherited)
        helper = self.root / "bin"
        helper.mkdir()
        ninja = helper / "ninja"
        real_ninja = shutil.which("ninja")
        ninja.write_text(f"#!{sys.executable}\nimport os,pathlib,sys\n"
                         "links=[]\nfor p in pathlib.Path('/proc/self/fd').iterdir():\n"
                         " try: links.append(os.readlink(p))\n except OSError: pass\n"
                         "pathlib.Path('snapshot-fds').write_text('\\n'.join(links))\n"
                         f"os.execv({real_ninja!r},[{real_ninja!r},*sys.argv[1:]])\n")
        ninja.chmod(0o755)
        env = dict(self.env, PATH=str(helper) + ":" + self.env["PATH"],
                   KATI_RUNTIME_CONTEXT_FD=str(inherited))
        self.build(env=env, pass_fds=(inherited,))
        self.assertNotIn("old-parent-snapshot", (self.root / "snapshot-fds").read_text())

    def test_emission_effects_run_once_and_public_graph_survives_collection(self):
        with (self.root / "Makefile").open("a") as out:
            out.write("all: tagged\ntagged: .KATI_TAGS = $(if $(shell printf x >> tag-effects),tag,tag)\n"
                      "tagged:\n\t@printf tagged > tagged\n")
        self.build()
        self.assertEqual((self.root / "tag-effects").read_text(), "x")
        saved = self.root / "saved.ninja"
        shutil.copy2(self.root / ".openmktr/ninja/build.ninja", saved)
        old_generation = (self.root / ".openmktr/ninja/build.ninja").resolve().parent
        for index in range(3):
            self.write_makefile(f"printf new{index} > output")
            self.build()
        self.assertFalse(old_generation.exists())
        (self.root / "output").unlink()
        result = subprocess.run(["ninja", "-f", str(saved), "all"], cwd=self.root,
                                env=self.env, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual((self.root / "output").read_text(), "first")

    def test_snapshot_v1_and_v2_select_exact_recipe(self):
        self.build()
        record, arguments = self.snapshot_recipe()
        records = [(b"aaa", b"aaa", b"unused"), record, (b"zzz", b"zzz", b"unused")]
        for version in (1, 2):
            with self.subTest(version=version):
                (self.root / "output").unlink(missing_ok=True)
                result = self.invoke_snapshot(self.snapshot(records, version), arguments)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertEqual((self.root / "output").read_text(), "first")

    def test_snapshot_index_corruption_cannot_execute_another_record(self):
        self.build()
        record, arguments = self.snapshot_recipe()
        records = [(b"aaa", b"aaa", b"unused"), record, (b"zzz", b"zzz", b"unused")]
        original = self.snapshot(records)
        start = 8 + len(b"runtime-context-snapshot-v2") + 8 + len(self.binary_identity())
        index = start + 8
        corruptions = {}
        for label, offset in (("huge count", start), ("huge offset", index + 16),
                              ("huge length", index + 24)):
            changed = bytearray(original)
            struct.pack_into("<Q", changed, offset, 2**64 - 1)
            corruptions[label] = bytes(changed)
        corruptions["short directory"] = original[:index + 16]
        corruptions["truncated record"] = original[:index + 48 + 12]
        corruptions["duplicate key"] = self.snapshot([records[0], record, record, records[2]])
        corruptions["unsorted key"] = self.snapshot([records[2], record, records[0]])
        corruptions["wrong binary"] = self.snapshot(records, binary="unrelated executable")
        corruptions["wrong name"] = self.snapshot([records[0],
                                                   (b"recipe:/other", record[1], record[2]),
                                                   records[2]])
        corruptions["wrong identity"] = self.snapshot([records[0],
                                                       (record[0], b"other", record[2]),
                                                       records[2]])
        args = self.fields(record[2])
        guard = self.fields(args[-1])
        for label, operands in [("unknown guard", [b"other", *guard[1:]]),
                                ("truncated guard", guard[:-1]),
                                ("invalid count", [*guard[:2], b"2", *guard[3:]])]:
            damaged = b"".join(self.field(x) for x in args[:-1])
            damaged += self.field(b"".join(self.field(x) for x in operands))
            corruptions[label] = self.snapshot([(record[0], record[1], damaged)])
        (self.root / "output").unlink()
        for label, payload in corruptions.items():
            with self.subTest(corruption=label):
                result = self.invoke_snapshot(payload, arguments)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("pinned recipe", result.stdout)
                self.assertFalse((self.root / "output").exists())
        result = self.invoke_snapshot(original, arguments, sealed=False)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertFalse((self.root / "output").exists())


if __name__ == "__main__":
    unittest.main()

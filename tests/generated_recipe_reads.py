#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Focused producer/consumer checks for runtime Ninja recipe expansion."""

import json
import os
import re
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

from graph_features import ALL_FEATURES, graph_flags


BINARY = Path(os.environ.get(
    "OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr"
)).resolve()


class GeneratedRecipeReads(unittest.TestCase):
    def test_prebuilt_dynamic_recipe_survives_equivalent_regeneration(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            seed = root / "seed"
            result = root / "result"
            seed.write_text("a")
            os.utime(seed, (100, 100))
            result.write_text("prebuilt")
            os.utime(result, (200, 200))
            makefile = root / "Makefile"
            rule = ("selected = reader\nreader = $(WORD):$(shell cat seed)\n"
                    "all: result\nresult: seed\n"
                    "\t@printf '%s' '$(call $(selected))' > $@\n")

            def build(word, expected):
                makefile.write_text("WORD = " + word + "\n" + rule)
                run = subprocess.run([str(BINARY), "--ninja", "--adopt-current", "-j4", "all"],
                                     cwd=root, capture_output=True, text=True,
                                     timeout=20)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertEqual(result.read_text(), expected)

            build("one", "prebuilt")
            time.sleep(0.01)
            build("one", "prebuilt")
            self.assertEqual(result.stat().st_mtime_ns, 200000000000)
            build("two", "two:a")
            seed.write_text("b")
            os.utime(seed, ns=(result.stat().st_mtime_ns + 1,) * 2)
            build("two", "two:b")

    def test_dynamic_snapshot_checks_global_revisions_after_eval(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("VALUE")
            (root / "Makefile").write_text(
                "all: left assign mid change right\n"
                "VALUE := a\n"
                "left mid right: seed\n"
                "\t@printf '%s' '$($(file <seed))' > $@\n"
                "assign:\n\t@$(eval target: FLAG := foo)true\n"
                "change:\n\t@$(eval VALUE += b)true\n")
            result = subprocess.run(
                [str(BINARY), "--ninja", "--stats-json=stats", "-j4", "all"],
                cwd=root, capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual([(root / name).read_text()
                              for name in ("left", "mid", "right")],
                             ["a", "a", "a b"])
            counters = [json.loads(line)["counters"]
                        for line in (root / "stats").read_text().splitlines()]
            self.assertTrue(any(c.get("recipe.unchanged_global_snapshots")
                                for c in counters))

    def test_shared_shell_exports_track_changes_and_missing_files(self):
        with tempfile.TemporaryDirectory(prefix="shared exports ") as tmp:
            root = Path(tmp)
            (root / "Makefile").write_text(
                "".join(f"export VALUE_{i} := {i}\n" for i in range(500)) +
                "include config.mk\nall: left right\n"
                "left right:\n\t@printf '%s' \"$$PUBLIC $$VALUE_499\" > $@\n")
            config = root / "config.mk"

            def check(expected):
                result = subprocess.run([str(BINARY), "--ninja", "-j4", "all"],
                                        cwd=root, capture_output=True,
                                        text=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                for name in ("left", "right"):
                    self.assertEqual((root / name).read_text(), expected)

            config.write_text("export PUBLIC := one '$$'\n")
            check("one '$' 499")
            shared = list((root / ".openmktr/ninja/.omktr-objects").glob("exports-*"))
            self.assertEqual(len(shared), 1)
            shared[0].unlink()
            (root / "left").unlink()
            check("one '$' 499")
            config.write_text("export PUBLIC := two\n")
            check("two 499")

    def test_large_exports_preserve_overrides_and_regenerate(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("A")
            (root / "Makefile").write_text(
                "".join(f"export VALUE_{i} := {i}\n" for i in range(400)) +
                "include settings.mk\nall: left right\n"
                "right: export VALUE_399 := local\n"
                "left right: seed\n"
                "\t@printf '%s' '$($(file <seed))' > $@\n"
                "\t@printf '%s' \"$$PUBLIC $$VALUE_399\" >> $@\n")
            config = root / "settings.mk"
            config.write_text("A := hi\nexport PUBLIC := one\n")

            def check(value, last):
                result = subprocess.run([str(BINARY), "--ninja", "-j4", "all"],
                                        cwd=root, capture_output=True,
                                        text=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((root / "left").read_text(), value + last)
                self.assertEqual((root / "right").read_text(), value + "local")

            check("hione ", "399")
            shared = list((root / ".openmktr/ninja").glob(".kati-runtime-exports-*"))
            self.assertTrue(shared)
            for table in shared:
                table.unlink()
            (root / "right").unlink()
            check("hione ", "399")
            config.write_text("A := ok\nexport PUBLIC := two\nunexport VALUE_399\n")
            check("oktwo ", "")

    def test_large_scoped_recipe_bindings_are_shared_and_checked(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("A")
            (root / "Makefile").write_text(
                "include settings.mk\nall: left right\n"
                "left right: LOCAL := " + "a" * 9000 + "\n"
                "left right: seed\n"
                "\t@printf '%s' '$($(file <seed)) $(words $(LOCAL))' > $@\n"
                "\t@printf '%s' \"$$PUBLIC\" >> $@\n")
            config = root / "settings.mk"
            config.write_text("A := hello\nexport PUBLIC := one\n")
            command = [str(BINARY), "--ninja", "-j4", "all"]

            def check(expected):
                result = subprocess.run(command, cwd=root, capture_output=True,
                                        text=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                for name in ("left", "right"):
                    self.assertEqual((root / name).read_text(), expected)

            check("hello 1one")
            shared = list((root / ".openmktr/ninja").glob(".kati-runtime-locals-*"))
            self.assertEqual(len(shared), 1)
            shared[0].unlink()
            (root / "left").unlink()
            check("hello 1one")
            self.assertTrue(shared[0].exists())
            config.write_text("A := changed\nexport PUBLIC := two\n")
            check("changed 1two")

    def test_empty_bootstrap_does_not_publish_runtime_commands(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").touch()
            (root / "Makefile").write_text(
                "-include missing.d\nmissing.d: seed\n"
                "\t$(if $(wildcard $@),touch $@)\nall: ; @:\n")
            subprocess.run([str(BINARY), "--ninja", "all"], cwd=root,
                           capture_output=True, check=True, timeout=20)
            cache = root / ".openmktr/ninja"
            self.assertFalse(list(cache.glob(".kati_bootstrap-*")))
            self.assertFalse(list(cache.glob(".kati_runtime-[0-9]*")))

    def test_computed_substitution_names_keep_selected_definitions(self):
        self.check_expression("$($(NAME):.c=.o):$(shell :)", "a.o:",
                              "NAME = LIST\nLIST = a.c\n")
        self.check_expression("$($(NAME):generated=selected):$(shell :)",
                              "selected:", "NAME = <\n")

    def test_export_all_keeps_implicit_runtime_definitions(self):
        self.check_expression("$(shell :)'\"$$FROM_FILE\"'", "value",
                              ".EXPORT_ALL_VARIABLES:\nFROM_FILE = value\n")
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                (root / "Makefile").write_text(
                    ".EXPORT_ALL_VARIABLES:\ninclude vars.mk\n"
                    "all: out\nout: seed\n"
                    "\t@$(shell :)printf '%s' \"$$FROM_FILE\" > $@\n")
                command = [str(BINARY), "--ninja", *graph_flags(profile), "all"]
                for value in ("first", "second"):
                    (root / "vars.mk").write_text("FROM_FILE = " + value + "\n")
                    result = subprocess.run(command, cwd=root, capture_output=True,
                                            text=True, timeout=20)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual((root / "out").read_text(), value)

    def test_missing_runtime_input_manifest_regenerates_before_execution(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(shell cat seed)' > $@\n")
            command = [str(BINARY), "--ninja", *ALL_FEATURES, "all"]
            subprocess.run(command, cwd=root, check=True, capture_output=True, timeout=20)
            manifests = list((root / ".openmktr/ninja").glob(".kati-runtime-inputs-*"))
            self.assertTrue(manifests)
            for manifest in manifests:
                manifest.unlink()
            subprocess.run(command, cwd=root, check=True, capture_output=True, timeout=20)
            self.assertTrue(all(path.exists() for path in manifests))
            self.assertEqual((root / "result").read_text(), "ready")

    def test_suffixed_graphs_keep_separate_runtime_input_contexts(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                "selected = reader\nreader = $(WORD):$(shell cat seed)\n"
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(call $(selected))' > $@\n")
            for suffix, word in (("-one", "first"), ("-two", "second")):
                subprocess.run([str(BINARY), "--emit-ninja=.", "--ninja-suffix=" + suffix,
                                "WORD=" + word, "all"], cwd=root, check=True,
                               capture_output=True, timeout=20)
            subprocess.run(["sh", "./ninja-one.sh", "-j2"], cwd=root, check=True,
                           capture_output=True, timeout=20)
            self.assertEqual((root / "result").read_text(), "first:ready")

    def test_deferred_recursion_preserves_implicit_makeflags_reads(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "includes").mkdir()
                (root / "includes/common.mk").write_text("build := -f leaf.mk obj\n")
                (root / "seed").write_text("ready")
                (root / "Makefile").write_text(
                    "MAKEFLAGS += --include-dir=includes\n"
                    "all: result\nresult: seed\n"
                    "\t@test '$(shell cat seed)' = ready; $(MAKE) -f child.mk\n")
                (root / "child.mk").write_text(
                    "include common.mk\nall:\n\t@$(MAKE) $(build)=sub\n")
                (root / "leaf.mk").write_text(
                    "all:\n\t@printf '%s' '$(obj):$(origin MARK):$(MARK)' > result\n")
                result = subprocess.run(
                    [str(BINARY), "--ninja", *graph_flags(profile),
                     "-j4", "MARK=kept", "all"], cwd=root,
                    capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((root / "result").read_text(), "sub:command line:kept")

    def test_long_append_context_preserves_order_and_deferred_values(self):
        for dynamic in (False, True):
            with self.subTest(dynamic=dynamic), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                definitions = "WORD = $(later)\n" + "WORD += x\n" * 3000
                expression = "$(call $(selected))" if dynamic else "$(reader)"
                (root / "Makefile").write_text(
                    definitions + "later = first\nselected = reader\n"
                    "reader = $(shell cat seed)\nall: result\nresult: seed\n"
                    "\t@printf '%s' '" + expression + ":$(WORD)' > $@\n")
                result = subprocess.run([str(BINARY), "--ninja", "-j4", "all"],
                                        cwd=root, capture_output=True, text=True,
                                        timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((root / "result").read_text(),
                                 "ready:first" + " x" * 3000)
                (root / "seed").write_text("changed")
                result = subprocess.run([str(BINARY), "--ninja", "-j4", "all"],
                                        cwd=root, capture_output=True, text=True,
                                        timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((root / "result").read_text(),
                                 "changed:first" + " x" * 3000)

    def test_shared_context_is_sealed_and_changed_contexts_fall_back(self):
        import fcntl
        import sys
        if not hasattr(os, "memfd_create") or not hasattr(fcntl, "F_ADD_SEALS"):
            self.skipTest("sealed Linux context snapshots unavailable")
        try:
            probe_fd = os.memfd_create("omktr-test", os.MFD_ALLOW_SEALING)
            os.close(probe_fd)
        except OSError:
            self.skipTest("memfd is restricted on this host")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                "export KATI_RUNTIME_CONTEXT_FD := invalid\n"
                "selected = reader\nreader = $(shell cat seed)\nUNUSED = " +
                "x" * 600000 + "\nall: result\nresult: seed\n"
                "\t@test \"$${KATI_RUNTIME_CONTEXT_FD:-absent}\" != invalid && "
                "printf '%s' '$(call $(selected))' > $@\n")
            subprocess.run([str(BINARY), "--emit-ninja=.", "-j32", "all"], cwd=root,
                           capture_output=True, check=True, timeout=30)
            sidecar = next(p for p in root.glob(".kati_runtime-*")
                           if not p.name.startswith((".kati_runtime-context-",
                                                     ".kati_runtime-reads-")))
            context = max(root.glob(".kati_runtime-context-*"), key=lambda p: p.stat().st_size)
            original = context.read_bytes()
            launched = subprocess.run(["sh", "./ninja.sh", "-j32"], cwd=root,
                                      capture_output=True, text=True, timeout=30)
            self.assertEqual(launched.returncode, 0, launched.stdout + launched.stderr)
            self.assertEqual((root / "result").read_text(), "ready")
            (root / "result").unlink()
            fallback = subprocess.run(["ninja", "-j32"], cwd=root,
                                      capture_output=True, text=True, timeout=30)
            self.assertEqual(fallback.returncode, 0, fallback.stdout + fallback.stderr)
            self.assertEqual((root / "result").read_text(), "ready")
            script = r'''
import errno,fcntl,os,struct,subprocess,sys
from pathlib import Path
binary,sidecar,context,mode=sys.argv[1:5]
descriptor=int(os.environ['KATI_RUNTIME_CONTEXT_FD'])
seals=fcntl.F_SEAL_WRITE|fcntl.F_SEAL_GROW|fcntl.F_SEAL_SHRINK|fcntl.F_SEAL_SEAL
assert fcntl.fcntl(descriptor,fcntl.F_GET_SEALS)&seals==seals
try:
 os.write(descriptor,b'corrupt')
except OSError as exc:
 assert exc.errno==errno.EPERM
else:raise AssertionError('snapshot is writable')
def parts(data):
 result=[]
 while data:
  length=struct.unpack_from('<Q',data)[0];result.append(data[8:8+length]);data=data[8+length:]
 return result
def pack(fields):return b''.join(struct.pack('<Q',len(x))+x for x in fields)
def cache(payload):
 checksum=14695981039346656037
 for byte in payload:checksum=((checksum^byte)*1099511628211)&((1<<64)-1)
 return pack([b'OMKTR_GRAPH1',str(checksum).encode(),payload])
env=dict(os.environ)
if mode in ('changed','corrupt'):
 definitions=parts(parts(Path(context).read_bytes())[2])
 for i,definition in enumerate(definitions):
  fields=parts(definition)
  if fields[0]==(b'reader' if mode=='changed' else b'UNUSED'):
   if mode=='changed':fields[2:]=[b'simple',b'changed',b'changed']
   else:fields[3]=pack([b'unknown-expression-kind'])
   definitions[i]=pack(fields);break
 else:raise AssertionError('definition missing')
 Path(context).write_bytes(cache(pack(definitions)))
if mode=='unsealed':
 descriptor=os.open(context,os.O_RDONLY);env['KATI_RUNTIME_CONTEXT_FD']=str(descriptor)
child=subprocess.run([binary,'--internal-evaluate-recipe',sidecar],env=env,
                     pass_fds=(descriptor,),capture_output=True,text=True,timeout=20)
if mode=='corrupt':
 assert child.returncode!=0 and 'regenerate the Ninja graph' in child.stderr,child.stderr
 assert not Path('result').exists()
else:
 assert child.returncode==0,child.stderr
 assert Path('result').read_text()==('changed' if mode=='changed' else 'ready')
'''
            (root / "probe.py").write_text(script)
            for mode in ("unchanged", "changed", "corrupt", "unsealed"):
                with self.subTest(mode=mode):
                    context.chmod(0o600)  # Fault injection into a sealed object.
                    context.write_bytes(original)
                    (root / "result").unlink(missing_ok=True)
                    result = subprocess.run(
                        [str(BINARY), "--internal-run-ninja", "", sys.executable,
                         "probe.py", str(BINARY), str(sidecar), str(context), mode, "-j32"],
                        cwd=root, capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_new_and_removed_implicit_exports_invalidate_runtime_recipe(self):
        for profile in ("off", "default", "features"):
            for expression in ("$(shell cat seed)", "$(call $(selected))"):
                with self.subTest(profile=profile, expression=expression), \
                        tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    (root / "seed").write_text("ready")
                    (root / "Makefile").write_text(
                        "selected = reader\nreader = $(shell cat seed)\n"
                        "all: result\nresult: seed\n\t@printf '%s:%s' '" +
                        expression + "' \"$$TEST_EXPORTED_NEW\" > $@\n")
                    env = dict(os.environ)
                    env.pop("TEST_EXPORTED_NEW", None)
                    command = [str(BINARY), "--ninja", *graph_flags(profile), "all"]
                    for value in (None, "changed", "updated", None):
                        if value is None:
                            env.pop("TEST_EXPORTED_NEW", None)
                        else:
                            env["TEST_EXPORTED_NEW"] = value
                        built = subprocess.run(command, cwd=root, env=env,
                                               capture_output=True, text=True,
                                               timeout=20)
                        self.assertEqual(built.returncode, 0,
                                         built.stdout + built.stderr)
                        self.assertEqual((root / "result").read_text(),
                                         "ready:" + (value or ""))

    def test_empty_intermediate_and_large_shared_consumer_closure(self):
        cases = [("direct", "default", 8), ("ninja", "off", 8),
                 ("ninja", "default", 8), ("ninja", "features", 66000)]
        for mode, profile, count in cases:
            with self.subTest(mode=mode, profile=profile), \
                    tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "leaf").write_text("source")
                (root / "leaf2").write_text("source")
                headers = ["h" + str(i) for i in range(count)]
                for i, name in enumerate(headers):
                    os.link(root / ("leaf" if i % 2 else "leaf2"), root / name)
                makefile = root / "Makefile"
                makefile.write_text(
                    ".INTERMEDIATE: middle\nselected = reader\n"
                    "reader = $(shell cat middle)\nall: bundle\n"
                    "bundle: final middle\n\t@cp final $@\n"
                    "final: middle " + " ".join(headers) +
                    "\n\t@printf %s '$(call $(selected))' > $@\n"
                    "middle:\n\t@printf ready > $@\n")
                command = [str(BINARY)] + (["--ninja"] if mode == "ninja" else [])
                command += [*graph_flags(profile), "all"]
                for repeat in range(3):
                    if repeat:
                        with makefile.open("a") as f:
                            f.write("UNRELATED = " + str(repeat) + "\n")
                    built = subprocess.run(command, cwd=root, capture_output=True,
                                           text=True, timeout=120)
                    self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                    self.assertEqual((root / "bundle").read_text(), "ready")
                    self.assertFalse((root / "middle").exists())
                    if repeat == 0:
                        stamps = [(root / n).stat().st_mtime_ns
                                  for n in ("final", "bundle")]
                    else:
                        self.assertEqual([(root / n).stat().st_mtime_ns
                                          for n in ("final", "bundle")], stamps)
                time.sleep(0.01)
                (root / "leaf").write_text("updated")
                (root / "leaf2").write_text("updated")
                built = subprocess.run(command, cwd=root, capture_output=True,
                                       text=True, timeout=120)
                self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                self.assertNotEqual((root / "bundle").stat().st_mtime_ns, stamps[1])

    def test_parallel_include_bootstrap_seals_full_and_partial_batches(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Each generated include gets a recipe and an input manifest.
            names = [f"part{i}.mk" for i in range(137)]
            (root / "seed").write_text("ok")
            (root / "Makefile").write_text(
                "parts := " + " ".join(names) + "\n"
                "-include $(parts)\n"
                "all: $(parts)\n\t@printf '%s' '$(words $(values))' > count\n"
                "selected = reader\nreader = $(shell cat seed)\n"
                "$(parts): seed\n\t@printf 'values += %s\\n' '$(call $(selected))' > $@\n")
            cmd = [str(BINARY), "--ninja", "-j4", "all"]
            subprocess.run(cmd, cwd=root, check=True, capture_output=True, timeout=30)
            self.assertEqual((root / "count").read_text(), str(len(names)))
            manifests = list((root / ".openmktr/ninja").glob(".kati-runtime-inputs-*"))
            self.assertGreaterEqual(len(manifests), len(names))
            for manifest in manifests:
                self.assertEqual(manifest.stat().st_mode & 0o777, 0o400, manifest.name)
            before = [(root / name).stat().st_mtime_ns for name in names]
            subprocess.run(cmd, cwd=root, check=True, capture_output=True, timeout=30)
            self.assertEqual([(root / name).stat().st_mtime_ns for name in names], before)

    def test_failed_bootstrap_does_not_publish_observed_inputs(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                (root / "Makefile").write_text(
                    ".DELETE_ON_ERROR:\n-include generated.mk\n"
                    "selected = reader\nreader = $(shell cat seed)\n"
                    "all: result\nresult: generated.mk\n\t@printf %s $(VALUE) > $@\n"
                    "generated.mk: seed\n\t@printf 'VALUE := %s\\n' "
                    "'$(call $(selected))' > $@; test -f permit\n")
                command = [str(BINARY), "--ninja", *graph_flags(profile), "all"]
                failed = subprocess.run(command, cwd=root, capture_output=True,
                                        text=True, timeout=20)
                self.assertNotEqual(failed.returncode, 0)
                self.assertFalse(list((root / ".openmktr/ninja").glob(".kati_runtime-reads-*")))
                self.assertFalse(list((root / ".openmktr/ninja").glob(".kati_bootstrap-*.success")))
                (root / "permit").touch()
                for repeat in range(2):
                    built = subprocess.run(command, cwd=root, capture_output=True,
                                           text=True, timeout=20)
                    self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                    self.assertEqual((root / "result").read_text(), "ready")
                    if repeat == 0:
                        stamp = (root / "generated.mk").stat().st_mtime_ns
                    else:
                        self.assertEqual((root / "generated.mk").stat().st_mtime_ns,
                                         stamp)

    def test_bootstrap_oneshell_exports_and_runtime_assignments(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                makefile = root / "Makefile"
                makefile.write_text(
                    ".ONESHELL:\n-include generated.mk\n"
                    "selected = reader\nreader = $(shell cat seed)\n"
                    "all: result\nresult: generated.mk\n\t@printf %s $(VALUE) > $@\n"
                    "generated.mk: export TOKEN = target\ngenerated.mk: seed\n"
                    "\t@$(eval LOCAL := expanded)\n"
                    "\ttest \"$$TOKEN\" = target\n"
                    "\tprintf 'VALUE := %s-%s\\n' '$(call $(selected))' "
                    "'$(LOCAL)' > $@\n")
                command = [str(BINARY), "--ninja", *graph_flags(profile), "all"]
                for repeat in range(3):
                    if repeat:
                        with makefile.open("a") as f:
                            f.write("UNRELATED = " + str(repeat) + "\n")
                    built = subprocess.run(command, cwd=root, capture_output=True,
                                           text=True, timeout=20)
                    self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                    self.assertEqual((root / "result").read_text(), "ready-expanded")
                    if repeat == 0:
                        stamp = (root / "generated.mk").stat().st_mtime_ns
                    else:
                        self.assertEqual((root / "generated.mk").stat().st_mtime_ns,
                                         stamp)

    def test_context_regeneration_preserves_missing_intermediate_consumers(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                makefile = root / "Makefile"
                makefile.write_text(
                    ".INTERMEDIATE: middle\nselected = reader\n"
                    "reader = $(shell cat middle)\nall: result\n"
                    "result: middle\n\t@printf %s '$(call $(selected))' > $@\n"
                    "middle: seed\n\t@cp $< $@\n")
                command = [str(BINARY), "--ninja", *graph_flags(profile), "all"]
                for repeat in range(3):
                    if repeat:
                        with makefile.open("a") as f:
                            f.write("UNRELATED = " + str(repeat) + "\n")
                    built = subprocess.run(command, cwd=root, capture_output=True,
                                           text=True, timeout=20)
                    self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                    self.assertEqual((root / "result").read_text(), "ready")
                    self.assertFalse((root / "middle").exists())
                    if repeat == 0:
                        stamp = (root / "result").stat().st_mtime_ns
                    else:
                        self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_missing_intermediate_with_large_consumers_and_order_only_graph(self):
        for profile in ("off", "default", "features"):
            for shared in (False, True):
                with self.subTest(profile=profile, shared=shared), \
                        tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    (root / "seed").write_text("ready")
                    headers = ["h" + str(i) for i in range(2048)]
                    for name in headers:
                        (root / name).touch()
                    prerequisites = " ".join(headers)
                    (root / "Makefile").write_text(
                        ".INTERMEDIATE: middle\nall: final\n"
                        "final: middle " + (prerequisites if shared else "") +
                        " | library\n\t@cp middle $@\n"
                        "middle: seed\n\t@cp $< $@\n"
                        "library: " + prerequisites + "\n\t@touch $@\n")
                    command = [str(BINARY), "--ninja", *graph_flags(profile), "all"]
                    for repeat in range(3):
                        built = subprocess.run(command, cwd=root, capture_output=True,
                                               text=True, timeout=30)
                        self.assertEqual(built.returncode, 0,
                                         built.stdout + built.stderr)
                        self.assertFalse((root / "middle").exists())
                        if repeat == 0:
                            stamp = (root / "final").stat().st_mtime_ns
                        else:
                            self.assertEqual((root / "final").stat().st_mtime_ns, stamp)
                    (root / "seed").write_text("changed")
                    built = subprocess.run(command, cwd=root, capture_output=True,
                                           text=True, timeout=30)
                    self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                    self.assertEqual((root / "final").read_text(), "changed")

    def test_bootstrap_runtime_output_retains_successful_read_certificate(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                (root / "Makefile").write_text(
                    "-include generated.mk\nselected = reader\n"
                    "reader = $(shell cat seed)\nall: result tool\n"
                    "generated.mk: tool\n\t@./tool | sed 's/^/VALUE := /' > $@\n"
                    "tool: seed\n\t@printf '%s\\n' '#!/bin/sh' "
                    "'printf %s\\\\n $(call $(selected))' > $@; "
                    "chmod +x $@; printf 'run\\n' >> calls\n"
                    "result: seed\n\t@./tool > $@\n")
                command = [str(BINARY), "--ninja", *graph_flags(profile), "all"]
                for repeat in range(3):
                    if repeat == 1:
                        with (root / "Makefile").open("a") as f:
                            f.write("UNRELATED = changed\n")
                    built = subprocess.run(command, cwd=root, capture_output=True,
                                           text=True, timeout=20)
                    self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                    self.assertEqual((root / "calls").read_text(), "run\n",
                                     (repeat, built.stdout, built.stderr))
                    if repeat == 0:
                        stamp = (root / "result").stat().st_mtime_ns
                    else:
                        self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_runtime_diagnostics_preserve_caller_location_and_stream(self):
        payload = "-n -e 100% 'quoted' $HOME \\literal\nnext\tline"
        for profile in ("off", "default", "features"):
            for function in ("warning", "error"):
                with self.subTest(profile=profile, function=function), \
                        tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    (root / "seed").touch()
                    (root / "Makefile").write_text(
                        "define TEXT\n" + payload.replace("$", "$$") +
                        "\nendef\nselected = reader\nreader = "
                        "$(if $(wildcard seed),$(" + function + " $(TEXT)))\n"
                        "all: result\nresult: seed\n"
                        "\t@$(call $(selected))printf done > $@\n")
                    direct = subprocess.run([str(BINARY), "all"], cwd=root,
                                            capture_output=True, text=True, timeout=20)
                    (root / "result").unlink(missing_ok=True)
                    generated = subprocess.run(
                        [str(BINARY), "--emit-ninja=.", *graph_flags(profile), "all"],
                        cwd=root, capture_output=True, text=True, timeout=20)
                    self.assertEqual(generated.returncode, 0,
                                     generated.stdout + generated.stderr)
                    command = subprocess.run(["ninja", "-t", "commands", "result"],
                                             cwd=root, capture_output=True,
                                             text=True, timeout=20)
                    self.assertEqual(command.returncode, 0, command.stderr)
                    emitted = subprocess.run(["sh", "-c", command.stdout], cwd=root,
                                             capture_output=True, text=True, timeout=20)
                    self.assertIn("Makefile:", direct.stderr)
                    self.assertEqual(direct.stderr, emitted.stderr)
                    self.assertIn(payload, emitted.stderr)
                    self.assertNotIn(payload, emitted.stdout)
                    self.assertEqual(emitted.returncode == 0, function == "warning")

    def test_make_flags_are_stable_after_generated_include_restart(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                "-include generated.mk\nselected = reader\n"
                "reader = $(origin MFLAGS):$(flavor MFLAGS):$(MFLAGS):$(shell cat seed)\n"
                "all: result\ngenerated.mk: seed\n\t@printf 'EXTRA := ready\\n' > $@\n"
                "result: seed\n\t@printf '%s' '$(call $(selected))' > $@\n")
            env = dict(os.environ)
            env.pop("MFLAGS", None)
            command = [str(BINARY), "--ninja", "-rs", "-j2", "all"]
            for repeat in range(3):
                built = subprocess.run(command, cwd=root, env=env, capture_output=True,
                                       text=True, timeout=20)
                self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                self.assertIn("environment:recursive:", (root / "result").read_text())
                self.assertIn("-j2", (root / "result").read_text())
                if repeat == 0:
                    stamp = (root / "result").stat().st_mtime_ns
                else:
                    self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_static_script_guard_tracks_relevant_recipe_context(self):
        for size in (3, 8000):
            for profile in ("off", "default", "features"):
                with self.subTest(size=size, profile=profile), \
                        tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    (root / "seed").touch()
                    (root / "vars.mk").write_text("WORD = " + "a" * size + "\n")
                    (root / "Makefile").write_text(
                        "include vars.mk\nall: result\nresult: seed\n"
                        "\t@printf '%s' '$(WORD)' > $@\n")
                    command = [str(BINARY), "--ninja",
                               *graph_flags(profile), "all"]
                    for value, unrelated in (("a", False), ("a", True), ("b", False)):
                        (root / "vars.mk").write_text(
                            "WORD = " + value * size + "\n" +
                            ("UNRELATED = changed\n" if unrelated else ""))
                        built = subprocess.run(command, cwd=root, capture_output=True,
                                               text=True, timeout=20)
                        self.assertEqual(built.returncode, 0,
                                         built.stdout + built.stderr)
                        self.assertEqual((root / "result").read_text(), value * size)
                        if value == "a" and not unrelated:
                            stamp = (root / "result").stat().st_mtime_ns
                        if unrelated:
                            self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_nested_bare_ninja_does_not_inherit_parent_goals(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                ".INTERMEDIATE: middle\nall: final nested\n"
                "final: middle\n\t@cp $< $@\n"
                "middle: seed\n\t@cp $< $@\n"
                "nested: final\n\t@ninja -j1 -f .openmktr/ninja/build.ninja middle; "
                "cat middle > $@\n")
            built = subprocess.run([str(BINARY), "--ninja", "-j1", "all"],
                                   cwd=root, capture_output=True, text=True, timeout=20)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            self.assertFalse((root / "middle").exists())
            (root / "nested").unlink()
            nested = subprocess.run(["sh", ".openmktr/ninja/ninja.sh", "-j1", "nested"],
                                    cwd=root, capture_output=True, text=True, timeout=20)
            self.assertEqual(nested.returncode, 0, nested.stdout + nested.stderr)
            self.assertEqual((root / "nested").read_text(), "ready")

    def test_bounded_environment_reference_regenerates_without_expansion(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                "unexport UNUSED\nreader = $(origin UNUSED):$(UNUSED):$(shell cat seed)\n"
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(call reader)' > $@\n")
            for value in (None, "one", "two", None, ""):
                env = dict(os.environ)
                env.pop("UNUSED", None)
                if value is not None:
                    env["UNUSED"] = value
                result = subprocess.run([str(BINARY), "--ninja", "all"], cwd=root,
                                        env=env, capture_output=True,
                                        text=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                # Bare unexport defines an absent name as an empty file variable.
                self.assertEqual((root / "result").read_text(),
                                 ("file" if value is None else "environment") +
                                 ":" + (value or "") + ":ready")

    def test_missing_intermediate_chain_keeps_current_parent(self):
        for profile in ("off", "default", "features"):
            for mode in ("direct", "ninja"):
                with self.subTest(profile=profile, mode=mode), \
                        tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    (root / "seed").write_text("one")
                    (root / "Makefile").write_text(
                        ".INTERMEDIATE: first second\nall: final\n"
                        "final: second\n\t@cp $< $@\n"
                        "second: first\n\t@cp $< $@\n"
                        "first: seed\n\t@cp $< $@\n")
                    command = [str(BINARY)] + (["--ninja"] if mode == "ninja" else [])
                    command += [*graph_flags(profile), "all"]

                    def build():
                        result = subprocess.run(command, cwd=root, capture_output=True,
                                                text=True, timeout=20)
                        self.assertEqual(result.returncode, 0,
                                         result.stdout + result.stderr)

                    build()
                    stamp = (root / "final").stat().st_mtime_ns
                    build()
                    self.assertEqual((root / "final").stat().st_mtime_ns, stamp)
                    self.assertFalse((root / "first").exists())
                    self.assertFalse((root / "second").exists())
                    time.sleep(0.01)
                    (root / "seed").write_text("two")
                    build()
                    self.assertEqual((root / "final").read_text(), "two")
                    self.assertFalse((root / "first").exists())
                    self.assertFalse((root / "second").exists())
                    if mode == "ninja":
                        makefile = root / "Makefile"
                        makefile.write_text(makefile.read_text().replace(
                            "final: second\n\t@cp $< $@",
                            "final: second\n\t@printf 'recipe:' > $@; cat $< >> $@"))
                        build()
                        self.assertEqual((root / "final").read_text(), "recipe:two")
                        explicit = subprocess.run(["sh", ".openmktr/ninja/ninja.sh", "second"],
                                                  cwd=root, capture_output=True,
                                                  text=True, timeout=20)
                        self.assertEqual(explicit.returncode, 0,
                                         explicit.stdout + explicit.stderr)
                        self.assertEqual((root / "second").read_text(), "two")

    def test_unexported_environment_only_invalidates_actual_reads(self):
        for read in (False, True):
            with self.subTest(read=read), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                (root / "Makefile").write_text(
                    "unexport UNUSED\nselected = reader\nreader = " +
                    ("$(UNUSED):" if read else "") + "$(shell cat seed)\n"
                    "all: result\nresult: seed\n"
                    "\t@printf '%s' '$(call $(selected))' > $@\n")
                for value in ("one", "two", None):
                    env = dict(os.environ)
                    env.pop("UNUSED", None)
                    if value is not None:
                        env["UNUSED"] = value
                    result = subprocess.run([str(BINARY), "--ninja", "all"],
                                            cwd=root, env=env, capture_output=True,
                                            text=True, timeout=20)
                    self.assertEqual(result.returncode, 0,
                                     result.stdout + result.stderr)
                    self.assertEqual((root / "result").read_text(),
                                     ((value or "") + ":" if read else "") + "ready")
                    if value == "one":
                        stamp = (root / "result").stat().st_mtime_ns
                    elif not read:
                        self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_warning_and_error_diagnostics_preserve_stream_and_data(self):
        payload = "-n -e 100% 'quoted' $HOME \\literal\nnext\tline"
        for function in ("warning", "error"):
            with self.subTest(function=function), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").touch()
                (root / "Makefile").write_text(
                    "define TEXT\n" + payload.replace("$", "$$") +
                    "\nendef\nall: result\nresult: seed\n"
                    "\t@$(" + function + " $(TEXT))printf done > $@\n")
                direct = subprocess.run([str(BINARY), "all"], cwd=root,
                                        capture_output=True, text=True, timeout=20)
                if (root / "result").exists():
                    (root / "result").unlink()
                generated = subprocess.run([str(BINARY), "--emit-ninja=.", "all"],
                                           cwd=root, capture_output=True,
                                           text=True, timeout=20)
                self.assertEqual(generated.returncode, 0,
                                 generated.stdout + generated.stderr)
                command = subprocess.run(["ninja", "-t", "commands", "result"],
                                         cwd=root, capture_output=True,
                                         text=True, timeout=20)
                self.assertEqual(command.returncode, 0, command.stderr)
                # Execute the emitted command directly to observe its streams;
                # Ninja normally combines a recipe's stdout and stderr.
                emitted = subprocess.run(["sh", "-c", command.stdout], cwd=root,
                                         capture_output=True, text=True, timeout=20)
                self.assertEqual(direct.stderr, emitted.stderr)
                self.assertIn(payload, emitted.stderr)
                self.assertNotIn(payload, emitted.stdout)
                self.assertEqual(direct.returncode == 0, function == "warning")
                self.assertEqual(emitted.returncode == 0, function == "warning")

    def test_removed_path_and_order_only_symlink_observations(self):
        for profile in ("off", "default", "features"):
            for mode in ("direct", "ninja"):
                for symlink in (False, True):
                    with self.subTest(profile=profile, mode=mode, symlink=symlink), \
                            tempfile.TemporaryDirectory() as tmp:
                        root = Path(tmp)
                        if symlink:
                            (root / "old").touch()
                            (root / "new").touch()
                            (root / "observed").symlink_to("old")
                            producer = "ln -sf new observed"
                            expression = "$(notdir $(realpath observed))"
                            prerequisite = "| producer"
                            expected = "new"
                        else:
                            (root / "observed").touch()
                            producer = "rm observed"
                            expression = "$(if $(wildcard observed),present,missing)"
                            prerequisite = "producer"
                            expected = "missing"
                        (root / "Makefile").write_text(
                            "all: result\nproducer:\n\t@" + producer +
                            "; touch $@\nresult: " + prerequisite +
                            "\n\t@printf '%s' '" + expression + "' > $@\n")
                        command = [str(BINARY)] + (["--ninja"] if mode == "ninja" else [])
                        command += [*graph_flags(profile), "all"]
                        result = subprocess.run(command, cwd=root, capture_output=True,
                                                text=True, timeout=20)
                        self.assertEqual(result.returncode, 0,
                                         result.stdout + result.stderr)
                        self.assertEqual((root / "result").read_text(), expected)

    def test_unavailable_observation_cache_preserves_build_and_invalidation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "vars.mk").write_text("WORD = one\n")
            (root / "Makefile").write_text(
                "include vars.mk\nselected = reader\n"
                "reader = $(WORD):$(shell cat seed)\n"
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(call $(selected))' > $@\n")
            generated = subprocess.run(
                [str(BINARY), "--emit-ninja=.openmktr/ninja", "all"],
                cwd=root, capture_output=True, text=True, timeout=20)
            self.assertEqual(generated.returncode, 0,
                             generated.stdout + generated.stderr)
            states = {
                path.with_name(re.split(r"\.(?:version|packed)-", path.name, maxsplit=1)[0])
                for path in (root / ".openmktr/ninja/.kati_recipes").iterdir()
                if re.search(r"\.(?:version|packed)-", path.name)
            }
            self.assertTrue(states)
            for path in states:
                Path(str(path) + ".reads-pending").mkdir()
            built = subprocess.run(["sh", ".openmktr/ninja/ninja.sh", "-j2"], cwd=root,
                                   capture_output=True, text=True, timeout=20)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            self.assertEqual((root / "result").read_text(), "one:ready")
            (root / "vars.mk").write_text("WORD = two\n")
            updated = subprocess.run([str(BINARY), "--ninja", "all"], cwd=root,
                                     capture_output=True, text=True, timeout=20)
            self.assertEqual(updated.returncode, 0, updated.stdout + updated.stderr)
            self.assertEqual((root / "result").read_text(), "two:ready")

    def test_lost_observation_cannot_reuse_an_older_context_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("a")
            (root / "vars.mk").write_text("A = one\nB = two\n")
            (root / "Makefile").write_text(
                "include vars.mk\nselected = reader\n"
                "reader = $(if $(filter a,$(shell cat seed)),$(A),$(B))\n"
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(call $(selected))' > $@\n")

            def build(expected):
                result = subprocess.run([str(BINARY), "--ninja", "all"], cwd=root,
                                        capture_output=True, text=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((root / "result").read_text(), expected)

            build("one")
            time.sleep(0.01)
            (root / "seed").write_text("b")
            (root / "vars.mk").write_text("A = one\nB = changed\n")
            build("changed")
            observations = list((root / ".openmktr/ninja").glob(".kati_runtime-reads-*"))
            self.assertTrue(observations)
            for path in observations:
                path.unlink()
            (root / "vars.mk").write_text("A = one\nB = two\n")
            build("two")

    def test_failed_recipe_does_not_publish_observed_inputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "vars.mk").write_text("WORD = one\nMODE = ok\n")
            (root / "Makefile").write_text(
                ".DELETE_ON_ERROR:\ninclude vars.mk\nselected = reader\n"
                "reader = $(WORD):$(shell cat seed)\n"
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(call $(selected))' > $@; "
                "$(if $(filter fail,$(MODE)),false,true)\n")
            command = [str(BINARY), "--ninja", "all"]
            first = subprocess.run(command, cwd=root, capture_output=True,
                                   text=True, timeout=20)
            self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
            paths = list((root / ".openmktr/ninja").glob(".kati_runtime-reads-*"))
            self.assertTrue(paths)
            observations = {p: p.read_bytes() for p in paths}
            (root / "vars.mk").write_text("WORD = two\nMODE = fail\n")
            failed = subprocess.run(command, cwd=root, capture_output=True,
                                    text=True, timeout=20)
            self.assertNotEqual(failed.returncode, 0)
            self.assertFalse((root / "result").exists())
            self.assertTrue(all(not p.exists() for p in paths))
            (root / "vars.mk").write_text("WORD = two\nMODE = ok\n")
            recovered = subprocess.run(command, cwd=root, capture_output=True,
                                       text=True, timeout=20)
            self.assertEqual(recovered.returncode, 0,
                             recovered.stdout + recovered.stderr)
            self.assertEqual((root / "result").read_text(), "two:ready")
            self.assertNotEqual({p: p.read_bytes() for p in paths}, observations)

    def test_computed_context_reuses_only_successful_observed_inputs(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                (root / "header").touch()
                (root / "vars.mk").write_text("WORD = one\n")
                (root / "Makefile").write_text(
                    "include vars.mk\n-include $(wildcard *.dep)\n"
                    "selected = reader\nreader = $(WORD):$(shell cat seed)\n"
                    "all: result\nresult: seed\n"
                    "\t@printf '%s' '$(call $(selected))' > $@\n")
                command = [str(BINARY), "--ninja",
                           *graph_flags(profile), "all"]

                def build():
                    result = subprocess.run(command, cwd=root, capture_output=True,
                                            text=True, timeout=20)
                    self.assertEqual(result.returncode, 0,
                                     result.stdout + result.stderr)

                build()
                stamp = (root / "result").stat().st_mtime_ns
                (root / "headers.dep").write_text("result: header\n")
                (root / "vars.mk").write_text("WORD = one\nUNRELATED = changed\n")
                build()
                self.assertEqual((root / "result").stat().st_mtime_ns, stamp)
                for word in ("two", "one"):
                    (root / "vars.mk").write_text("WORD = " + word + "\n")
                    build()
                    self.assertEqual((root / "result").read_text(), word + ":ready")

    def test_observed_definition_keeps_origin_flavor_and_target_scope(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                "unexport READ_IDENTITY_VALUE\ninclude vars.mk\nselected = reader\n"
                "reader = $(origin READ_IDENTITY_VALUE):$(flavor READ_IDENTITY_VALUE):"
                "$(READ_IDENTITY_VALUE):$(shell cat seed)\n"
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(call $(selected))' > $@; printf x >> calls\n")
            cases = (
                ("READ_IDENTITY_VALUE := same\n", None, (), "file:simple"),
                ("READ_IDENTITY_VALUE = same\n", None, (), "file:recursive"),
                ("", "same", (), "environment:recursive"),
                ("", None, ("READ_IDENTITY_VALUE=same",), "command line:recursive"),
                ("result: READ_IDENTITY_VALUE := same\n", None, (), "file:simple"),
            )
            for index, (definition, inherited, assignments, identity) in enumerate(cases):
                with self.subTest(identity=identity, definition=definition):
                    env = dict(os.environ)
                    env.pop("READ_IDENTITY_VALUE", None)
                    env.pop("MAKEFLAGS", None)
                    env.pop("MAKEOVERRIDES", None)
                    if inherited is not None:
                        env["READ_IDENTITY_VALUE"] = inherited
                    command = [str(BINARY), "--ninja", *ALL_FEATURES,
                               *assignments, "all"]
                    for unrelated in ("first", "second"):
                        (root / "vars.mk").write_text(
                            definition + "UNRELATED = " + unrelated + "\n")
                        built = subprocess.run(command, cwd=root, env=env,
                                               capture_output=True, text=True, timeout=20)
                        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                        self.assertEqual((root / "result").read_text(), identity + ":same:ready")
                        self.assertEqual((root / "calls").read_text(), "x" * (index + 1))
                        if unrelated == "first":
                            stamp = (root / "result").stat().st_mtime_ns
                        else:
                            self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_malformed_nested_observed_definition_rebuilds_and_recovers(self):
        import struct

        def fields(data):
            result = []
            offset = 0
            while offset < len(data):
                self.assertGreaterEqual(len(data) - offset, 8, "truncated field length")
                length = struct.unpack_from("<Q", data, offset)[0]
                offset += 8
                self.assertLessEqual(length, len(data) - offset, "field exceeds record")
                result.append(data[offset:offset + length])
                offset += length
            return result

        def pack(values):
            return b"".join(struct.pack("<Q", len(value)) + value for value in values)

        def cache(payload):
            checksum = 14695981039346656037
            for byte in payload:
                checksum = ((checksum ^ byte) * 1099511628211) & ((1 << 64) - 1)
            return pack([b"OMKTR_GRAPH1", str(checksum).encode(), payload])

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            seed = root / "seed"
            seed.write_text("ready")
            # Only the malformed observations should trigger these rebuilds.
            # Keep the unchanged seed older even if the host clock steps back.
            os.utime(seed, (1, 1))
            (root / "vars.mk").write_text("UNRELATED = initial\n")
            (root / "Makefile").write_text(
                "include vars.mk\nREAD_IDENTITY_VALUE := same\nselected = reader\n"
                "reader = $(READ_IDENTITY_VALUE):$(shell cat seed)\n"
                "all: result\nresult: seed\n"
                "\t@printf '%s' '$(call $(selected))' > $@; printf x >> calls\n")
            command = [str(BINARY), "--ninja", *ALL_FEATURES, "all"]

            def build(calls):
                built = subprocess.run(command, cwd=root, capture_output=True,
                                       text=True, timeout=20)
                self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                self.assertEqual((root / "result").read_text(), "same:ready")
                self.assertEqual((root / "calls").read_text(), "x" * calls)

            build(1)
            for iteration, mutation in enumerate(("oversized-length", "trailing-byte"), 2):
                with self.subTest(mutation=mutation):
                    observations = list((root / ".openmktr/ninja").glob(".kati_runtime-reads-*"))
                    self.assertEqual(len(observations), 1)
                    observation = observations[0]
                    wrapper = fields(observation.read_bytes())
                    self.assertEqual(len(wrapper), 3)
                    self.assertEqual(wrapper[0], b"OMKTR_GRAPH1")
                    record = fields(wrapper[2])
                    self.assertEqual(len(record), 7)
                    self.assertEqual(record[2], b"runtime-reads-v1")
                    definitions = fields(record[6])
                    self.assertEqual(len(definitions) % 2, 0)
                    matches = [i for i in range(0, len(definitions), 2)
                               if definitions[i] == b"READ_IDENTITY_VALUE"]
                    self.assertEqual(len(matches), 1)
                    expected_index = matches[0] + 1
                    expected = definitions[expected_index]
                    self.assertEqual(len(fields(expected)), 5)
                    definitions[expected_index] = (
                        struct.pack("<Q", (1 << 64) - 1) + expected[8:]
                        if mutation == "oversized-length" else expected + b"\x00")
                    record[6] = pack(definitions)
                    observation.chmod(0o600)
                    observation.write_bytes(cache(pack(record)))
                    (root / "vars.mk").write_text("UNRELATED = " + mutation + "\n")
                    build(iteration)
                    stamp = (root / "result").stat().st_mtime_ns
                    (root / "vars.mk").write_text("UNRELATED = recovered-" + mutation + "\n")
                    build(iteration)
                    self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

            # A valid observation must still respect a genuinely newer input.
            newer = (root / "result").stat().st_mtime_ns + 1
            os.utime(seed, ns=(newer, newer))
            build(4)

    def test_large_script_guard_settles_without_touching_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").touch()
            (root / "result").write_text("current")
            stamp = (root / "result").stat().st_mtime_ns
            (root / "Makefile").write_text(
                "all: result\nresult: seed\n\t@printf '%s' '" +
                "x" * 8000 + "' > $@\n")
            for invocation in range(2):
                result = subprocess.run([str(BINARY), "--ninja", "--adopt-current", "all"], cwd=root,
                                        capture_output=True, text=True, timeout=20)
                self.assertEqual(result.returncode, 0,
                                 result.stdout + result.stderr)
                self.assertEqual((root / "result").stat().st_mtime_ns, stamp)
                if invocation:
                    self.assertIn("no work to do", result.stdout)
            time.sleep(0.01)
            (root / "seed").write_text("changed")
            result = subprocess.run([str(BINARY), "--ninja", "--adopt-current", "all"], cwd=root,
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((root / "result").read_text(), "x" * 8000)

    def test_large_runtime_guard_with_multiple_sidecars(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                names = ["header_name_" + str(i).zfill(4) for i in range(512)]
                for name in names:
                    (root / name).touch()
                (root / "seed").write_text("ready")
                (root / "result").write_text("current")
                stamp = (root / "result").stat().st_mtime_ns
                (root / "Makefile").write_text(
                    "all: result\nresult: seed " + " ".join(names) + "\n"
                    "\t@printf '%s' '$(shell cat seed)' > $@\n")
                command = [str(BINARY), "--ninja", "--adopt-current",
                           *graph_flags(profile), "all"]
                for invocation in range(2):
                    result = subprocess.run(command, cwd=root,
                                            capture_output=True, text=True,
                                            timeout=20)
                    self.assertEqual(result.returncode, 0,
                                     result.stdout + result.stderr)
                    self.assertEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_old_depfile_addition_does_not_change_unused_automatic_inputs(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                (root / "header").touch()
                (root / "deps.mk").write_text("")
                (root / "Makefile").write_text(
                    "include deps.mk\nall: result\nresult: seed\n"
                    "\t@printf '%s' '$(shell cat seed)' > $@\n")
                command = [str(BINARY), "--ninja",
                           *graph_flags(profile), "all"]
                first = subprocess.run(command, cwd=root, capture_output=True,
                                       text=True, timeout=20)
                self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
                stamp = (root / "result").stat().st_mtime_ns
                (root / "deps.mk").write_text("result: header\n")
                second = subprocess.run(command, cwd=root, capture_output=True,
                                        text=True, timeout=20)
                self.assertEqual(second.returncode, 0, second.stdout + second.stderr)
                self.assertEqual((root / "result").stat().st_mtime_ns, stamp)
                time.sleep(0.01)
                (root / "header").write_text("changed")
                third = subprocess.run(command, cwd=root, capture_output=True,
                                       text=True, timeout=20)
                self.assertEqual(third.returncode, 0, third.stdout + third.stderr)
                self.assertNotEqual((root / "result").stat().st_mtime_ns, stamp)

    def test_pure_foreach_avoids_unrelated_context(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").touch()
            (root / "Makefile").write_text(
                "UNRELATED := " + "x" * 100000 + "\nall: result\n"
                "result: seed\n\t@printf '%s' '$(foreach n,one two,$(n))' > $@\n")
            result = subprocess.run([str(BINARY), "--ninja", "all"], cwd=root,
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((root / "result").read_text(), "one two")
            self.assertLess(sum(p.stat().st_size for p in root.rglob(
                ".kati_runtime-context-*")), 4096)

    def test_runtime_failure_cleanup(self):
        for precious in (False, True):
            with self.subTest(precious=precious), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("partial")
                (root / "Makefile").write_text(
                    (".PRECIOUS: result\n" if precious else "") +
                    ".DELETE_ON_ERROR:\nall: result\nresult: seed\n"
                    "\t@printf '%s' '$(shell cat seed)' > $@; exit 1\n")
                result = subprocess.run([str(BINARY), "--ninja", "all"], cwd=root,
                                        capture_output=True, text=True, timeout=20)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual((root / "result").exists(), precious)

    def test_deferred_info_preserves_literal_data(self):
        expected = "-e 100% 'quoted' $HOME \\literal\nnext\tline"
        for mode in ("direct", "ninja"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").touch()
                (root / "Makefile").write_text(
                    "define TEXT\n" + expected.replace("$", "$$") +
                    "\nendef\nall: result\nresult: seed\n"
                    "\t@$(info $(TEXT))printf done > $@\n")
                command = [str(BINARY), "all"] if mode == "direct" else [
                    str(BINARY), "--ninja", "all"]
                result = subprocess.run(command, cwd=root, capture_output=True,
                                        text=True, timeout=20)
                self.assertEqual(result.returncode, 0,
                                 result.stdout + result.stderr)
                self.assertIn(expected + "\n", result.stdout)

    def test_deferred_recursive_siblings_share_incremental_archive(self):
        # The parent only knows the bootstrap prerequisite. Later source
        # changes are visible inside both children, as with glibc's others
        # targets rebuilding a shared libc_pic archive.
        for profile in ("off", "default", "features"):
            for mode in ("direct", "build", "launcher", "raw"):
                for jobs in (1, 8):
                    with self.subTest(profile=profile, mode=mode, jobs=jobs), \
                            tempfile.TemporaryDirectory() as tmp:
                        root = Path(tmp)
                        (root / "source").write_text("clean")
                        (root / "Makefile").write_text(
                            ".PHONY: all a b c d e\nall: a b c d e\n"
                            "ready:\n\t@$(MAKE) -f child.mk\n"
                            "\t@printf ready > $@\n"
                            "invoke = $(MAKE) -f child.mk\n"
                            "simple := $(MAKE) -f child.mk\n"
                            "selected := invoke\n"
                            "a b c d e: ready\n"
                            "a:\n\t@test '$(shell cat ready)' = ready; $(invoke)\n"
                            "b:\n\t@$($(selected))\n"
                            "c:\n\t@$(MAKE) -f child.mk\n"
                            f"d:\n\t@{BINARY} -f child.mk CHANGED='$?'\n"
                            "e:\n\t@$(simple) READY='$(shell cat ready)'\n")
                        (root / "child.mk").write_text(
                            "all: shared.a\nshared.a: source\n"
                            "\t@python3 archive.py\n")
                        (root / "archive.py").write_text(
                            "from pathlib import Path\nimport time\n"
                            "lock = Path('archive.lock')\n"
                            "lock.mkdir()  # Fail if two children own the archive.\n"
                            "try:\n"
                            " time.sleep(.15)\n"
                            " Path('shared.a').write_text(Path('source').read_text())\n"
                            " with open('writes', 'a') as f: f.write('x')\n"
                            "finally:\n lock.rmdir()\n")

                        def run(command):
                            result = subprocess.run(command, cwd=root,
                                                    capture_output=True, text=True,
                                                    timeout=30)
                            self.assertEqual(result.returncode, 0,
                                             result.stdout + result.stderr)

                        options = [*graph_flags(profile),
                                   f"-j{jobs}", "all"]
                        if mode in ("launcher", "raw"):
                            run([str(BINARY), "--emit-ninja=.", *options])
                            command = (["sh", "./ninja.sh"] if mode == "launcher"
                                       else ["ninja"]) + [f"-j{jobs}", "all"]
                        else:
                            command = [str(BINARY)] + (
                                ["--ninja"] if mode == "build" else []) + options
                        run(command)
                        self.assertEqual((root / "shared.a").read_text(), "clean")
                        self.assertEqual((root / "writes").read_text(), "x")
                        time.sleep(.02)
                        (root / "source").write_text("incremental")
                        run(command)
                        self.assertEqual((root / "shared.a").read_text(), "incremental")
                        self.assertEqual((root / "writes").read_text(), "xx")
                        run(command)
                        self.assertEqual((root / "writes").read_text(), "xx")

    def test_runtime_consumers_overlap_within_job_limit(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "Makefile").write_text(
                    "all: a b\ngenerated:\n\t@printf ready > $@\n"
                    "a b: generated\n"
                    "\t@python3 worker.py '$(strip $(shell cat generated))' $@\n")
                (root / "worker.py").write_text(
                    "import fcntl, json, pathlib, sys, time\n"
                    "assert sys.argv[1] == 'ready'\n"
                    "def change(delta):\n"
                    " with open('counter', 'a+') as f:\n"
                    "  fcntl.flock(f, fcntl.LOCK_EX); f.seek(0)\n"
                    "  state=json.loads(f.read() or '[0,0,0]')\n"
                    "  state[0]+=delta; state[1]=max(state[0],state[1])\n"
                    "  state[2]+=delta>0\n"
                    "  f.seek(0); f.truncate(); json.dump(state,f); f.flush()\n"
                    "  return state\n"
                    "change(1)\n"
                    "deadline=time.monotonic()+5\n"
                    "while change(0)[2] < 2:\n"
                    " assert time.monotonic()<deadline, 'consumers serialized'\n"
                    " time.sleep(.01)\n"
                    "change(-1); pathlib.Path(sys.argv[2]).touch()\n")
                for command in ([str(BINARY), "--emit-ninja=.",
                                 *graph_flags(profile), "all"],
                                ["sh", "./ninja.sh", "-j2"]):
                    result = subprocess.run(command, cwd=root, capture_output=True,
                                            text=True, timeout=15)
                    self.assertEqual(result.returncode, 0,
                                     result.stdout + result.stderr)
                import json
                self.assertEqual(json.loads((root / "counter").read_text()),
                                 [0, 2, 2])

    def run_case(self, expression, expected, mode, profile, prefix=""):
        with tempfile.TemporaryDirectory(prefix="omktr-generated-read-") as tmp:
            root = Path(tmp)
            (root / "seed").write_text("dir/b dir/a other/b\n")
            (root / "Makefile").write_text(
                prefix + "transform = $(sort $(notdir $(1)))\n"
                "reader = $(shell cat $(1))\n"
                "selected = reader\n"
                "all: result\n"
                "generated: seed\n\t@cp $< $@\n"
                "result: generated\n"
                "\t@printf '%s' '" + expression + "' > $@\n")

            def run(*args):
                result = subprocess.run(
                    args, cwd=root, capture_output=True, text=True, timeout=15)
                self.assertEqual(result.returncode, 0,
                                 result.stdout + result.stderr)
                return result.stdout + result.stderr

            flags = graph_flags(profile)
            if mode == "ninja":
                output = run(str(BINARY), "--emit-ninja=.", *flags, "all")
                self.assertFalse((root / "generated").exists())
                self.assertFalse((root / "effect").exists())
                run("sh", "./ninja.sh", "-j2")
            else:
                run(str(BINARY), *flags, "all")
            self.assertEqual((root / "result").read_text(), expected)
            if mode == "ninja":
                self.assertNotIn("No such file", output)
                stamp = (root / "result").stat().st_mtime_ns
                run("sh", "./ninja.sh", "-j2")
                self.assertEqual((root / "result").stat().st_mtime_ns, stamp)
                sidecars = list(root.glob(".kati_runtime-*"))
                self.assertTrue(sidecars)
                for sidecar in sidecars:
                    sidecar.chmod(0o600)  # Deliberately break an immutable object.
                    sidecar.write_bytes(b"corrupt")
                (root / "result").unlink()
                failed = subprocess.run(
                    ["sh", "./ninja.sh", "-j2"], cwd=root,
                    capture_output=True, text=True, timeout=15)
                self.assertNotEqual(failed.returncode, 0)
                self.assertIn("regenerate", failed.stdout + failed.stderr)

    def check_expression(self, expression, expected, prefix=""):
        for profile in ("off", "default", "features"):
            for mode in ("direct", "ninja"):
                with self.subTest(profile=profile, mode=mode):
                    self.run_case(expression, expected, mode, profile, prefix)

    def test_quoted_component_contents(self):
        self.check_expression("$(shell cat generated)", "dir/b dir/a other/b")

    def test_runtime_automatic_prerequisite_lists(self):
        self.check_expression("$+:$^:$<:$|:$(shell cat generated)",
                              "generated:generated:generated::dir/b dir/a other/b")

    def test_wildcard_observes_completed_producer(self):
        self.check_expression("$(if $(wildcard generated),ready,missing)",
                              "ready")

    def test_realpath_observes_completed_producer(self):
        self.check_expression("$(if $(realpath generated),ready,missing)",
                              "ready")

    def test_realpath_of_missing_path_is_empty(self):
        self.check_expression("$(if $(realpath absent),present,missing)",
                              "missing")

    def test_dense_shared_sources_preserve_automatic_variables(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                names = ["header_" + str(i).zfill(4) for i in range(256)]
                for name in names:
                    (root / name).write_text("header")
                inputs = " ".join(names + [names[0]])
                unique = " ".join(names)
                (root / "Makefile").write_text(
                    "all: a b\na b: " + inputs + "\n"
                    "\t@printf '%s' '$+|$^' > $@\n" +
                    "".join(name + ":\n" for name in names))
                command = [str(BINARY), "--ninja",
                           *graph_flags(profile), "all"]
                for invocation in range(2):
                    result = subprocess.run(command, cwd=root,
                                            capture_output=True, text=True,
                                            timeout=20)
                    self.assertEqual(result.returncode, 0,
                                     result.stdout + result.stderr)
                    for name in ("a", "b"):
                        self.assertEqual((root / name).read_text(),
                                         inputs + "|" + unique)

    def test_per_recipe_normalized_automatic_inputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("a", "b", "c", "order"):
                (root / name).touch()
                os.utime(root / name, (100, 100))
            (root / "Makefile").write_text(
                "selected = inputs\ninputs = $^|$+|$|\nall: first second\n"
                "first: ./a b ./a | order\nsecond: c ./a | b\n"
                "first second:\n\t@printf '%s' '$(call $(selected))' > $@\n")
            for mode in ([], ["--ninja"]):
                run = subprocess.run([str(BINARY), *mode, "-j4", "all"], cwd=root,
                                     capture_output=True, text=True, timeout=20)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                for output, expected in (("first", "a b|a b a|order"),
                                         ("second", "c a|c a|b")):
                    self.assertEqual((root / output).read_text(), expected)
                    (root / output).unlink()

    def test_runtime_context_invalidation(self):
        for profile in ("off", "default", "features"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "seed").write_text("ready")
                # Isolate command identity from input freshness on hosts
                # whose wall clock can move backwards between file writes.
                os.utime(root / "seed", (100, 100))
                (root / "Makefile").write_text(
                    "include vars.mk\nall: result\nresult: seed\n"
                    "\t@printf '%s' '$(WORD):$(shell cat seed)' > $@\n")
                command = [str(BINARY), "--ninja",
                           *graph_flags(profile), "all"]

                def build(word, unrelated):
                    (root / "vars.mk").write_text(
                        "WORD = " + word + "\nUNRELATED = " + unrelated + "\n")
                    result = subprocess.run(command, cwd=root,
                                            capture_output=True, text=True,
                                            timeout=20)
                    self.assertEqual(result.returncode, 0,
                                     result.stdout + result.stderr)

                build("first", "one")
                original = (root / "result").stat().st_mtime_ns
                build("first", "two")
                self.assertEqual((root / "result").stat().st_mtime_ns, original)
                build("second", "two")
                self.assertEqual((root / "result").read_text(), "second:ready")
                settled = (root / "result").stat().st_mtime_ns
                result = subprocess.run(command, cwd=root, capture_output=True,
                                        text=True, timeout=20)
                self.assertEqual(result.returncode, 0,
                                 result.stdout + result.stderr)
                self.assertEqual((root / "result").stat().st_mtime_ns, settled)

    def test_unused_runtime_expression_and_context_corruption_are_rejected(self):
        import struct

        def pack(fields):
            return b"".join(struct.pack("<Q", len(x)) + x for x in fields)

        def parts(data):
            result = []
            while data:
                length = struct.unpack_from("<Q", data)[0]
                result.append(data[8:8 + length])
                data = data[8 + length:]
            return result

        def cache(payload):
            checksum = 14695981039346656037
            for byte in payload:
                checksum = ((checksum ^ byte) * 1099511628211) & ((1 << 64) - 1)
            return pack([b"OMKTR_GRAPH1", str(checksum).encode(), payload])

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "seed").write_text("ready")
            (root / "Makefile").write_text(
                "selected = reader\nreader = $(shell cat seed)\n"
                "UNUSED = $(never_used)\nall: result\nresult: seed\n"
                "\t@printf '%s' '$(call $(selected))' > $@\n")
            subprocess.run([str(BINARY), "--emit-ninja=.", "-j32", "all"], cwd=root,
                           capture_output=True, check=True, timeout=30)
            sidecar = next(p for p in root.glob(".kati_runtime-*")
                           if not p.name.startswith((".kati_runtime-context-",
                                                     ".kati_runtime-reads-")))
            runtime_inputs = root / parts(parts(sidecar.read_bytes())[2])[4].decode()
            context = root / parts(parts(runtime_inputs.read_bytes())[2])[2].decode()
            original = context.read_bytes()
            definitions = parts(parts(original)[2])
            for i, definition in enumerate(definitions):
                fields = parts(definition)
                if fields[0] == b"UNUSED":
                    fields[3] = pack([b"unknown-expression-kind"])
                    definitions[i] = pack(fields)
                    break
            else:
                self.fail("Unused definition missing from full runtime context")
            context.chmod(0o600)  # Fault injection into a sealed object.
            for broken in (original[:-1], original + b"trailing",
                           b"\xff" * 8 + original[8:], cache(pack(definitions))):
                context.write_bytes(broken)
                result = subprocess.run([str(BINARY), "--internal-evaluate-recipe",
                                         str(sidecar)], cwd=root, capture_output=True,
                                        text=True, timeout=30)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("regenerate the Ninja graph", result.stderr)
                self.assertFalse((root / "result").exists())
            context.write_bytes(original)
            subprocess.run([str(BINARY), "--internal-evaluate-recipe", str(sidecar)],
                           cwd=root, capture_output=True, check=True, timeout=30)
            self.assertEqual((root / "result").read_text(), "ready")

    def test_lazy_runtime_symbols_and_recursive_values(self):
        definitions = "".join(f"UNUSED{i} = $(missing{i})tail{i}\n" for i in range(3000))
        self.check_expression(
            "$(words $(filter UNUSED%,$(.VARIABLES))):"
            "$(words $(filter UNUSED%,$(.KATI_SYMBOLS))):"
            "$(flavor UNUSED1):$(origin UNUSED1):$(UNUSED1):"
            "$(call transform,$(shell cat generated))",
            "3000:3000:recursive:file:tail1:a b", definitions)

    def test_installer_transform(self):
        self.check_expression(
            "$(call transform,$(shell cat generated))", "a b")

    def test_foreach_directory_transform(self):
        self.check_expression(
            "$(sort $(foreach entry,$(shell cat generated),$(dir $(entry))))",
            "dir/ other/")

    def test_computed_macro_read(self):
        self.check_expression(
            "$(call transform,$(call $(selected),generated))", "a b")

    def test_recipe_effects_and_automatic_variables(self):
        self.check_expression(
            "$(eval LOCAL := ready)$(file >effect,$(LOCAL))"
            "$(LOCAL):$@:$<:$(call transform,$(shell cat generated))",
            "ready:result:generated:a b")

    def test_oneshell_target_specific_context(self):
        self.check_expression(
            "$(flavor WORD):$(origin WORD):$(WORD):"
            "$(call transform,$(shell cat generated))",
            "simple:file:target:a b",
            ".ONESHELL:\nresult: WORD := target\n")

    def test_target_export_reaches_recipe_process(self):
        self.check_expression(
            "$(call transform,$(shell cat generated))'\"$$WORD\"'",
            "a bresult", "result: export WORD = $@\n")


if __name__ == "__main__":
    unittest.main()

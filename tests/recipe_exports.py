#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Export evaluation boundaries, with expectations checked against GNU 4.4.1."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from graph_features import ALL_FEATURES

BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()
MODES = (
    ("direct", ()),
    ("direct-features", ALL_FEATURES),
    ("build-default", ("--ninja",)),
    ("build-features", ("--ninja", *ALL_FEATURES)),
    ("ninja-default", ("--emit-ninja=.",)),
    ("ninja-features", ("--emit-ninja=.", *ALL_FEATURES)),
    ("raw-features", ("--emit-ninja=.", *ALL_FEATURES)),
)


class RecipeExports(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="omktr-exports-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def modes(self, source, before=None, environment=None, assignments=(),
              unset_environment=(), adopt=False):
        for name, options in MODES:
            with self.subTest(mode=name):
                root = self.root / name
                root.mkdir()
                (root / "Makefile").write_text(source)
                if before:
                    before(root)
                env = dict(os.environ, **(environment or {}))
                env.pop("MAKEFLAGS", None)
                env.pop("MAKEOVERRIDES", None)
                for variable in unset_environment:
                    env.pop(variable, None)
                if adopt and not name.startswith("direct"):
                    options = (*options, "--adopt-current")
                command = [str(BINARY), *options, "-j4", *assignments, "all"]

                def invoke(environment_update=None):
                    env.update(environment_update or {})
                    result = subprocess.run(command, cwd=root, env=env, text=True,
                                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                            timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout)
                    if "--emit-ninja=." in options:
                        launcher = (["ninja", "-f", "build.ninja", "-j4"] if name.startswith("raw-")
                                    else ["sh", "./ninja.sh", "-j4"])
                        result = subprocess.run(launcher, cwd=root, env=env, text=True,
                                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                                timeout=30)
                        self.assertEqual(result.returncode, 0, result.stdout)

                invoke()
                yield root, invoke

    def test_literal_leaves_recheck_scoped_exports(self):
        (self.root / "Makefile").write_text(
            "export LABEL := global\nall: a b c d e\n"
            "a:\n\t@:\nb:\n\t@printf b > b\nc:\n\t@:\n"
            "d: LABEL = $(shell printf x >> effects; printf local)\n"
            "d:\n\t@printenv LABEL > d\ne:\n\t@printenv LABEL > e\n")
        stats = self.root / "stats.jsonl"
        subprocess.run([str(BINARY), "--emit-ninja=.", f"--stats-json={stats}", "all"],
                       cwd=self.root, env={"PATH": os.environ["PATH"]}, check=True)
        hits = sum(json.loads(line).get("counters", {}).get(
            "recipe.static_inspection_hits", 0) for line in stats.read_text().splitlines())
        self.assertGreater(hits, 0)
        self.assertFalse((self.root / "effects").exists())
        subprocess.run(["ninja", "-j4", "all"], cwd=self.root, check=True)
        self.assertEqual((self.root / "effects").read_text(), "x")
        self.assertEqual((self.root / "b").read_text(), "b")
        self.assertEqual((self.root / "d").read_text(), "local\n")
        self.assertEqual((self.root / "e").read_text(), "global\n")

    def test_silent_noops_still_expand_changed_exports(self):
        source = ("export VALUE := plain\n.PHONY: all a b c\nall: c\n"
                  "a:\n\t@:\nb: a\n\t@:\n"
                  "c: b\n\t@$(eval export VALUE = $$(shell printf x >> effects)):\n")
        for root, _ in self.modes(source):
            self.assertEqual((root / "effects").read_text(), "x")

    def test_two_recipe_lines_share_one_export_expansion(self):
        source = ("export VALUE = $(shell printf x >> counter; printf value)\n"
                  ".PHONY: all\nall:\n"
                  "\t@printf '%s\\n' \"$$VALUE\" > result\n"
                  "\t@printf '%s\\n' \"$$VALUE\" >> result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "counter").read_text(), "x")
            self.assertEqual((root / "result").read_text(), "value\nvalue\n")
            invoke()
            self.assertEqual((root / "counter").read_text(), "xx")

    def test_up_to_date_target_does_not_expand_exports(self):
        source = ("export VALUE = $(shell printf x >> counter; printf value)\n"
                  "all: input\n\t@printf '%s' \"$$VALUE\" > $@\n")

        def before(root):
            (root / "input").touch()
            (root / "all").write_text("original")

        for root, invoke in self.modes(source, before, adopt=True):
            self.assertFalse((root / "counter").exists())
            invoke()
            self.assertFalse((root / "counter").exists())
            self.assertEqual((root / "all").read_text(), "original")

    def test_shell_function_and_recipe_have_distinct_environments(self):
        source = ("export VALUE = $(shell printf x >> counter; printf value)\n"
                  "export LABEL := hello\n.PHONY: all\nall:\n"
                  "\t@printf '%s' '$(shell printf %s \"$$LABEL\")' > result\n")
        for root, _ in self.modes(source):
            self.assertEqual((root / "counter").read_text(), "xx")
            self.assertEqual((root / "result").read_text(), "hello")

    def test_inherited_name_stays_exported_after_makefile_reassignment(self):
        source = "LABEL := changed\n.PHONY: all\nall:\n\t@printf '%s' \"$$LABEL\" > result\n"
        for root, _ in self.modes(source, environment={"LABEL": "original"}):
            self.assertEqual((root / "result").read_text(), "changed")

    def test_bare_export_and_unexport_define_empty_simple_variables(self):
        source = ("undefine DECLARED_EXPORT\nundefine DECLARED_UNEXPORT\n"
                  "undefine DECLARED_CONDITIONAL\n"
                  "export DECLARED_EXPORT\nunexport DECLARED_UNEXPORT\n"
                  "DECLARED_EXPORT ?= fallback\nDECLARED_UNEXPORT ?= fallback\n"
                  "export DECLARED_CONDITIONAL ?= fallback\n"
                  ".PHONY: all\nall:\n"
                  "\t@printf '%s|%s|%s|%s|%s|%s|%s|%s|%s' "
                  "'$(origin DECLARED_EXPORT)' '$(flavor DECLARED_EXPORT)' '$(DECLARED_EXPORT)' "
                  "'$(origin DECLARED_UNEXPORT)' '$(flavor DECLARED_UNEXPORT)' '$(DECLARED_UNEXPORT)' "
                  "\"$${DECLARED_EXPORT-absent}\" \"$${DECLARED_UNEXPORT-absent}\" "
                  "'$(DECLARED_CONDITIONAL)' > result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "result").read_text(),
                             "file|simple||file|simple|||absent|fallback")
            invoke()
            self.assertEqual((root / "result").read_text(),
                             "file|simple||file|simple|||absent|fallback")

    def test_bare_declarations_track_new_caller_values(self):
        source = ("export CALLER_EXPORT\nunexport CALLER_UNEXPORT\n"
                  ".PHONY: all\nall:\n\t@printf '%s|%s|%s|%s' "
                  "'$(CALLER_EXPORT)' '$(CALLER_UNEXPORT)' "
                  "\"$${CALLER_EXPORT-absent}\" \"$${CALLER_UNEXPORT-absent}\" > result\n")
        for root, invoke in self.modes(
                source, unset_environment=("CALLER_EXPORT", "CALLER_UNEXPORT")):
            self.assertEqual((root / "result").read_text(), "|||absent")
            invoke({"CALLER_EXPORT": "second", "CALLER_UNEXPORT": "third"})
            self.assertEqual((root / "result").read_text(), "second|third|second|absent")

    def test_bare_declarations_preserve_readonly_undefined_builtin(self):
        source = ("export .SHELLSTATUS\nunexport .SHELLSTATUS\n"
                  "RESULT := $(shell exit 7)\n.PHONY: all\nall:\n"
                  "\t@printf '%s' '$(.SHELLSTATUS)' > result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "result").read_text(), "7")
            invoke()
            self.assertEqual((root / "result").read_text(), "7")

    def test_undefine_removes_a_bare_export_definition(self):
        source = ("undefine TO_CLEAR\nexport TO_CLEAR\nundefine TO_CLEAR\n"
                  ".PHONY: all\nall:\n\t@printf '%s|%s|%s' "
                  "'$(origin TO_CLEAR)' '$(flavor TO_CLEAR)' "
                  "\"$${TO_CLEAR-absent}\" > result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "result").read_text(), "undefined|undefined|absent")
            invoke()
            self.assertEqual((root / "result").read_text(), "undefined|undefined|absent")

    def test_export_before_assignment_survives_recursive_reentry(self):
        source = ("ifeq ($(EXPORT_REENTER),)\nundefine EXPORT_DIRECTORY\n"
                  "export EXPORT_DIRECTORY\nexport EXPORT_REENTER := 1\n"
                  ".PHONY: all\nall:\n"
                  "\t@$(MAKE) --no-print-directory -f Makefile all\n"
                  "else\nEXPORT_DIRECTORY := $(CURDIR)/source\n"
                  ".PHONY: all\nall:\n"
                  "\t@$(MAKE) --no-print-directory -f source/Driver.mk obj=config defconfig\n"
                  "endif\n")

        def before(root):
            (root / "source/config").mkdir(parents=True)
            (root / "source/Driver.mk").write_text(
                "src := $(EXPORT_DIRECTORY)/$(obj)\ninclude $(wildcard $(src)/Makefile)\n")
            (root / "source/config/Makefile").write_text(
                ".PHONY: defconfig\ndefconfig:\n\t@printf configured > result\n")

        for root, invoke in self.modes(source, before, environment={"EXPORT_REENTER": ""}):
            self.assertEqual((root / "result").read_text(), "configured")
            invoke()
            self.assertEqual((root / "result").read_text(), "configured")

    def test_eval_export_uses_existing_target_scope_without_defining_global(self):
        source = ("undefine EXPORTED_SCOPE\nundefine UNEXPORTED_SCOPE\n"
                  ".PHONY: all exported unexported after\nall: after\n"
                  "exported: EXPORTED_SCOPE := target\nexported:\n"
                  "\t@$(eval export EXPORTED_SCOPE)printf '%s|%s|%s|%s' "
                  "'$(EXPORTED_SCOPE)' '$(origin EXPORTED_SCOPE)' '$(flavor EXPORTED_SCOPE)' "
                  "\"$${EXPORTED_SCOPE-absent}\" > exported-result\n"
                  "unexported: UNEXPORTED_SCOPE := target\nunexported:\n"
                  "\t@$(eval unexport UNEXPORTED_SCOPE)printf '%s|%s|%s|%s' "
                  "'$(UNEXPORTED_SCOPE)' '$(origin UNEXPORTED_SCOPE)' '$(flavor UNEXPORTED_SCOPE)' "
                  "\"$${UNEXPORTED_SCOPE-absent}\" > unexported-result\n"
                  "after: exported unexported\n\t@printf '%s|%s|%s|%s' "
                  "'$(origin EXPORTED_SCOPE)' '$(origin UNEXPORTED_SCOPE)' "
                  "'$(EXPORTED_SCOPE)' '$(UNEXPORTED_SCOPE)' > global-result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "exported-result").read_text(), "target|file|simple|target")
            self.assertEqual((root / "unexported-result").read_text(), "target|file|simple|absent")
            self.assertEqual((root / "global-result").read_text(), "undefined|undefined||")
            invoke()
            self.assertEqual((root / "global-result").read_text(), "undefined|undefined||")

    def test_undefined_inherited_name_is_absent_from_shell_and_recipe(self):
        source = ("undefine LABEL\n.PHONY: all\nall:\n"
                  "\t@printf '%s:%s' '$(shell printf '%s' \"$${LABEL-unset}\")' "
                  "\"$${LABEL-unset}\" > result\n")
        for root, invoke in self.modes(source, environment={"LABEL": "caller"}):
            self.assertEqual((root / "result").read_text(), "unset:unset")
            invoke()
            self.assertEqual((root / "result").read_text(), "unset:unset")

    def test_reassignment_after_undefine_does_not_restore_inherited_export(self):
        source = ("undefine LABEL\nLABEL = changed\n.PHONY: all\nall:\n"
                  "\t@printf '%s:%s' '$(shell printf '%s' \"$${LABEL-unset}\")' "
                  "\"$${LABEL-unset}\" > result\n")
        for root, invoke in self.modes(source, environment={"LABEL": "caller"}):
            self.assertEqual((root / "result").read_text(), "unset:unset")
            invoke()
            self.assertEqual((root / "result").read_text(), "unset:unset")

    def test_explicit_export_restores_reassigned_undefined_inherited_name(self):
        source = ("undefine LABEL\nLABEL = changed\nexport LABEL\n"
                  ".PHONY: all\nall:\n"
                  "\t@printf '%s:%s' '$(shell printf '%s' \"$${LABEL-unset}\")' "
                  "\"$${LABEL-unset}\" > result\n")
        for root, invoke in self.modes(source, environment={"LABEL": "caller"}):
            self.assertEqual((root / "result").read_text(), "changed:changed")
            invoke()
            self.assertEqual((root / "result").read_text(), "changed:changed")

    def test_unexported_inherited_name_is_absent_from_shell_and_recipe(self):
        source = ("unexport LABEL\n.PHONY: all\nall:\n"
                  "\t@printf '%s:%s' '$(shell printf '%s' \"$${LABEL-unset}\")' "
                  "\"$${LABEL-unset}\" > result\n")
        for root, invoke in self.modes(source, environment={"LABEL": "caller"}):
            self.assertEqual((root / "result").read_text(), "unset:unset")
            invoke()
            self.assertEqual((root / "result").read_text(), "unset:unset")

    def test_target_unexport_overrides_global_and_preserves_siblings(self):
        source = ("export FLAG := global\n.PHONY: all a b c d\nall: a c d\n"
                  "a: unexport FLAG := local\na: b\n"
                  "b: export FLAG := again\n"
                  "c: unexport FLAG := local\nc: export FLAG := another\n"
                  "a b c d:\n\t@printf '%s|%s' '$(FLAG)' \"$${FLAG-unset}\" > $@\n")
        for root, invoke in self.modes(source, environment={"FLAG": "caller"}):
            for repeat in (False, True):
                if repeat:
                    invoke()
                for name, expected in (("a", "local|unset"), ("b", "again|again"),
                                       ("c", "another|another"), ("d", "global|global")):
                    self.assertEqual((root / name).read_text(), expected)

    def test_export_all_preserves_explicit_unexport(self):
        source = (".EXPORT_ALL_VARIABLES:\nunexport LABEL\nLABEL := file\n"
                  ".PHONY: all\nall:\n"
                  "\t@printf '%s:%s' '$(shell printf '%s' \"$${LABEL-unset}\")' "
                  "\"$${LABEL-unset}\" > result\n")
        for root, invoke in self.modes(source, environment={"LABEL": "caller"}):
            self.assertEqual((root / "result").read_text(), "unset:unset")
            invoke()
            self.assertEqual((root / "result").read_text(), "unset:unset")

    def test_explicit_export_reference_does_not_recursively_expand_environment(self):
        source = ("export VALUE = $(shell printf x >> counter; printf value)\n"
                  ".PHONY: all\nall:\n"
                  "\t@printf '%s' '$(VALUE)' > result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "counter").read_text(), "xx")
            self.assertEqual((root / "result").read_text(), "value")
            invoke()
            self.assertEqual((root / "counter").read_text(), "xxxx")
            self.assertEqual((root / "result").read_text(), "value")

    def test_command_line_variable_is_exported_to_deferred_ordinary_recipe(self):
        source = (".PHONY: all\nall:\n"
                  "\t@printf '%s/%s' '$(shell printf marker)' \"$$VALUE\" > result\n")
        for root, invoke in self.modes(source, assignments=("VALUE=commandline",)):
            self.assertEqual((root / "result").read_text(), "marker/commandline")
            invoke()
            self.assertEqual((root / "result").read_text(), "marker/commandline")

    def test_recipe_expansion_finishes_before_environment_capture(self):
        source = ("export VALUE = $(word 1,$(ITEMS))\nITEMS = first\n.PHONY: all\nall:\n"
                  "\t@printf '%s' '$(eval ITEMS=second)' > result\n"
                  "\t@printf '%s' \"$$VALUE\" >> result\n")
        for root, _ in self.modes(source):
            self.assertEqual((root / "result").read_text(), "second")

    def test_exported_shell_definition_uses_inherited_value_to_break_recursion(self):
        source = ("export VALUE = $(shell printf '%s' \"$$VALUE\")\n.PHONY: all\nall:\n"
                  "\t@printf '%s' \"$$VALUE\" > result\n")
        for root, _ in self.modes(source, environment={"VALUE": "caller"}):
            self.assertEqual((root / "result").read_text(), "caller")

    def test_computed_export_name_is_evaluated_once(self):
        source = ("NAME = $(shell printf n >> names; printf VALUE)\n"
                  "export $(NAME) = result\n.PHONY: all\nall:\n"
                  "\t@printf '%s' \"$$VALUE\" > result\n")
        for root, _ in self.modes(source):
            self.assertEqual((root / "names").read_text(), "n")
            self.assertEqual((root / "result").read_text(), "result")

    def test_export_override_keeps_both_directives(self):
        source = ("export override VALUE = file\n.PHONY: all\nall:\n"
                  "\t@printf '%s' \"$$VALUE\" > result\n")
        for root, _ in self.modes(source, assignments=("VALUE=command-line",)):
            self.assertEqual((root / "result").read_text(), "file")

    def test_target_export_values_do_not_leak_between_parallel_recipes(self):
        source = (".PHONY: all\nall: a b\na b: export VALUE = $@\n"
                  "a b:\n\t@printf '%s' \"$$VALUE\" > $@\n")
        for root, _ in self.modes(source, environment={"VALUE": "caller"}):
            self.assertEqual((root / "a").read_text(), "a")
            self.assertEqual((root / "b").read_text(), "b")

    def test_multiline_export_survives_mixed_noop_and_real_recipe_lines(self):
        source = ("define VALUE\nfirst\nsecond\nendef\nexport VALUE\n"
                  ".PHONY: all\nall:\n\t@:\n"
                  "\t@printf '%s' \"$$VALUE\" > result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "result").read_text(), "first\nsecond")
            invoke()
            self.assertEqual((root / "result").read_text(), "first\nsecond")

    def test_custom_shell_startup_receives_target_exports_for_all_script_sizes(self):
        source = ("SHELL := ./wrapper\n.PHONY: all tiny medium large\n"
                  "all: tiny medium large\n"
                  "tiny: export LABEL := tiny\n"
                  "medium: export LABEL := medium\n"
                  "large: export LABEL := large\n"
                  "tiny:\n\t@:\n"
                  "medium:\n\t@printf '%s' '" + "x" * 6000 + "' > /dev/null\n"
                  "large:\n\t@printf '%s' '" + "x" * 150000 + "' > /dev/null\n")

        def before(root):
            wrapper = root / "wrapper"
            wrapper.write_text('#!/bin/sh\nprintf "%s\\n" "$LABEL" >> startup\n'
                               'exec /bin/sh "$@"\n')
            wrapper.chmod(0o755)

        for root, invoke in self.modes(source, before, environment={"LABEL": "caller"}):
            self.assertEqual(sorted((root / "startup").read_text().splitlines()),
                             ["large", "medium", "tiny"])
            invoke()
            self.assertEqual(sorted((root / "startup").read_text().splitlines()),
                             ["large", "large", "medium", "medium", "tiny", "tiny"])

    def test_large_static_recipe_preserves_global_export_bytes(self):
        source = ("export LABEL := alpha: beta$$gamma\n.PHONY: all\nall:\n"
                  "\t@printf '%s' '" + "x" * 150000 + "' > payload\n"
                  "\t@printf '%s' \"$$LABEL\" > result\n")
        for root, invoke in self.modes(source):
            self.assertEqual((root / "result").read_text(), "alpha: beta$gamma")
            self.assertEqual((root / "payload").stat().st_size, 150000)
            invoke()
            self.assertEqual((root / "result").read_text(), "alpha: beta$gamma")

    def test_raw_ninja_keeps_assigned_export_equal_to_generation_environment(self):
        for assignment in ("file", "command-line", "target"):
            with self.subTest(assignment=assignment):
                root = self.root / assignment
                root.mkdir()
                definition = {"file": "LABEL := hello\n", "command-line": "",
                              "target": "all: LABEL := hello\n"}[assignment]
                (root / "Makefile").write_text(definition + ".PHONY: all\nall:\n"
                                               "\t@printf '%s' \"$$LABEL\" > result\n")
                arguments = ["LABEL=hello"] if assignment == "command-line" else []
                generated = subprocess.run([str(BINARY), "--emit-ninja=.", *arguments, "all"],
                    cwd=root, env=dict(os.environ, LABEL="hello"), text=True,
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
                self.assertEqual(generated.returncode, 0, generated.stdout)
                built = subprocess.run(["ninja", "-f", "build.ninja", "-j4"], cwd=root,
                    env=dict(os.environ, LABEL="changed"), text=True,
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
                self.assertEqual(built.returncode, 0, built.stdout)
                self.assertEqual((root / "result").read_text(), "hello")


if __name__ == "__main__":
    unittest.main()

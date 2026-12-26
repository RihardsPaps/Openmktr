#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Behavior of fast argument expansion in direct and generated builds."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

REPLAY = "--internal-enable-graph-optimization=statement_replay"


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()


class ArgumentExpansion(unittest.TestCase):
    def check_expansion(self, definitions, expected):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "Makefile").write_text(
                definitions + "\n.PHONY: all\nall:\n"
                "\t@printf '%s' '$(result)' > output\n")
            env = os.environ.copy()
            for key in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL"):
                env.pop(key, None)
            for flags in ([], ["--ninja"], ["--ninja", REPLAY], ["--ninja", REPLAY]):
                with self.subTest(flags=flags):
                    run = subprocess.run(
                        [str(BINARY), *flags, "-j4", "all"], cwd=root, env=env,
                        text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                        timeout=30)
                    self.assertEqual(run.returncode, 0, run.stdout)
                    self.assertEqual((root / "output").read_text(), expected, run.stdout)
                    (root / "output").unlink()

    def test_final_operand_sees_mutations_and_is_read_once(self):
        self.check_expansion(
            "items := stale\n"
            "selected := $(filter $(eval items := one two one)o%,$(items))\n"
            "excluded := $(filter-out o%,$(items))\n"
            "converted := $(subst two,$(eval items := two two)2,$(items))\n"
            "deferred = $(eval calls += read)$(items)\n"
            "patterns := $(patsubst t%,T%,$(deferred))\n"
            "result := $(selected)|$(excluded)|$(converted)|$(patterns)|$(calls)\n",
            "one one|two|2 2|Two Two|read")

    def test_nested_calls_hide_then_restore_outer_arguments(self):
        self.check_expansion(
            "inner = $(0):$(1):$(2):$(10):$(11)\n"
            "outer = $(call inner,$(2)):$(0):$(1):$(10):$(11)\n"
            "item := original\n"
            "result := $(foreach item,x y,$(call outer,$(item),b,c,d,e,f,g,h,i,j,k))"
            "|$(item)|$(call inner)\n",
            "inner:b::::outer:x:j:k inner:b::::outer:y:j:k|original|inner::::")

    def test_nested_arguments_can_grow_storage_before_binding(self):
        many = ",".join(str(i) for i in range(1, 101))
        self.check_expansion(
            "leaf = $(0)/$(1)/$(100)\n"
            "pair = $(1):$(2):$(3):$(100)\n"
            "wrap = $(call pair,$(1),$(call leaf," + many + "),$(2))|$(0)/$(1)\n"
            "result := $(call wrap,a,b)\n",
            "a:leaf/1/100:b:|wrap/a")

    def test_immediate_operands_follow_reassignment(self):
        self.check_expansion(
            "path := x/y.cc\n"
            "op := strip_path\n"
            "strip_path = $(strip $(1))\n"
            "result := $(dir $(path))|$(notdir $(path))|$(suffix $(path))|"
            "$(basename $(path))|$(findstring y,$(path))|$(addprefix a/,$(path))|"
            "$(if $(path),$(eval path := z)$(call $(op),  $(path)  ),wrong)\n",
            "x/|y.cc|.cc|x/y|y|a/x/y.cc|z")

    def test_large_filter_results_follow_mutation_and_scope(self):
        padding = " ".join(f"noise{i}" for i in range(300))
        self.check_expansion(
            f"padding := {padding}\n"
            "items := $(padding) tag:one\n"
            "query = $(filter $(eval reads += x)tag:%,$(items))\n"
            "before := left$(query)|right$(query)\n"
            "items += $(eval during := $(query))tag:two\n"
            "after := $(query)\n"
            "items := $(padding) tag:new\n"
            "scoped = $(filter tag:%,$(1))\n"
            "loop := $(foreach n,a b a,$(call scoped,$(padding) tag:$(n)))\n"
            "result := $(before)|$(during)|$(after)|$(query)|$(reads)|$(loop)\n",
            "lefttag:one|righttag:one|tag:one|tag:one tag:two|tag:new|"
            "x x x x x|tag:a tag:b tag:a")

    def test_indexed_filters_keep_input_order_duplicates_and_empty_stems(self):
        modules = [f"mod{i}" for i in range(80)]
        paths = [f"{m}/{file}" for file in ("z.c", "a.h", ".c", "z.c")
                 for m in modules]
        self.check_expansion(
            "files := " + "  \t".join(paths) + "\n"
            "modules := " + " ".join(modules) + "\n"
            "groups := $(foreach m,$(modules),$(filter $(m)/%.c,$(files)))\n"
            "exact := $(filter mod21/z.c,$(files))\n"
            "broad := $(filter mod%,$(files))\n"
            "before := $(filter mod17/%,$(files))\n"
            "files += mod17/new\n"
            "result := $(groups)|$(exact)|$(words $(broad))|$(before)|"
            "$(filter mod17/%,$(files))|$(filter missing/%,$(files))\n",
            " ".join(f"{m}/{file}" for m in modules for file in ("z.c", ".c", "z.c"))
            + "|mod21/z.c mod21/z.c|320|mod17/z.c mod17/a.h mod17/.c mod17/z.c|"
            "mod17/z.c mod17/a.h mod17/.c mod17/z.c mod17/new|")

    def test_word_positions_follow_argument_evaluation_and_rebinding(self):
        items = [f"item{i}" for i in range(400)]
        self.check_expansion(
            "items := " + " \t ".join(items) + "   \n"
            "early := $(wordlist 2,3,$(items))\n"
            "last := $(foreach n,1 2 3 4 5 6 7 8,$(word 400,$(items)))\n"
            "slice := $(wordlist 398,410,$(items))\n"
            "empty := $(word 401,$(items))$(wordlist 98,97,$(items))\n"
            "count := $(words $(items))\n"
            "items += $(word 399,$(items))\n"
            "append := $(word 401,$(items))\n"
            "changed := $(word $(eval items := new)1,$(items))\n"
            "deferred = $(eval calls += x)$(items) two\n"
            "result := $(early)|$(last)|$(slice)|$(empty)|$(count)|$(append)|$(changed)|"
            "$(firstword $(deferred))|$(lastword $(deferred))|"
            "$(wordlist 1,2,$(deferred))|$(words $(deferred))|$(calls)\n",
            "item1 \t item2|" + " ".join(["item399"] * 8)
            + "|item397 \t item398 \t item399||400|item398|new|new|two|new two|2|x x x x")

    def test_large_literal_and_wildcard_filters(self):
        names = [f"file{i}.o" for i in range(100)]
        files = names[::-1] + ["file2.o", "main.c", "file1.o", "main.c"]
        literals = names[::2] + ["file2.o"]
        selected = set(literals) | {"main.c"}
        self.check_expansion(
            "files := " + " ".join(files) + "\n"
            "patterns := " + " ".join(literals) + " %.c m%n.c\n"
            "result := $(filter $(patterns),$(files))|"
            "$(filter-out $(patterns),$(files))\n",
            " ".join(x for x in files if x in selected) + "|"
            + " ".join(x for x in files if x not in selected))

    def test_oversized_list_does_not_use_a_partial_index(self):
        count = 128 * 1024
        self.check_expansion(
            "items := " + "x " * count + "tail\n"
            "counts := $(foreach n,1 2 3 4 5,$(words $(items)))\n"
            f"result := $(counts)|$(word {count + 1},$(items))|"
            f"$(wordlist {count},{count + 1},$(items))|$(filter tail,$(items))\n",
            " ".join([str(count + 1)] * 5) + "|tail|x tail|tail")


if __name__ == "__main__":
    unittest.main()

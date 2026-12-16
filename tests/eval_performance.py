#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Behavior of fast argument expansion in direct and generated builds."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

REPLAY = "--enable_graph_optimization=statement_replay"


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
            for flags in ([], ["build"], ["build", REPLAY], ["build", REPLAY]):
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


if __name__ == "__main__":
    unittest.main()

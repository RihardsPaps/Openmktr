#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Exact evaluation fingerprint storage and replay lifetime regressions."""
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import unittest


BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()


class EvaluationDictionary(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="omktr-evaluation-dictionary-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def run_tool(self, *args, env=None, check=True):
        result = subprocess.run([str(BINARY), *args], cwd=self.root, env=env,
                                text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=60)
        if check:
            self.assertEqual(result.returncode, 0, result.stdout)
        return result

    def run_profiles(self, expected, env=None, extra=()):
        for options in ((), ("build", "--graph_optimizations=aggressive", "--kati_stats"),
                        ("build", "--graph_optimizations=aggressive", "--kati_stats")):
            result = self.run_tool(*options, *extra, env=env)
            self.assertEqual((self.root / "result").read_text(), expected, result.stdout)

    def test_recording_cutoff_during_loaded_entry_validation(self):
        # One cached inner expression repeatedly checks a large binding. The
        # old fingerprint accounting crosses its work limit while holding the
        # entry being validated, so immediately clearing the cache frees it.
        # Exact memoization now removes that repeated serialization work.
        with tempfile.TemporaryDirectory(prefix="omktr-evaluation-dictionary-") as name:
            root = Path(name)
            (root / "Makefile").write_text(
                "RESULT := $(foreach item,$(TIMES),$(if $(filter sentinel,$(BIG)),bad,ok))\n"
                "$(file >>effects,once)\n"
                ".PHONY: all\nall:\n"
                "\t@printf '%s' '$(words $(RESULT))' > result\n")
            env = dict(os.environ, BIG="x" * 65536, TIMES="x")
            command = [str(BINARY), "build", "--graph_optimizations=aggressive", "--kati_stats"]
            for count in (1, 1200):
                env["TIMES"] = " ".join(["x"] * count)
                result = subprocess.run(command, cwd=root, env=env, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=60)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertEqual((root / "result").read_text(), str(count))
                if count == 1:
                    self.assertTrue((root / ".openmktr/.kati_stamp.evaluation").is_file())
                else:
                    match = re.search(r"evaluation fingerprints: (\d+) calls, (\d+) constructed bytes, "
                                      r"(\d+) memo hits, (\d+) memo reused bytes", result.stdout)
                    self.assertIsNotNone(match, result.stdout)
                    self.assertGreater(int(match[4]), 128 * 1024 * 1024)
                    self.assertLess(int(match[2]) * 10, int(match[4]))
                    self.assertNotIn("evaluation recording disabled", result.stdout)
                    self.assertTrue((root / ".openmktr/.kati_stamp.evaluation").is_file())
            self.assertEqual((root / "effects").read_text(), "once\nonce\n")

    def test_nested_simple_append_and_recursive_mutation(self):
        (self.root / "Makefile").write_text(
            "A := one\nGET = $(sort $(A))\nBEFORE := $(GET)\n"
            "A += $(eval DURING := $(GET))two\nAFTER := $(GET)\n"
            "R = $(A)\nR_BEFORE := $(sort $(R))\nR += three\n"
            "R_AFTER := $(sort $(R))\n$(file >>effects,once)\n"
            ".PHONY: all\nall:\n"
            "\t@printf '%s' '$(BEFORE)|$(DURING)|$(AFTER)|$(R_BEFORE)|$(R_AFTER)' > result\n")
        self.run_profiles("one|one|one two|one two|one three two")
        self.assertEqual((self.root / "effects").read_text(), "once\n" * 3)

    def test_live_target_append_cutoff_preserves_loaded_entry_lifetime(self):
        # A target append embeds a live Var base and deliberately keeps the
        # uncached fingerprint path. Repeated secondary expansion therefore
        # still reaches the recording cutoff while checking cached entries.
        (self.root / "Makefile").write_text(
            ".SECONDEXPANSION:\n.PHONY: all\n"
            "all: R += tail\nR := $(BIG)\n"
            "all: $$(foreach item,$$(TIMES),$$(if $$(filter sentinel,$$(R)),missing,))\n"
            "$(file >>effects,once)\nall:\n\t@printf done > result\n")
        for count in (1, 3000):
            env = dict(os.environ, BIG="x" * 65536, TIMES=" ".join(["x"] * count))
            result = self.run_tool("build", "--graph_optimizations=aggressive",
                                   "--kati_stats", env=env)
            self.assertEqual((self.root / "result").read_text(), "done")
            if count == 1:
                self.assertTrue((self.root / ".openmktr/.kati_stamp.evaluation").is_file())
            else:
                self.assertIn("evaluation recording disabled", result.stdout)
                match = re.search(r"evaluation regions: (\d+) hits", result.stdout)
                self.assertIsNotNone(match, result.stdout)
                self.assertGreater(int(match[1]), 1000)
        self.assertEqual((self.root / "effects").read_text(), "once\nonce\n")

    def test_wrapped_target_appends_observe_reassignments(self):
        (self.root / "Makefile").write_text(
            "BASE := $(INITIAL)\n.PHONY: all\n"
            "all: VALUE += tail\nVALUE = $(BASE)\nall:\n"
            "\t@printf '%s' '$(sort $(VALUE))|$(eval BASE := $(NEXT))$(sort $(VALUE))' > result\n")
        for before, after in (("a", "b"), ("c", "d")):
            self.run_profiles(f"{before} tail|{after} tail",
                              env=dict(os.environ, INITIAL=before, NEXT=after))

    def test_recycled_call_and_foreach_bindings_keep_exact_values(self):
        (self.root / "Makefile").write_text(
            "alpha = $(sort $(0) $(1))\nbeta = $(sort $(0) $(1))\n"
            "A := $(call alpha,z)|$(call beta,y)\n"
            "B := $(foreach item,c b a c,$(call alpha,$(item)))\n"
            "C := $(let first rest,z y x,$(sort $(first) $(rest)))\n"
            "$(file >>effects,once)\n.PHONY: all\nall:\n"
            "\t@printf '%s' '$(A)|$(B)|$(C)' > result\n")
        self.run_profiles("alpha z|beta y|alpha c alpha b a alpha alpha c|x y z")

    def test_shell_status_uses_dynamic_session_state(self):
        (self.root / "Makefile").write_text(
            "IGNORED := $(shell printf x >>effects; exit 7)\n"
            "A := $(if $(filter 7,$(.SHELLSTATUS)),yes,no)\n"
            "IGNORED := $(shell printf x >>effects; exit 3)\n"
            "B := $(if $(filter 3,$(.SHELLSTATUS)),yes,no)\n"
            ".PHONY: all\nall:\n\t@printf '%s' '$(A)|$(B)' > result\n")
        self.run_profiles("yes|yes")
        self.assertEqual((self.root / "effects").read_text(), "x" * 6)

    def test_command_line_append_updates_original_and_origin(self):
        (self.root / "Makefile").write_text(
            "A := $(sort $(R))\n$(file >>effects,once)\n.PHONY: all\nall:\n"
            "\t@printf '%s' '$(A)|$(value R)|$(origin R)' > result\n")
        self.run_profiles("base tail|base tail|command line",
                          env=dict(os.environ, R="base"), extra=("R+=tail",))

    def test_undefined_empty_and_recursive_bindings_are_distinct(self):
        (self.root / "Makefile").write_text(
            "undefine X\nA := $(origin X):$(flavor X):$(sort $(X))\n"
            "X :=\nB := $(origin X):$(flavor X):$(sort $(X))\n"
            "undefine X\nX = same\nC := $(origin X):$(flavor X):$(sort $(X))\n"
            "$(file >>effects,once)\n.PHONY: all\nall:\n"
            "\t@printf '%s' '$(A)|$(B)|$(C)' > result\n")
        self.run_profiles("undefined:undefined:|file:simple:|file:recursive:same")

    def test_late_restrictions_cannot_reuse_an_earlier_fingerprint(self):
        cases = (
            (".KATI_READONLY := X\nX += tail\n", "readonly variable: X"),
            ("$(KATI_obsolete_var X,restricted)\nB := $(sort $(X))\n", "X is obsolete"),
            ("$(KATI_visibility_prefix X,elsewhere)\nB := $(sort $(X))\n",
             "not a valid file to reference variable X"),
        )
        for source, diagnostic in cases:
            with self.subTest(diagnostic=diagnostic):
                (self.root / "Makefile").write_text("X := word\nA := $(sort $(X))\n" +
                                                   source + "all:\n\t@:\n")
                for options in ((), ("build", "--graph_optimizations=aggressive")):
                    result = self.run_tool(*options, check=False)
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn(diagnostic, result.stdout)

    def test_late_deprecation_preserves_the_use_diagnostic(self):
        (self.root / "Makefile").write_text(
            "X := word\nA := $(sort $(X))\n"
            "$(KATI_deprecated_var X,restricted)\nB := $(sort $(X))\n"
            ".PHONY: all\nall:\n\t@printf '%s' '$(A)|$(B)' > result\n")
        for options in ((), ("build", "--graph_optimizations=aggressive")):
            result = self.run_tool(*options)
            self.assertEqual(result.stdout.count("X has been deprecated"), 1, result.stdout)
            self.assertEqual((self.root / "result").read_text(), "word|word")

    @staticmethod
    def fields(data):
        result = []
        while data:
            length = struct.unpack_from("<Q", data)[0]
            result.append(data[8:8 + length])
            data = data[8 + length:]
        return result

    @staticmethod
    def pack(fields):
        return b"".join(struct.pack("<Q", len(value)) + value for value in fields)

    @classmethod
    def sealed(cls, fields):
        payload = cls.pack(fields)
        checksum = 14695981039346656037
        for byte in payload:
            checksum = ((checksum ^ byte) * 1099511628211) & ((1 << 64) - 1)
        return cls.pack((b"OMKTR_GRAPH1", str(checksum).encode(), payload))

    def test_dictionary_corruption_is_an_exact_validation_miss(self):
        (self.root / "Makefile").write_text(
            "X := marker-one\nA := $(sort $(X) z)\n$(file >>effects,once)\n"
            ".PHONY: all\nall:\n\t@printf '%s' '$(A)' > result\n")
        args = ("build", "--graph_optimizations=aggressive", "--kati_stats")
        self.run_tool(*args)
        cache = self.root / ".openmktr/.kati_stamp.evaluation"
        original = self.fields(self.fields(cache.read_bytes())[2])
        count = int(original[1])
        self.assertGreater(count, 1)
        variants = []
        duplicate = list(original)
        duplicate[3] = duplicate[2]
        variants.append(duplicate)
        oversized = list(original)
        oversized[1] = b"100001"
        variants.append(oversized)
        cursor = count + 3
        for _ in range(int(original[count + 2])):
            reads = int(original[cursor + 3])
            if reads:
                for invalid in (str(count).encode(), b"-1", b"9" * 40):
                    invalid_reference = list(original)
                    invalid_reference[cursor + 5] = invalid
                    variants.append(invalid_reference)
                break
            cursor += 4
            cursor += 1 + 2 * int(original[cursor])  # Preconditions.
            cursor += 1 + int(original[cursor])  # Expression use events.
            operands = int(original[cursor])
            cursor += 1
            for _ in range(operands):
                cursor += 3 + int(original[cursor + 2])
            cursor += 1 + 4 * int(original[cursor])  # Typed writes.
        else:
            self.fail("Fixture did not record a fingerprint reference")
        changed = list(original)
        changed[2:2 + count] = [value.replace(b"marker-one", b"marker-two")
                                for value in changed[2:2 + count]]
        self.assertNotEqual(changed, original)
        variants.append(changed)
        variants.append(original + [b"unconsumed"])
        for fields in variants:
            cache.write_bytes(self.sealed(fields))
            self.run_tool(*args)
            self.assertEqual((self.root / "result").read_text(), "marker-one z")
        self.assertEqual((self.root / "effects").read_text(), "once\n" * (len(variants) + 1))

    def test_persistent_dictionary_obeys_its_read_limit(self):
        definitions = "".join(f"V{i} := $(BIG)\nS{i} := $(filter sentinel,$(V{i}))\n"
                              for i in range(150))
        (self.root / "Makefile").write_text(
            definitions + "$(file >>effects,once)\n.PHONY: all\nall:\n"
            "\t@printf '%s' '$(words $(V149)):$(words $(S149))' > result\n")
        env = dict(os.environ, BIG="x" * 80000)
        for iteration in range(2):
            result = self.run_tool("build", "--graph_optimizations=aggressive",
                                   "--kati_stats", env=env)
            self.assertEqual((self.root / "result").read_text(), "1:0")
            cache = self.root / ".openmktr/.kati_stamp.evaluation"
            self.assertGreater(cache.stat().st_size, 0)
            self.assertLessEqual(cache.stat().st_size, 8 * 1024 * 1024)
            self.assertNotIn("skipping incremental evaluation cache", result.stdout)
            if iteration:
                match = re.search(r"state program replays: (\d+)", result.stdout)
                self.assertIsNotNone(match, result.stdout)
                self.assertGreater(int(match[1]), 0)

    def test_unique_fingerprints_exhaust_capacity_without_losing_evaluation(self):
        definitions = "".join(f"V{i} := $(BIG){i}\n" for i in range(900))
        (self.root / "Makefile").write_text(
            definitions + "$(file >>effects,once)\n.PHONY: all\nall:\n"
            "\t@printf '%s' '$(words $(V899)):$(patsubst %899,yes,$(V899))' > result\n")
        result = self.run_tool("build", "--graph_optimizations=aggressive", "--kati_stats",
                               env=dict(os.environ, BIG="x" * 80000))
        self.assertEqual((self.root / "result").read_text(), "1:yes")
        match = re.search(r"evaluation fingerprint dictionary: \d+ atoms, \d+ unique bytes, "
                          r"\d+ referenced bytes, (\d+) capacity misses", result.stdout)
        self.assertIsNotNone(match, result.stdout)
        self.assertGreater(int(match[1]), 0)
        materialization = re.search(
            r"evaluation fingerprint materialization: (\d+) logical bytes, "
            r"(\d+) dictionary hits, (\d+) rejected before construction", result.stdout)
        self.assertIsNotNone(materialization, result.stdout)
        self.assertGreater(int(materialization[3]), 0)
        self.assertEqual((self.root / "effects").read_text(), "once\n")
        self.assertLessEqual((self.root / ".openmktr/.kati_stamp.evaluation").stat().st_size,
                             8 * 1024 * 1024)

    def test_equal_distinct_bindings_probe_before_materializing(self):
        # Each simple assignment creates a distinct Var, so pointer/revision
        # memoization cannot hide repeated serialization of equal definitions.
        definitions = "".join(f"V{i} := $(BIG)\n" for i in range(600))
        (self.root / "Makefile").write_text(
            definitions + "$(file >>effects,once)\n.PHONY: all\nall:\n"
            "\t@printf '%s' '$(words $(V0)):$(words $(V599))' > result\n")
        result = self.run_tool("build", "--graph_optimizations=aggressive", "--kati_stats",
                               env=dict(os.environ, BIG="x" * 50000))
        self.assertEqual((self.root / "result").read_text(), "1:1")
        summary = re.search(
            r"evaluation fingerprints: \d+ calls, (\d+) constructed bytes", result.stdout)
        materialization = re.search(
            r"evaluation fingerprint materialization: (\d+) logical bytes, "
            r"(\d+) dictionary hits, (\d+) rejected before construction", result.stdout)
        self.assertIsNotNone(summary, result.stdout)
        self.assertIsNotNone(materialization, result.stdout)
        self.assertGreater(int(materialization[2]), 500)
        self.assertGreater(int(materialization[1]), 20 * int(summary[1]))
        self.assertEqual((self.root / "effects").read_text(), "once\n")


if __name__ == "__main__":
    unittest.main()

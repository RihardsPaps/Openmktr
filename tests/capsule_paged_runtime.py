#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Exercise checked paged capture and ordinary fallback in real generations."""

import os
import struct
import unittest

from graph_capsules import CapsuleFixture


class PagedRuntime(CapsuleFixture, unittest.TestCase):
    def test_capture_and_reload(self):
        self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("paged.staged_nodes"), 0)
        self.run_command(["ninja", "-j1"])
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("paged.loaded_nodes"), 0)

    def test_foreign_checksummed_page_refuses_reuse(self):
        self.fixture(3)
        options = ("--internal-capsule-engine=arena",)
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("paged.staged_nodes"), 0)

        def field(data, offset):
            length = struct.unpack_from("<Q", data, offset)[0]
            start = offset + 8
            return data[start:start + length], start + length

        def wrap(value):
            return struct.pack("<Q", len(value)) + value

        pages = self.root.glob(
            ".omktr-generations/*/g-*/.kati_capsules.chunk-paged-*")
        for path in pages:
            encoded = path.read_bytes()
            magic, offset = field(encoded, 0)
            _, offset = field(encoded, offset)
            payload, offset = field(encoded, offset)
            if magic == b"OMKTR_GRAPH1" and payload.startswith((b"CGN1", b"CGN2")):
                break
        else:
            self.fail("no published node page")
        altered = bytearray(payload)
        # Preserve the bounded, valid page layout and alter a valid flag bit.
        altered[40] ^= 1
        checksum = 14695981039346656037
        for byte in altered:
            checksum = ((checksum ^ byte) * 1099511628211) & ((1 << 64) - 1)
        foreign = path.with_name("foreign-page.tmp")
        foreign.write_bytes(wrap(magic) + wrap(str(checksum).encode()) +
                            wrap(altered))
        os.replace(foreign, path)
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("paged.loaded_nodes"), 0)
        self.assertGreater(self.count("paged.load_refused"), 0)

    def test_paged_publication_refusal_preserves_legacy_store(self):
        self.fixture(3)
        (self.root / ".kati_capsules.chunk-paged-manifest").mkdir()
        options = ("--internal-capsule-engine=arena",)
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("paged.publish_refused"), 0)
        self.run_command(["ninja", "-j1"])
        self.generate(extra=options, execute=False)
        self.run_command(["ninja", "-j1"])
        self.generate(extra=options, execute=False)
        self.assertGreater(self.count("accepted_packets"), 0)

    def test_changed_candidate_recaptures_ordered_facts(self):
        for target in ("a", "b"):
            (self.root / f"{target}.c").write_text("c")
        self.write(".SUFFIXES:\n.PHONY: all\nall: a.o b.o\n"
                   "%.o: %.x\n\t@printf x > $@\n"
                   "%.o: %.c\n\t@printf c > $@\n")
        options = ("--internal-capsule-engine=arena", "--internal-capsule-validation=scan")
        for _ in range(3):
            self.generate(extra=options, execute=False)
            self.run_command(["ninja", "-j1"])
        self.assertGreater(self.count("query.store_accepted_components"), 0)
        (self.root / "a.x").write_text("x")
        self.generate(extra=options, execute=False)
        self.run_command(["ninja", "-j1"])
        self.assertEqual((self.root / "a.o").read_text(), "x")
        self.assertEqual((self.root / "b.o").read_text(), "c")
        self.assertGreater(self.count("query.store_refused_components"), 0)
        self.assertGreater(self.count("query.authoritative_recaptures"), 0)

    def test_edit_reuses_unaffected_packets_and_rebuilds_only_changed_output(self):
        text = self.fixture(3)
        options = ("--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full")
        for _ in range(2):
            self.generate(extra=options, execute=False)
            self.run_command(["ninja", "-j1"])
        outputs = [self.root / f"p{i}.cap" for i in range(3)]
        before = [p.stat().st_mtime_ns for p in outputs]
        self.write(text.replace("'$(VALUE) $+ $|'", "'changed $+ $|'", 1))
        self.generate(extra=options, execute=False)
        self.assertEqual(self.count("accepted_packets"), 2)
        self.assertEqual(self.count("consumer_entries"), 2)
        self.assertEqual(self.count("root_facades"), 2)
        self.run_command(["ninja", "-j1"])
        self.assertEqual([p.read_text() for p in outputs],
                         ["changed m0 ", "initial m1 ", "initial m2 "])
        self.assertEqual([p.stat().st_mtime_ns != old
                          for p, old in zip(outputs, before)],
                         [True, False, False])


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Focused typed-fact/ledger and direct/Ninja runtime regression tests."""
from contextlib import contextmanager
import os
import mmap
import json
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import tempfile
import time
import unittest

from graph_features import ALL_FEATURES


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()


def run(command, **kwargs):
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=180, **kwargs)
    if result.returncode:
        raise AssertionError(f"{command!r}\n{result.stdout}")
    return result.stdout


@contextmanager
def running_monitor(root, name):
    log = Path(os.environ.get("OMKTR_QUERY_DAEMON_LOG_DIR", root)) / name
    environment = dict(os.environ, OMKTR_MONITOR_TEST_LOG_PATH=str(log))
    run([str(BINARY), "--monitor", "start"], cwd=root, env=environment)
    try:
        yield environment
    finally:
        run([str(BINARY), "--monitor", "stop"], cwd=root, env=environment)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if log.exists() and "clean shutdown" in log.read_text():
                break
            time.sleep(.01)
        if log.read_text() != "monitor-diagnostics: clean shutdown\n":
            raise AssertionError(log.read_text())


def read_counters(stats):
    counters = {}
    for line in stats.read_text().splitlines():
        for name, value in json.loads(line).get("counters", {}).items():
            counters[name] = counters.get(name, 0) + value
    return counters


def graph_fields(data):
    while data:
        if len(data) < 8:
            raise AssertionError("truncated graph field")
        size = struct.unpack_from("<Q", data)[0]
        if size > len(data) - 8:
            raise AssertionError("invalid graph field size")
        yield data[8:8 + size]
        data = data[8 + size:]


class RuntimeQueries(unittest.TestCase):
    def test_typed_request_sidecar_pressure_and_recovery(self):
        with (tempfile.TemporaryDirectory(prefix="omktr-request-sidecar-") as tmp,
              tempfile.TemporaryDirectory(prefix="omktr-sidecar-controls-") as controls):
            root = Path(tmp)
            marker = Path(controls) / "capacity"
            env = dict(os.environ, OMKTR_TEST_REQUEST_SIDECAR_MARKER=str(marker))
            env.pop("r", None)
            goals = ["a", "b"]
            stats = root / "stats.jsonl"
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: a b\na: a-out\nb: b-out\n"
                "a-out: a-in\n\t@cp $< $@\nb-out: b-in\n\t@cp $< $@\n")
            for goal in goals:
                (root / f"{goal}-out").write_text("old")

            options = ["--emit-ninja=.", "--no-cache", "-j1", "--internal-graph-capsules=reuse",
                       "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                       "--internal-capsule-refresh=delta", "--internal-capsule-admission=forced",
                       "--internal-emission-shards=force", f"--stats-json={stats}", *goals]

            def convert(phase):
                for goal in goals:
                    (root / f"{goal}-in").write_text(f"{phase}:{goal}")
                    os.utime(root / f"{goal}-out", (1, 1))
                stats.unlink(missing_ok=True)
                run([str(BINARY), *options], cwd=root, env=env)
                current = read_counters(stats)
                run(["sh", "./ninja.sh", "-j1", *goals], cwd=root, env=env)
                for goal in goals:
                    self.assertEqual((root / f"{goal}-out").read_text(),
                                     f"{phase}:{goal}")
                print(json.dumps(dict(sidecar_phase=phase, counters=current),
                                 sort_keys=True), flush=True)
                return current

            prefix = "capsule.request_sidecar."
            convert("seed")
            warm = convert("warm")
            self.assertEqual(warm.get("capsule.paged.aggregate_consumed_roots"), 2, warm)
            self.assertEqual(warm.get(prefix + "opened_scopes"), 2, warm)
            self.assertEqual(warm.get("capsule.prepared_demand_replays"), 2, warm)
            capacity = warm[prefix + "live_capacity_peak"]
            self.assertGreater(capacity, 0)
            self.assertLessEqual(capacity, 15 * 1024 * 1024)

            # One scope fits. The second request fails while the first scope is
            # still live, and both must be gone before ordinary construction.
            marker.write_text(str(capacity // 2))
            partial = convert("partial-refusal")
            self.assertEqual(partial.get("capsule.paged.aggregate_admitted_roots"),
                             1, partial)
            self.assertEqual(partial.get(prefix + "allocation_refused"), 1, partial)
            self.assertGreater(partial.get(prefix + "remaining_on_refusal", 0),
                               0, partial)
            self.assertEqual(partial.get(prefix + "clean_typed_fallbacks"), 1, partial)
            self.assertEqual(partial.get("capsule.paged.aggregate_consumed_roots", 0),
                             0, partial)
            self.assertEqual(partial.get("capsule.prepared_demand_replays", 0),
                             0, partial)
            self.assertGreaterEqual(
                partial.get("dependency.authoritative_node_constructions", 0),
                6, partial)
            marker.write_text("0")
            empty = convert("empty-refusal")
            self.assertEqual(empty.get(prefix + "allocation_refused"), 1, empty)
            self.assertEqual(empty.get(prefix + "opened_scopes", 0), 0, empty)
            self.assertEqual(empty.get("capsule.prepared_demand_replays", 0), 0, empty)

            marker.unlink()
            recovered = convert("recovered")
            self.assertEqual(recovered.get("capsule.paged.aggregate_consumed_roots"),
                             2, recovered)
            self.assertEqual(recovered.get(prefix + "opened_scopes"), 2, recovered)
            self.assertEqual(recovered.get(prefix + "allocation_refused", 0), 0,
                             recovered)

    def test_typed_root_keeps_execution_freshness_live(self):
        with tempfile.TemporaryDirectory(prefix="omktr-typed-freshness-") as tmp:
            root = Path(tmp)
            source, product = root / "source", root / "output"
            actions = root / "actions"
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: output\noutput: source\n"
                "\t@printf x >> actions; cat source > output\n")
            source.write_bytes(b"old\n")
            product.write_bytes(b"seed\n")
            os.utime(product, (1, 1))
            env = dict(os.environ)
            env.pop("r", None)
            stats = root / "stats.jsonl"
            options = ["--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                       "--internal-capsule-snapshot=arena", "--internal-capsule-refresh=delta",
                       f"--stats-json={stats}", "all"]

            def convert(counter):
                stats.unlink(missing_ok=True)
                run([str(BINARY), *options], cwd=root, env=env)
                row = read_counters(stats)
                self.assertEqual(row.get(counter), 1, row)
                print(counter, json.dumps(row, sort_keys=True), flush=True)

            def build(expected, count):
                run(["ninja", "-j1", "all"], cwd=root, env=env)
                self.assertEqual(product.read_bytes(), expected)
                self.assertEqual(actions.read_text(), "x" * count)

            convert("capsule.paged.aggregate_capture_actions")
            build(b"old\n", 1)
            original = source.stat()
            source.write_bytes(b"new\n")
            os.utime(source, ns=(original.st_atime_ns, original.st_mtime_ns))
            convert("capsule.paged.aggregate_consumed_roots")
            build(b"old\n", 1)

            os.utime(product, (1, 1))
            convert("capsule.paged.aggregate_consumed_roots")
            build(b"new\n", 2)
            os.utime(product, (1, 1))
            run([str(BINARY), "--internal-graph-optimizations=off", "-j1", "all"],
                cwd=root, env=env)
            self.assertEqual(product.read_bytes(), b"new\n")
            self.assertEqual(actions.read_text(), "xxx")

    def test_native_ordinary_projection_and_persistent_ledger(self):
        output = ROOT / os.environ.get(
            "OMKTR_QUERY_NATIVE_TARGET", "out/capsule_runtime_queries_test")
        with tempfile.TemporaryDirectory(prefix="omktr-runtime-query-native-") as tmp:
            os.chmod(tmp, 0o755)
            self.assertIn("persistent runtime queries passed", run([str(output)], cwd=tmp))
        with tempfile.TemporaryDirectory(dir="/dev/shm") as tmp, running_monitor(
                tmp, "query-monitor-daemon.log") as environment:
            self.assertIn("strict read intervals passed",
                          run([str(output), "--monitor"], cwd=tmp, env=environment))

    def test_fact_counts_repeat_input_without_rechecking_other_kinds(self):
        output = ROOT / os.environ.get(
            "OMKTR_QUERY_NATIVE_TARGET", "out/capsule_runtime_queries_test")
        with tempfile.TemporaryDirectory(prefix="omktr-fact-counts-") as tmp:
            root = Path(tmp)
            stats = root / "facts.jsonl"
            run([str(output), "--fact-stats", str(stats)], cwd=root)
            counters = read_counters(stats)
        prefix = "capsule.fact_checks."
        self.assertEqual(counters[prefix + "schema"], 1, counters)
        for kind, attempts in (("exists", 2), ("file_kind", 1)):
            key = prefix + f"ledger.{kind}."
            self.assertEqual(counters[key + "attempted"], attempts, counters)
            self.assertEqual(counters[key + "completed"], 1, counters)
        self.assertEqual(counters[prefix + "ledger.exists.refused"], 1, counters)
        self.assertNotIn(prefix + "ledger.file_kind.refused", counters)
        print(json.dumps({"ledger_fact_counts": {
            key: count for key, count in counters.items() if key.startswith(prefix)
        }}, sort_keys=True))

    def test_fact_census_directory_contexts(self):
        output = ROOT / os.environ.get(
            "OMKTR_QUERY_NATIVE_TARGET", "out/capsule_runtime_queries_test")
        with tempfile.TemporaryDirectory(prefix="omktr-census-contexts-") as tmp:
            root = Path(tmp)
            stats = root / "facts.jsonl"
            run([str(output), "--census-contexts", str(stats)], cwd=root)
            route = json.loads(stats.read_text())["converter_route"]
            census = route["fact_census"]
        directory = dict(operations=3, unique=2, repeated=1, unknown=0, overflow=0, refused=0)
        membership = dict(operations=6, unique=3, repeated=1, unknown=2, overflow=0, refused=1)
        checked = {"directory": directory, "rule_membership": membership}
        self.assertEqual(route["schema"], "capsule-converter-route-v4")
        self.assertEqual(census["schema"], "typed-observation-census-v3")
        self.assertEqual(census["by_kind"], checked)
        self.assertEqual(census["by_route"]["scan"], checked)
        self.assertEqual(census["by_scope"]["typed-context"], checked)
        self.assertEqual(census["by_scope"]["workspace-lexical"], {})
        print(json.dumps({"directory_context_fixture": census}, sort_keys=True))

    def check_store_ledger(self, validation):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as tmp, running_monitor(
                tmp, f"query-store-{validation}-daemon.log"):
            root = Path(tmp)
            for target in ("a", "b"):
                (root / f"{target}.c").write_text("c")
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: a.o b.o\n"
                "%.o: %.x\n\t@printf x > $@\n"
                "%.o: %.c\n\t@printf c > $@\n")
            sequence = 0

            def generate():
                nonlocal sequence
                sequence += 1
                stats = root / f"stats-{sequence}.jsonl"
                run([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                     "--internal-capsule-engine=arena", f"--internal-capsule-validation={validation}",
                     f"--stats-json={stats}", "all"], cwd=root)
                run(["ninja", "-j1"], cwd=root)
                return read_counters(stats)

            cold = generate()
            self.assertGreater(cold.get("capsule.query.ordered_event_packets", 0), 0)
            for _ in range(2):
                counters = generate()
            self.assertEqual((root / "a.o").read_text(), "c")
            self.assertGreater(counters.get("capsule.query.opened_ordered_event_packets", 0), 0)
            self.assertGreaterEqual(
                counters.get("capsule.query.store_accepted_components", 0), 2)
            self.assertGreaterEqual(counters.get("capsule.query.mixed_components", 0), 2)
            dispatch = "capsule.fact_checks.ledger."
            other = "scan" if validation == "journal" else "journal"
            self.assertGreater(counters[dispatch + validation + "_requests"], 0,
                               counters)
            self.assertNotIn(dispatch + other + "_requests", counters)
            if validation == "journal":
                self.assertGreater(counters.get("capsule.journal.intervals", 0), 0)
                self.assertGreater(counters.get("capsule.journal.ordinary_reads", 0), 0)
                self.assertGreater(counters.get("capsule.journal.fallback_ordinary", 0), 0)
            (root / "a.x").write_text("x")
            counters = generate()
            self.assertEqual((root / "a.o").read_text(), "x")
            self.assertEqual((root / "b.o").read_text(), "c")
            self.assertGreater(counters.get("capsule.query.store_refused_components", 0), 0)
            self.assertGreater(counters.get("capsule.query.store_accepted_components", 0), 0)
            self.assertGreater(counters.get("capsule.query.authoritative_recaptures", 0), 0)
            self.assertGreater(counters.get("capsule.query.mixed_recaptures", 0), 0)

    def test_store_ledger_rechecks_created_implicit_candidate(self):
        self.check_store_ledger("scan")

    def test_store_refreshes_an_equal_private_source_trace(self):
        with tempfile.TemporaryDirectory(prefix="omktr-private-source-") as tmp:
            root = Path(tmp)
            (root / "Makefile").write_text(
                ".SUFFIXES:\nresult.cap: leaf.src\n\tcp $< $@\n"
                "%.src: gate peer\n\tprintf picked > $@\n")
            (root / "leaf.src").write_text("plain")
            sequence = 0

            def generate():
                nonlocal sequence
                sequence += 1
                stats = root / f"stats-{sequence}.jsonl"
                run([str(BINARY), "--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                     "--internal-capsule-engine=arena", "--internal-capsule-validation=scan",
                     f"--stats-json={stats}", "result.cap"], cwd=root)
                run(["ninja", "-j1"], cwd=root)
                return read_counters(stats)

            cold = generate()
            self.assertGreater(cold.get("capsule.query.ordered_event_packets", 0), 0, cold)
            self.assertEqual((root / "result.cap").read_text(), "plain")
            generate()  # Recapture the formerly missing root after Ninja builds it.
            (root / "gate").write_text("present")
            equal = generate()
            self.assertGreater(equal.get("capsule.query.authoritative_private_leaves", 0), 0, equal)
            self.assertGreater(equal.get("capsule.query.equal_private_traces_staged", 0), 0, equal)
            self.assertGreater(equal.get("capsule.query.equal_private_traces_retained", 0), 0, equal)
            self.assertEqual((root / "result.cap").read_text(), "plain")
            (root / "peer").write_text("present")
            changed = generate()
            self.assertGreater(changed.get("capsule.query.private_producer_recomputations", 0), 0, changed)
            self.assertGreater(changed.get("capsule.query.store_refused_components", 0), 0, changed)
            self.assertEqual((root / "result.cap").read_text(), "picked")

    def test_journal_store_ledger_rechecks_created_implicit_candidate(self):
        self.check_store_ledger("journal")

    def test_store_recomputes_ordered_private_pattern_selection(self):
        with tempfile.TemporaryDirectory(prefix="omktr-private-selected-") as tmp:
            enabled, ordinary, direct = (Path(tmp) / name
                                         for name in ("enabled", "ordinary", "direct"))
            roots = (enabled, ordinary, direct)
            makefile = (
                ".SUFFIXES:\nUNUSED = before\nresult.cap: item.mid\n\t@cp $< $@\n"
                "%.mid: gate obsolete\n\t@printf first > $@\n"
                "%.mid: alternative new_peer\n\t@printf second > $@\n"
                "%.mid: base\n\t@cp $< $@\n"
            )
            for root in roots:
                root.mkdir()
                (root / "Makefile").write_text(makefile)
                (root / "gate").write_text("gate")
                (root / "base").write_text("retained")
            sequence = 0

            def generate(expected):
                nonlocal sequence
                sequence += 1
                for root in roots:
                    flags = ["--internal-graph-capsules=off"]
                    if root == enabled:
                        flags = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                 "--internal-capsule-validation=scan",
                                 f"--stats-json=stats-{sequence}.jsonl"]
                    if root != direct:
                        flags += ["--emit-ninja=.", "--no-cache"]
                    run([str(BINARY), "-r", "-j1", *flags, "result.cap"], cwd=root)
                    if root != direct:
                        run(["ninja", "-j1"], cwd=root)
                    self.assertEqual((root / "result.cap").read_text(), expected)
                return read_counters(enabled / f"stats-{sequence}.jsonl")

            generate("retained")
            generate("retained")  # Update the root and private producer output kinds.
            warm = generate("retained")
            self.assertGreater(warm.get("capsule.accepted_packets", 0), 0, warm)
            for name in ("current_selected_rule_reads", "current_selected_scope_reads"):
                self.assertGreater(warm.get("capsule.query." + name, 0), 0, warm)

            for root in roots:
                (root / "gate").unlink()
                (root / "alternative").write_text("alternative")
                (root / "obsolete").symlink_to("obsolete")
            equal = generate("retained")
            for name in ("authoritative_private_selections", "equal_private_traces_staged",
                         "equal_private_traces_retained", "recomputed_equal",
                         "ordered_value_cutoffs", "obsolete_edges_skipped",
                         "current_selected_rule_projections",
                         "current_selected_scope_projections"):
                self.assertGreater(equal.get("capsule.query." + name, 0), 0, equal)
            self.assertGreater(equal.get("capsule.accepted_packets", 0), 0, equal)

            for root in roots:
                (root / "Makefile").write_text(makefile.replace("UNUSED = before",
                                                               "UNUSED = after"))
                (root / "base").write_text("fresh")
                # Force the changed prerequisite to be newer than both products.
                st = max((root / name).stat().st_mtime_ns
                         for name in ("item.mid", "result.cap"))
                os.utime(root / "base", ns=(st + 1, st + 1))
            other = generate("fresh")
            self.assertGreater(other.get("capsule.accepted_packets", 0), 0, other)
            self.assertEqual(other.get("capsule.query.private_producer_recomputations", 0), 0,
                             other)

            for root in roots:
                (root / "new_peer").write_text("peer")
            changed = generate("second")
            for name in ("private_producer_recomputations", "private_selected_rule_changed",
                         "store_refused_components", "ordered_value_cutoffs"):
                self.assertGreater(changed.get("capsule.query." + name, 0), 0, changed)
            receipts = {}
            for label, counters in (("warm", warm), ("equal_switch", equal),
                                    ("unused_definition_and_content", other),
                                    ("new_dependency", changed)):
                receipts[label] = {name: value for name, value in counters.items()
                                   if name.startswith("capsule.query.") or
                                   name == "capsule.accepted_packets"}
            print(json.dumps({"selected_producer": receipts}, sort_keys=True))

    def test_store_replaces_equal_candidate_availability_dependencies(self):
        self.check_candidate_availability()

    def test_store_replaces_equal_scoped_vpath_provider_dependencies(self):
        self.check_scoped_vpath_provider()

    def test_typed_owner_and_scoped_vpath_provider_share_demand(self):
        for companion_first in (True, False):
            with self.subTest(companion_first=companion_first):
                self.check_scoped_vpath_provider(companion_first=companion_first)

    def test_typed_owner_and_scoped_vpath_provider_launch_owned_generation(self):
        for companion_first in (True, False):
            with self.subTest(companion_first=companion_first):
                self.check_scoped_vpath_provider(companion_first=companion_first,
                                                owned_launch=True)

    def test_mapped_sibling_refuses_scope_on_typed_island(self):
        for scoped in ("companion", "companion-output", "companion.in", "%.in"):
            with self.subTest(scoped=scoped), tempfile.TemporaryDirectory(
                    prefix="omktr-provider-typed-scope-") as tmp:
                enabled, direct = (Path(tmp) / mode for mode in ("enabled", "direct"))
                makefile = (
                    ".SUFFIXES:\nVPATH := second\nvpath %.src first\n"
                    "result.cap: MODE := provider\nresult.cap: input.src\n"
                    "\t@printf '%s|' '$(MODE)' > $@; cat $< >> $@\n"
                    ".PHONY: companion\n"
                    f"{scoped}: export ISLAND := scoped\n"
                    "companion: companion-output\ncompanion-output: companion.in\n"
                    "\t@printf '%s|' \"$${ISLAND-unset}\" > $@; cat $< >> $@\n")
                for root in (enabled, direct):
                    root.mkdir()
                    (root / "first").mkdir()
                    (root / "second").mkdir()
                    (root / "second" / "input.src").write_text("provider")
                    (root / "companion.in").write_text("input")
                    (root / "Makefile").write_text(makefile)
                options = ["-r", "-j1", "--internal-graph-capsules=reuse",
                           "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena",
                           "--internal-capsule-refresh=delta", "--emit-ninja=.", "--no-cache",
                           "--stats-json=stats.jsonl", "companion", "result.cap"]
                for _ in range(3):
                    run([str(BINARY), *options], cwd=enabled)
                    run(["ninja", "-j1", "companion", "result.cap"], cwd=enabled)
                run([str(BINARY), "-r", "-j1", "--internal-graph-capsules=off",
                     "companion", "result.cap"], cwd=direct)
                for name in ("companion-output", "result.cap"):
                    self.assertEqual((enabled / name).read_bytes(),
                                     (direct / name).read_bytes())
                self.assertEqual((enabled / "companion-output").read_text(),
                                 ("unset|input" if scoped in ("companion.in", "%.in")
                                  else "scoped|input"))
                counters = read_counters(enabled / "stats.jsonl")
                self.assertEqual(counters.get("capsule.paged.aggregate_consumed_roots", 0),
                                 0, counters)

    def test_fact_counts_keep_scoped_provider_and_ordinary_routes_separate(self):
        self.check_scoped_vpath_provider(companion_first=False, check_fact_counts=True)

    def test_scoped_provider_domain_retargets_existing_alias(self):
        for companion_first in (False, True):
            with self.subTest(companion_first=companion_first):
                self.check_scoped_vpath_provider(companion_first=companion_first,
                                                retarget_alias=True)

    def test_mixed_provider_and_availability_fall_back(self):
        for companion_first in (False, True):
            with self.subTest(companion_first=companion_first), tempfile.TemporaryDirectory(
                    prefix="omktr-mixed-provider-fallback-") as tmp:
                enabled, ordinary, direct = (Path(tmp) / mode
                                             for mode in ("enabled", "ordinary", "direct"))
                roots = enabled, ordinary, direct
                makefile = (
                    ".SUFFIXES:\nVPATH := second\nvpath %.src first\n"
                    "result.cap: MODE := local\n"
                    "result.cap: input.src item.mid\n"
                    "\t@printf x >> actions; cat $^ > $@\n"
                    "%.mid: feature.choice outer_gate\n\t@cp $< $@\n"
                    "%.mid: base\n\t@cp $< $@\n"
                    "%.choice: new_input\n\t@cp $< $@\n"
                    "%.choice: old_gate obsolete_tail\n\t@cp $< $@\n"
                    ".PHONY: companion\ncompanion: companion-output\n"
                    "companion-output: companion.in\n"
                    "\t@printf x >> companion-actions; cp $< $@\n")
                for root in roots:
                    (root / "first").mkdir(parents=True)
                    (root / "second").mkdir()
                    (root / "Makefile").write_text(makefile)
                    for name, value in (("second/input.src", "late"),
                                        ("first/input.src", "early"),
                                        ("base", "base"),
                                        ("old_gate", "old"),
                                        ("obsolete_tail", "tail"),
                                        ("companion.in", "independent")):
                        (root / name).write_text(value)
                    (root / "input.src").symlink_to("second/input.src")
                goals = (["companion", "result.cap"] if companion_first else
                         ["result.cap", "companion"])

                def request(label, expected, actions):
                    for root in roots:
                        flags = ["--internal-graph-capsules=off"]
                        if root == enabled:
                            flags = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                     "--internal-capsule-validation=scan",
                                     "--internal-capsule-snapshot=arena", "--internal-capsule-refresh=delta",
                                     f"--stats-json={label}.jsonl"]
                        if root != direct:
                            flags.extend(("--emit-ninja=.", "--no-cache"))
                        run([str(BINARY), "-r", "-j1", *flags, *goals], cwd=root)
                        if root != direct:
                            run(["ninja", "-j1", *goals], cwd=root)
                        self.assertEqual((root / "result.cap").read_text(), expected)
                        self.assertEqual((root / "actions").read_text(), "x" * actions)
                        self.assertEqual((root / "companion-output").read_text(),
                                         "independent")
                        self.assertEqual((root / "companion-actions").read_text(), "x")
                    counters = read_counters(enabled / f"{label}.jsonl")
                    self.assertEqual(counters.get(
                        "capsule.query.scoped_provider_domain_shallow_hits", 0), 0,
                        counters)
                    self.assertEqual(counters.get(
                        "capsule.query.current_mapped_scope_reads", 0), 0, counters)
                    return counters

                request("cold", "latebase", 1)
                request("warm", "latebase", 1)
                for root in roots:
                    (root / "input.src").unlink()
                    (root / "input.src").symlink_to("first/input.src")
                    os.utime(root / "result.cap", (1, 1))
                request("retarget", "earlybase", 2)

    def check_scoped_vpath_provider(self, *, companion_first=None,
                                    owned_launch=False, check_fact_counts=False,
                                    retarget_alias=False):
        mixed = companion_first is not None
        with tempfile.TemporaryDirectory(prefix="omktr-scoped-provider-") as tmp:
            enabled, ordinary, direct = (Path(tmp) / mode
                                         for mode in ("enabled", "ordinary", "direct"))
            roots = enabled, ordinary, direct
            target = "result.cap"
            early = "first/input.src"
            late = "second/input.src"
            goals = [target]
            actions = [target]
            if mixed:
                companion_index = 0 if companion_first else 1
                goals.insert(companion_index, "companion")
                actions.insert(companion_index, "companion-output")

            def write_rules(binding, exported=False, effect=False, *,
                            directive="first", global_directory="second"):
                modifier = "export " if exported else ""
                expansion = "$(shell printf effect >> observed)" if effect else ""
                makefile = (
                    f".SUFFIXES:\nVPATH := {global_directory}\nvpath %.src {directive}\n"
                    f"MODE := global\n{target}: {modifier}MODE := {binding}\n"
                    f"{target}: input.src\n"
                    f"\t@{expansion}printf x >> provider-actions; "
                    "printf '%s|%s|' '$(MODE)' '$<' > $@; cat $< >> $@\n")
                if mixed:
                    makefile += (
                        ".PHONY: companion\ncompanion: companion-output\n"
                        "companion-output: companion.in\n"
                        "\t@printf x >> companion-actions; "
                        "cp companion.in companion-output\n")
                for root in roots:
                    (root / "Makefile").write_text(makefile)

            for root in roots:
                root.mkdir()
                (root / "first").mkdir()
                (root / "second").mkdir()
                (root / late).write_text("late")
                (root / "input.src").symlink_to(late)
                (root / target).touch()
                os.utime(root / target, (1, 1))
                if mixed:
                    (root / "companion.in").write_text("independent")
            write_rules("local")

            def request(label, provider, expected, *, journal=False,
                        effectful=False, provider_actions=None):
                commands = []
                for root in roots:
                    owned = owned_launch and root == enabled
                    environment = None
                    options = ["--internal-graph-capsules=off"]
                    if root == enabled:
                        validation = "journal" if journal else "scan"
                        options = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                   f"--internal-capsule-validation={validation}",
                                   f"--stats-json={label}.jsonl"]
                        if mixed:
                            options += ["--internal-capsule-snapshot=arena",
                                        "--internal-capsule-refresh=delta"]
                    if check_fact_counts and root == ordinary:
                        options.append(f"--stats-json={label}.jsonl")
                    if owned:
                        options.append("--internal-emission-shards=force")
                        environment = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
                        environment.pop("r", None)
                    if root != direct:
                        options.extend(("--emit-ninja=.", "--no-cache"))
                    run([str(BINARY), "-r", "-j1", *options, *goals],
                        cwd=root, env=environment)
                    if owned:
                        launcher = ["sh", "./ninja.sh"]
                        generation = (root / "ninja.sh").resolve().parent
                        self.assertEqual((root / "build.ninja").resolve().parent,
                                         generation)
                        self.assertIn(b"emission-manifest-v2",
                                      (generation / ".omktr-shard-manifest").read_bytes())
                        if label in ("warm", "equal-switch", "new-provider-only"):
                            descriptors = (
                                generation / ".omktr-recipe-descriptors").read_bytes()
                            self.assertIn(b"recipe-descriptor-manifest-v3", descriptors)
                            for action in actions:
                                command = run([*launcher, "-t", "commands", "-s", action],
                                              cwd=root, env=environment)
                                self.assertIn("OMKTR_REQUIRE_RECIPE_AUTHORITY=1 ",
                                              command)
                                recipe = root / shlex.split(command)[-1]
                                self.assertRegex(recipe.name,
                                                 r"^[0-9a-f]+\.packed-[0-9]+$")
                                self.assertTrue(os.readlink(recipe).startswith("omktr-p1:"))
                                self.assertIn(recipe.name.encode(), descriptors)
                            query = run([*launcher, "-t", "query", target],
                                        cwd=root, env=environment)
                            self.assertIn(provider, query)
                        run([*launcher, "-j1", *goals], cwd=root, env=environment)
                    elif root != direct:
                        command = run(["ninja", "-t", "commands", "-s", *actions],
                                      cwd=root).replace(str(root), "<workspace>")
                        command = re.sub(r"\.omktr-objects/env-[0-9]+",
                                         ".omktr-objects/env-<id>", command)
                        commands.append(command)
                        run(["ninja", "-j1", *goals], cwd=root)
                    self.assertEqual((root / target).read_text(), expected)
                    if provider_actions is not None:
                        self.assertEqual((root / "provider-actions").read_text(),
                                         "x" * provider_actions)
                    if mixed:
                        self.assertEqual((root / "companion-output").read_text(),
                                         "independent")
                        self.assertEqual((root / "companion-actions").read_text(), "x")
                if not owned_launch:
                    self.assertEqual(commands[0], commands[1])
                if effectful:
                    self.assertIn("--internal-evaluate-recipe", commands[0])
                    self.assertIn(provider, commands[0])
                else:
                    self.assertIn(f"cat {provider} ", commands[0])
                counters = read_counters(enabled / f"{label}.jsonl")
                if check_fact_counts and label in ("warm", "equal-switch",
                                                   "new-provider-only"):
                    ordinary_counts = read_counters(ordinary / f"{label}.jsonl")
                    row = json.loads((ordinary / f"{label}.jsonl").read_text())
                    off_route = row["converter_route"]
                    off_census = off_route["fact_census"]
                    self.assertEqual(off_route["monitor"], "not-selected")
                    self.assertEqual(off_census["by_route"]["scan"], {})
                    provider_census = off_census["by_route"]["ordinary"]["provider"]
                    self.assertGreater(provider_census["unknown"], 0)
                    self.assertEqual(provider_census["unique"], 0)
                    row = json.loads((enabled / f"{label}.jsonl").read_text())
                    retained_route = row["converter_route"]
                    events = retained_route["events"]
                    self.assertEqual(events["capsule.fact_checks.ledger.scan_requests"],
                                     events["capsule.converter.ledger.scan_checked"] +
                                     events["capsule.converter.ledger.scan_refused"])
                    scan_census = retained_route["fact_census"]["by_route"]["scan"]
                    prefix = "capsule.fact_checks."
                    ordinary_key = prefix + "ordinary_vpath_cache.provider."
                    self.assertEqual(ordinary_counts[prefix + "schema"], 1,
                                     ordinary_counts)
                    self.assertGreater(ordinary_counts[ordinary_key + "completed"],
                                       0, ordinary_counts)
                    self.assertEqual(ordinary_counts[ordinary_key + "attempted"],
                                     ordinary_counts[ordinary_key + "completed"],
                                     ordinary_counts)
                    for name in ordinary_counts:
                        self.assertFalse(name.startswith((prefix + "ledger.",
                                                          prefix + "callback.")),
                                         ordinary_counts)
                    self.assertEqual(counters[prefix + "schema"], 1, counters)
                    self.assertGreater(counters[prefix + "ledger.scan_requests"], 0,
                                       counters)
                    if label == "warm":
                        self.assertGreater(scan_census["exists"]["unique"], 0)
                        for kind in ("rule", "binding", "exists", "file_kind"):
                            self.assertGreater(
                                counters[prefix + f"ledger.{kind}.completed"],
                                0, counters)
                    else:
                        callback = prefix + "callback.mapped_provider."
                        self.assertEqual(counters[callback + "attempted"], 1, counters)
                        self.assertEqual(counters[callback + "completed"], 1, counters)
                        self.assertEqual(scan_census["mapped_provider"]["unknown"], 1)
                    print(json.dumps({"provider_fact_checks": {
                        "phase": label,
                        "scan": {key: value for key, value in counters.items()
                                 if key.startswith(prefix)},
                        "ordinary": {key: value for key, value in ordinary_counts.items()
                                     if key.startswith(prefix)},
                        "scan_census": retained_route["fact_census"],
                        "ordinary_census": off_census,
                    }}, sort_keys=True))
                if owned_launch:
                    self.assertEqual(counters.get(
                        "emission.shards.owned_publication_checks"), 1, counters)
                if mixed and label in ("equal-switch", "new-provider-only"):
                    self.assertEqual(counters.get("capsule.mixed.reference_staged"),
                                     1, counters)
                    self.assertEqual(counters.get("regen.vpath_proof_publications"),
                                     1, counters)
                    generation = (enabled / "build.ninja").resolve().parent
                    stamp = generation / ".kati_stamp.vpath"
                    wrapper, _, payload = graph_fields(stamp.read_bytes())
                    self.assertEqual(wrapper, b"OMKTR_GRAPH1")
                    schema, *records = graph_fields(payload)
                    self.assertEqual(schema, b"vpath-regen-proof-v1")
                    self.assertEqual(len(records) % 2, 0)
                    facts = {}
                    for record in records[1::2]:
                        kind, path, *fields = graph_fields(record)
                        facts[kind, path] = fields
                    self.assertIn((b"file-kind", b"companion.in"), facts)
                    self.assertIn((b"readlink", b"input.src"), facts)
                    self.assertEqual(facts[b"exists", early.encode()][1],
                                     b"0" if label == "equal-switch" else b"1")
                return counters

            request("cold", late, f"local|{late}|late", provider_actions=1)
            request("output-kinds", late, f"local|{late}|late", provider_actions=1)
            warm = request("warm", late, f"local|{late}|late", provider_actions=1)
            if mixed:
                self.assert_typed_selection_demand("provider-warm", warm)
            self.assertEqual(warm.get("capsule.consumed_target.result.cap"), 1, warm)
            self.assertGreater(warm.get("capsule.query.current_mapped_scope_reads", 0),
                               0, warm)
            self.assertEqual(warm.get("dependency.authoritative_node_constructions", 0),
                             0, warm)
            self.assertEqual(
                warm.get("capsule.query.scoped_provider_domain_shallow_hits"), 1, warm)
            self.assertGreater(warm.get("capsule.query.scoped_domain_queries_skipped", 0),
                               0, warm)
            self.assertEqual(warm.get("capsule.query.visited_edges", 0), 0, warm)
            self.assertEqual(
                warm.get("capsule.query.mapped_provider_recomputations", 0), 0, warm)
            if retarget_alias:
                for root in roots:
                    spelling = root / "input.src"
                    self.assertTrue(spelling.is_file())
                    self.assertEqual(os.readlink(spelling), late)
                    (root / early).write_text("early")
                    spelling.unlink()
                    spelling.symlink_to(early)
                    self.assertTrue(spelling.is_file())
                    self.assertEqual(os.readlink(spelling), early)
                    os.utime(root / target, (1, 1))
                retargeted = request("equal-exists-new-provider", early,
                                     f"local|{early}|early", provider_actions=2)
                self.assert_typed_selection_demand("provider-alias-retarget", retargeted)
                self.assertEqual(retargeted.get("capsule.consumed_target.result.cap", 0),
                                 0, retargeted)
                self.assertEqual(retargeted.get(
                    "capsule.query.scoped_provider_domain_shallow_hits", 0), 0, retargeted)
                for suffix in ("scoped_domain_changed", "mapped_provider_recomputations",
                               "mapped_provider_changed", "obsolete_edges_skipped"):
                    self.assertGreater(retargeted.get("capsule.query." + suffix, 0),
                                       0, retargeted)
                for kind in ("exists", "file_kind", "readlink"):
                    self.assertGreater(retargeted.get(
                        f"capsule.fact_checks.ledger.{kind}.completed", 0), 0, retargeted)
                for root in roots:
                    (root / "input.src").unlink()
                    os.utime(root / target, (1, 1))
                write_rules("local", directive="second", global_directory="first")
                reordered = request("changed-catalogue-head", late,
                                     f"local|{late}|late", provider_actions=3)
                self.assertEqual(reordered.get("capsule.consumed_target.result.cap", 0),
                                 0, reordered)
                self.assertEqual(reordered.get(
                    "capsule.query.scoped_provider_domain_shallow_hits", 0), 0, reordered)
                print(json.dumps({"scoped_provider_domain": {
                    "companion_first": companion_first,
                    "warm": warm, "retargeted": retargeted, "catalogue_head": reordered
                }}, sort_keys=True), flush=True)
                return
            for root in roots:
                # A local source-following link skips the earlier directory
                # probe. Without the link, ordered search reaches that negative
                # candidate and still selects the same resolved spelling.
                (root / "input.src").unlink()
            equal = request("equal-switch", late, f"local|{late}|late",
                            provider_actions=1)
            if mixed:
                self.assert_typed_selection_demand("provider-equal-switch", equal)
            self.assertEqual(equal.get("capsule.consumed_target.result.cap"), 1, equal)
            self.assertEqual(equal.get("capsule.query.mapped_provider_recomputations"),
                             1, equal)
            self.assertEqual(equal.get("capsule.query.scoped_domain_plans_retired"),
                             1, equal)
            self.assertEqual(equal.get("capsule.query.scoped_domain_plans_installed"),
                             2, equal)
            for counter in ("mapped_provider_equal", "ordered_value_cutoffs",
                            "obsolete_edges_skipped",
                            "equal_mapped_provider_traces_staged",
                            "equal_mapped_provider_traces_retained"):
                self.assertGreater(equal.get("capsule.query." + counter, 0), 0, equal)

            stable = request("equal-warm", late, f"local|{late}|late",
                             provider_actions=1)
            if mixed:
                self.assert_typed_selection_demand("provider-new-trace-warm", stable)
            self.assertEqual(stable.get("capsule.consumed_target.result.cap"), 1, stable)
            self.assertEqual(stable.get("capsule.query.mapped_provider_recomputations", 0),
                             0, stable)
            self.assertEqual(
                stable.get("capsule.query.scoped_provider_domain_shallow_hits"), 1, stable)
            for root in roots:
                (root / early).write_text("early")
                self.assertGreater((root / early).stat().st_mtime_ns,
                                   (root / target).stat().st_mtime_ns)
            changed = request("new-provider-only", early, f"local|{early}|early",
                              provider_actions=2)
            if mixed:
                self.assert_typed_selection_demand("provider-new-earlier", changed)
            self.assertEqual(changed.get("capsule.consumed_target.result.cap", 0),
                             0, changed)
            self.assertEqual(changed.get("dependency.authoritative_node_constructions"),
                             2, changed)
            for counter in ("mapped_provider_changed", "store_refused_components",
                            "authoritative_recaptures", "ordered_value_cutoffs"):
                self.assertGreater(changed.get("capsule.query." + counter, 0), 0, changed)

            write_rules("new-local")
            for root in roots:
                os.utime(root / target, (1, 1))
            scope = request("changed-scope", early, f"new-local|{early}|early",
                            provider_actions=3)
            if mixed:
                self.assert_typed_selection_demand("provider-current-scope", scope)
                # Even a losing provider can share the typed owner's inode.
                # The partition must refuse before either owner omits work.
                for root in roots:
                    (root / late).unlink()
                    os.link(root / "companion.in", root / late)
                overlap = request("losing-hardlink", early, f"new-local|{early}|early",
                                  provider_actions=3)
                for counter in ("capsule.paged.aggregate_consumed_roots",
                                "capsule.consumed_target.result.cap"):
                    self.assertEqual(overlap.get(counter, 0), 0, overlap)
                self.assertEqual(overlap.get(
                    "dependency.authoritative_node_constructions"), 5, overlap)
                if check_fact_counts:
                    prefix = "capsule.fact_checks."
                    self.assertGreater(overlap[prefix +
                        "ordinary_vpath_cache.provider.completed"], 0, overlap)
                    self.assertFalse(any(name.startswith((prefix + "ledger.",
                                                           prefix + "callback."))
                                         for name in overlap), overlap)
                    print(json.dumps({"provider_overlap_fact_checks": {
                        name: value for name, value in overlap.items()
                        if name.startswith(prefix)
                    }}, sort_keys=True))
            self.assertEqual(scope.get("capsule.consumed_target.result.cap", 0), 0, scope)
            self.assertEqual(scope.get("capsule.query.mapped_provider_recomputations", 0),
                             0, scope)
            write_rules("exported", exported=True)
            for root in roots:
                os.utime(root / target, (1, 1))
            unsupported = request("unsupported-scope", early, f"exported|{early}|early")
            self.assertEqual(unsupported.get("capsule.consumed_target.result.cap", 0),
                             0, unsupported)
            self.assertEqual(unsupported.get("capsule.query.mapped_provider_recomputations",
                                             0), 0, unsupported)
            write_rules("exported", effect=True)
            for root in roots:
                os.utime(root / target, (1, 1))
            effect = request("effectful-recipe", early, f"exported|{early}|early",
                             effectful=True)
            self.assertEqual(effect.get("capsule.consumed_target.result.cap", 0), 0, effect)
            for root in roots:
                self.assertEqual((root / "observed").read_text(), "effect")
            write_rules("exported")
            journal = request("journal-ordinary", early, f"exported|{early}|early",
                              journal=True)
            self.assertEqual(journal.get("capsule.consumed_target.result.cap", 0),
                             0, journal)
            self.assertEqual(scope.get("dependency.authoritative_node_constructions"),
                             2, scope)
            for counters in (unsupported, effect, journal):
                self.assertEqual(counters.get("dependency.authoritative_node_constructions"),
                                 5 if mixed else 2, counters)
                self.assertEqual(counters.get("capsule.paged.aggregate_consumed_roots", 0),
                                 0, counters)
            print(json.dumps({"scoped_vpath_provider": {
                phase: {name: count for name, count in counters.items()
                        if name.startswith("capsule.query.") or
                        name in ("capsule.consumed_target.result.cap",
                                 "dependency.authoritative_node_constructions")}
                for phase, counters in (
                    ("warm", warm), ("equal", equal), ("stable", stable),
                    ("changed", changed), ("scope", scope),
                    ("unsupported", unsupported), ("effect", effect),
                    ("journal", journal))
            }}, sort_keys=True))

    def test_store_does_not_coalesce_unreadable_availability_probe(self):
        self.check_candidate_availability(unreadable=True)

    def test_vpath_candidate_availability_replaces_equal_tape(self):
        with tempfile.TemporaryDirectory(prefix="omktr-vpath-availability-") as tmp:
            enabled, ordinary, direct = (Path(tmp) / mode
                                         for mode in ("enabled", "ordinary", "direct"))
            roots = enabled, ordinary, direct
            makefile = (
                ".SUFFIXES:\nvpath % first second\n"
                "result.cap: item.mid\n\t@printf x >> actions; cp $< $@\n"
                "%.mid: feature.choice outer_gate\n\t@cp $< $@\n"
                "%.mid: base\n\t@cp $< $@\n"
                "%.choice: new_input\n\t@cp $< $@\n"
                "%.choice: old_gate obsolete_tail\n\t@cp $< $@\n")
            for root in roots:
                (root / "first").mkdir(parents=True)
                (root / "second").mkdir()
                (root / "Makefile").write_text(makefile)
                for name in ("base", "obsolete_tail", "second/new_input"):
                    (root / name).write_text("base")

            def request(label):
                commands = []
                for root in roots:
                    flags = ["--internal-graph-capsules=off"]
                    if root == enabled:
                        flags = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                 "--internal-capsule-validation=scan",
                                 f"--stats-json={label}.jsonl"]
                    if root != direct:
                        flags.extend(("--emit-ninja=.", "--no-cache"))
                    run([str(BINARY), "-r", "-j1", *flags, "result.cap"], cwd=root)
                    if root != direct:
                        command = run(["ninja", "-t", "commands", "-s",
                                       "result.cap"], cwd=root).replace(
                                           str(root), "<workspace>")
                        commands.append(re.sub(r"\.omktr-objects/env-[0-9]+",
                                               ".omktr-objects/env-<id>", command))
                        run(["ninja", "-j1", "result.cap"], cwd=root)
                    self.assertEqual((root / "result.cap").read_text(), "base")
                    self.assertEqual((root / "actions").read_text(), "x")
                self.assertEqual(commands[0], commands[1])
                return read_counters(enabled / f"{label}.jsonl")

            request("cold")
            request("output-kinds")
            warm = request("warm")
            self.assertGreater(warm.get("capsule.accepted_packets", 0), 0, warm)
            for root in roots:
                (root / "first/new_input").write_text("base")
            equal = request("earlier-provider")
            for counter in ("availability_recomputations", "availability_equal",
                            "equal_availability_traces_retained"):
                self.assertGreater(equal.get("capsule.query." + counter, 0), 0, equal)
            stable = request("new-tape")
            self.assertGreater(stable.get("capsule.accepted_packets", 0), 0, stable)
            # Touch only the newly adopted earlier edge. The later fallback
            # remains viable, so this must rebuild an equal availability tape.
            for root in roots:
                (root / "first/new_input").unlink()
                self.assertTrue((root / "second/new_input").is_file())
            later = request("earlier-provider-removed")
            for counter in ("availability_recomputations", "availability_equal",
                            "equal_availability_traces_retained"):
                self.assertGreater(later.get("capsule.query." + counter, 0),
                                   0, later)
            later_stable = request("later-provider-stable")
            self.assertGreater(later_stable.get("capsule.accepted_packets", 0),
                               0, later_stable)
            for root in roots:
                (root / "second/new_input").unlink()
            changed = request("new-tape-dependency")
            self.assertGreater(changed.get("capsule.query.availability_changed", 0),
                               0, changed)
            self.assertGreater(changed.get("capsule.query.store_refused_components", 0),
                               0, changed)
            for root in roots:
                (root / "new_input").symlink_to("new_input")
            refused = request("unreadable-candidate")
            self.assertEqual(refused.get("capsule.accepted_packets", 0), 0, refused)
            print(json.dumps({"vpath_availability_tape": {
                phase: {key: value for key, value in counters.items()
                        if key.startswith("capsule.query.")
                        or key == "capsule.accepted_packets"}
                for phase, counters in (
                    ("earlier-added", equal), ("earlier-stable", stable),
                    ("earlier-only-removed", later), ("later-stable", later_stable),
                    ("later-removed", changed), ("unreadable", refused))
            }}, sort_keys=True), flush=True)

    def test_typed_demand_fallback_reaches_later_availability_packet(self):
        for companion_first in (True, False):
            with self.subTest(companion_first=companion_first):
                self.check_candidate_availability(typed_demand=True,
                                                  companion_first=companion_first)

    def test_typed_owner_and_selection_callback_share_demand(self):
        for companion_first in (True, False):
            with self.subTest(companion_first=companion_first):
                self.check_candidate_availability(typed_demand=True,
                                                  live_typed=True,
                                                  companion_first=companion_first)

    def test_ordered_directory_membership_in_live_availability(self):
        for directory_first in (False, True):
            with self.subTest(directory_first=directory_first):
                self.check_ordered_directory_membership(directory_first)

    def check_ordered_directory_membership(self, directory_first):
        choice_rules = (
            "%.choice: deps/%.*\n\t@cp $< $@\n",
            "%.choice: old_gate obsolete_tail\n\t@cp $< $@\n",
        )
        if directory_first:
            choice_rules = tuple(reversed(choice_rules))
        makefile = (
            ".SUFFIXES:\n"
            "KNOWN := $(origin deps/feature.a) $(origin deps/feature.z) "
            "$(origin deps/feature.*)\n"
            "result.cap: item.mid\n\t@cp $< $@\n"
            "%.mid: feature.choice outer_gate\n\t@cp $< $@\n"
            "%.mid: base\n\t@cp $< $@\n"
            + "".join(choice_rules) +
            ".PHONY: companion\ncompanion: companion-output\n"
            "companion-output: companion.in\n\t@cp companion.in companion-output\n"
        )
        for companion_first in (False, True):
            with self.subTest(companion_first=companion_first), tempfile.TemporaryDirectory(
                    prefix="omktr-directory-callback-") as tmp:
                enabled, ordinary, direct = (Path(tmp) / name
                                             for name in ("enabled", "ordinary", "direct"))
                roots = (enabled, ordinary, direct)
                for root in roots:
                    (root / "deps").mkdir(parents=True)
                    (root / "Makefile").write_text(makefile)
                    for name in ("base", "old_gate", "obsolete_tail"):
                        (root / name).write_text("retained")
                    (root / "companion.in").write_text("independent")
                    (root / "deps/feature.z").write_text("z")
                goals = ["companion", "result.cap"] if companion_first else [
                    "result.cap", "companion"]

                def generate(label, expected="retained"):
                    stats = enabled / (label + ".jsonl")
                    for root in roots:
                        if root == enabled:
                            options = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                       "--internal-capsule-validation=scan", "--internal-capsule-snapshot=arena",
                                       "--internal-capsule-refresh=delta", f"--stats-json={stats}"]
                        else:
                            options = ["--internal-graph-capsules=off"]
                        if root != direct:
                            options.extend(("--emit-ninja=.", "--no-cache"))
                        run([str(BINARY), "-r", "-j1", *options, *goals], cwd=root)
                        if root != direct:
                            run(["ninja", "-j1", *goals], cwd=root)
                        self.assertEqual((root / "result.cap").read_text(), expected)
                        self.assertEqual((root / "companion-output").read_text(),
                                         "independent")
                    row = json.loads(stats.read_text())
                    result = row["counters"]
                    if result.get("capsule.query.directory_reads", 0):
                        scan = row["converter_route"]["fact_census"]["by_route"]["scan"]
                        self.assertGreater(scan["directory"]["unique"], 0)
                    print(json.dumps({"directory_phase": label,
                                      "directory_first": directory_first,
                                      "companion_first": companion_first,
                                      "counters": {key: value for key, value in result.items()
                                                   if key.startswith(("capsule.query.",
                                                                      "capsule.mixed.",
                                                                      "capsule.paged.aggregate_consumed"))}},
                                     sort_keys=True), flush=True)
                    return result

                generate("cold")
                generate("output-kinds")
                warm = generate("warm")
                self.assert_typed_selection_demand("directory-warm", warm)

                if directory_first:
                    self.assertGreater(warm.get("capsule.query.directory_reads", 0), 0,
                                       warm)
                    for root in roots:
                        (root / "deps/feature.z").unlink()
                    empty = generate("equal-empty-before-literal-branch")
                    self.assertGreater(empty.get(
                        "capsule.query.equal_availability_traces_retained", 0), 0,
                        empty)
                    for root in roots:
                        (root / "deps/feature.z").write_text("z")
                    restored = generate("equal-directory-restored")
                    self.assertGreater(restored.get(
                        "capsule.query.equal_availability_traces_retained", 0), 0,
                        restored)
                for root in roots:
                    (root / "old_gate").unlink()
                    (root / "obsolete_tail").unlink()
                switch = generate("equal-new-directory")
                if directory_first:
                    self.assertEqual(switch.get(
                        "capsule.query.availability_recomputations", 0), 0, switch)
                else:
                    self.assertGreater(switch.get(
                        "capsule.query.equal_availability_traces_retained", 0), 0,
                        switch)
                warm = generate("directory-stable")
                self.assertGreater(warm.get("capsule.query.directory_reads", 0), 0, warm)
                self.assertEqual(warm.get("capsule.query.availability_recomputations", 0),
                                 0, warm)
                self.assertEqual(warm.get("capsule.query.scoped_domain_shallow_hits"), 1,
                                 warm)
                self.assertEqual(warm.get("capsule.query.scoped_domain_plans_installed"),
                                 1, warm)
                self.assertGreater(
                    warm.get("capsule.query.scoped_domain_queries_skipped", 0), 0, warm)
                self.assertGreater(
                    warm.get("capsule.query.scoped_domain_inputs_compared", 0), 0, warm)

                for root in roots:
                    (root / "deps/feature.a").write_text("a")
                added = generate("equal-added-member")
                self.assertGreater(added.get("capsule.query.directory_reads", 0), 0, added)
                self.assertGreater(added.get("capsule.query.directory_indexed_inputs", 0),
                                   0, added)
                self.assertGreater(added.get(
                    "capsule.query.equal_availability_traces_retained", 0), 0, added)
                self.assertEqual(added.get("capsule.query.scoped_domain_plans_installed"),
                                 2, added)
                self.assertEqual(added.get("capsule.query.scoped_domain_plans_retired"),
                                 1, added)
                self.assertEqual(added.get("capsule.query.authoritative_recaptures"),
                                 1, added)
                self.assert_typed_selection_demand("directory-added", added)

                for root in roots:
                    (root / "deps-other").mkdir()
                    (root / "deps-other/feature.a").write_text("unrelated directory")
                    (root / "deps/unrelated.txt").write_text("nonmatching member")
                unrelated = generate("equal-unrelated-paths")
                self.assertGreater(unrelated.get("capsule.query.directory_reads", 0),
                                   0, unrelated)
                self.assertEqual(unrelated.get(
                    "capsule.query.availability_recomputations", 0), 0, unrelated)
                self.assertEqual(unrelated.get("capsule.query.scoped_domain_shallow_hits"),
                                 1, unrelated)
                self.assert_typed_selection_demand("directory-unrelated", unrelated)

                for root in roots:
                    (root / "deps/feature.z").unlink()
                    (root / "deps/feature.z").write_text("z")
                same = generate("equal-entry-reorder")
                self.assertGreater(same.get("capsule.query.directory_reads", 0), 0, same)
                self.assertEqual(same.get("capsule.query.availability_recomputations", 0),
                                 0, same)
                self.assertEqual(same.get("capsule.query.scoped_domain_shallow_hits"),
                                 1, same)

                for root in roots:
                    (root / "deps/feature.a").unlink()
                    (root / "deps/feature.z").unlink()
                removed = generate("unequal-empty-directory")
                for key in ("directory_reads", "availability_changed",
                            "store_refused_components", "ordered_value_cutoffs"):
                    self.assertGreater(removed.get("capsule.query." + key, 0), 0, removed)
                self.assertEqual(removed.get("capsule.query.scoped_domain_changed"), 1,
                                 removed)
                self.assertEqual(removed.get("capsule.query.scoped_domain_shallow_hits", 0),
                                 0, removed)
                self.assert_typed_selection_demand("directory-empty", removed)

                for root in roots:
                    for name in ("z", "a"):
                        (root / ("deps/feature." + name)).write_text(name)
                    (root / "outer_gate").write_text("available")
                    for name in ("result.cap", "item.mid"):
                        (root / name).unlink(missing_ok=True)
                generate("new-selected-ordered-members", "a")
                query = run(["ninja", "-t", "query", "feature.choice"], cwd=enabled)
                self.assertIn("deps/feature.a", query)
                self.assertIn("deps/feature.z", query)
                self.assertLess(query.index("deps/feature.a"), query.index("deps/feature.z"))

                for root in roots:
                    (root / "deps").rename(root / "saved-deps")
                    (root / "deps").symlink_to("saved-deps", target_is_directory=True)
                    (root / "saved-deps/feature.a").write_text("new a")
                    for name in ("result.cap", "item.mid", "feature.choice"):
                        (root / name).unlink(missing_ok=True)
                unsupported = generate("untrusted-directory-alias", "new a")
                self.assertEqual(unsupported.get("capsule.mixed.selection_retained_roots", 0),
                                 0, unsupported)
                self.assertEqual(unsupported.get("capsule.query.directory_reads", 0),
                                 0, unsupported)

    def test_typed_selection_demand_launches_owned_generation(self):
        for companion_first in (True, False):
            with self.subTest(companion_first=companion_first):
                self.check_candidate_availability(typed_demand=True,
                                                  live_typed=True,
                                                  companion_first=companion_first,
                                                  owned_launch=True)

    def check_candidate_availability(self, *, unreadable=False, typed_demand=False,
                                     live_typed=False, companion_first=True,
                                     owned_launch=False):
        with tempfile.TemporaryDirectory(prefix="omktr-availability-") as tmp:
            enabled, ordinary, direct = (Path(tmp) / name
                                         for name in ("enabled", "ordinary", "direct"))
            roots = (enabled, ordinary, direct)
            makefile = (
                ".SUFFIXES:\nresult.cap: item.mid\n\t@cp $< $@\n"
                "%.mid: feature.choice outer_gate\n\t@printf selected > $@\n"
                "%.mid: base\n\t@cp $< $@\n"
                "%.choice: new_input\n\t@cp $< $@\n"
                "%.choice: old_gate obsolete_tail\n\t@cp $< $@\n"
            )
            goals = ["result.cap"]
            if typed_demand:
                goals.insert(0 if companion_first else 1, "companion")
                makefile += (".PHONY: companion\ncompanion: companion-output\n"
                             "companion-output: companion.in\n")
                makefile += ("\t@printf x >> companion-actions; "
                             "cp companion.in companion-output\n"
                             if live_typed else "\t@cp $< $@\n")
            for root in roots:
                root.mkdir()
                (root / "Makefile").write_text(makefile)
                for name in ("base", "old_gate", "obsolete_tail"):
                    (root / name).write_text("retained")
                if typed_demand:
                    (root / "companion.in").write_text("independent")

            def generate(label, expected, companion="independent",
                         companion_actions=1):
                for root in roots:
                    owned = owned_launch and root == enabled
                    environment = None
                    options = ["--internal-graph-capsules=off"]
                    if root == enabled:
                        options = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                   "--internal-capsule-validation=scan",
                                   f"--stats-json={label}.jsonl"]
                        if typed_demand:
                            options += ["--internal-capsule-snapshot=arena", "--internal-capsule-refresh=delta"]
                    if owned:
                        options.append("--internal-emission-shards=force")
                        environment = dict(os.environ, OMKTR_WORKSPACE_BUILD="1")
                        environment.pop("r", None)
                    if root != direct:
                        options.extend(("--emit-ninja=.", "--no-cache"))
                    run([str(BINARY), "-r", "-j1", *options, *goals],
                        cwd=root, env=environment)
                    if owned:
                        launcher = ["sh", "./ninja.sh"]
                        generation = (root / "ninja.sh").resolve().parent
                        self.assertEqual((root / "build.ninja").resolve().parent,
                                         generation)
                        counters = read_counters(root / f"{label}.jsonl")
                        self.assertEqual(counters.get(
                            "emission.shards.owned_publication_checks"), 1, counters)
                        self.assertIn(b"emission-manifest-v2",
                                      (generation / ".omktr-shard-manifest").read_bytes())
                        descriptors = (
                            generation / ".omktr-recipe-descriptors").read_bytes()
                        self.assertIn(b"recipe-descriptor-manifest-v3", descriptors)
                        if label in ("warm", "new-leaf-only", "new-graph"):
                            for target in ("companion-output", "result.cap"):
                                command = run([*launcher, "-t", "commands", "-s",
                                               target], cwd=root, env=environment)
                                self.assertIn("OMKTR_REQUIRE_RECIPE_AUTHORITY=1 ",
                                              command)
                                recipe = root / shlex.split(command)[-1]
                                self.assertEqual(recipe.parent.resolve(),
                                                 root / ".recipes")
                                self.assertRegex(recipe.name,
                                                 r"^[0-9a-f]+\.packed-[0-9]+$")
                                self.assertTrue(os.readlink(recipe).startswith("omktr-p1:"))
                                self.assertIn(recipe.name.encode(), descriptors)
                        run([*launcher, "-j1", *goals], cwd=root, env=environment)
                        print(json.dumps({"owned_selection_phase": label,
                                          "companion_first": companion_first,
                                          "generation": generation.name,
                                          "publication_checks": counters[
                                              "emission.shards.owned_publication_checks"]}),
                              flush=True)
                    elif root != direct:
                        run(["ninja", "-j1", *goals], cwd=root)
                    self.assertEqual((root / "result.cap").read_text(), expected)
                    if typed_demand:
                        self.assertEqual((root / "companion-output").read_text(),
                                         companion)
                    if live_typed:
                        self.assertEqual((root / "companion-actions").read_text(),
                                         "x" * companion_actions)
                return read_counters(enabled / f"{label}.jsonl")

            generate("cold", "retained")
            generate("output-kinds", "retained")
            warm = generate("warm", "retained")
            self.assertGreater(warm.get("capsule.accepted_packets", 0), 0, warm)
            if live_typed:
                self.assert_typed_selection_demand("warm", warm)

            for root in roots:
                (root / "old_gate").unlink()
                (root / "obsolete_tail").unlink()
                if not live_typed:
                    (root / "obsolete_tail").symlink_to("obsolete_tail")
                if unreadable:
                    (root / "new_input").symlink_to("new_input")
                else:
                    (root / "new_input").write_text("available through a different rule")
            if unreadable:
                refused = generate("unreadable-new-leaf", "retained")
                self.assertGreater(refused.get("capsule.query.availability_recomputations", 0),
                                   0, refused)
                self.assertGreater(refused.get("capsule.query.store_refused_components", 0),
                                   0, refused)
                key = "capsule.fact_checks.callback.selection_availability."
                self.assertEqual(refused[key + "attempted"],
                                 refused[key + "refused"], refused)
                self.assertGreater(refused[key + "refused"], 0, refused)
                self.assertNotIn(key + "completed", refused)
                for name in ("availability_equal", "availability_changed",
                             "repeated_pure_refusals", "equal_availability_traces_retained"):
                    self.assertEqual(refused.get("capsule.query." + name, 0), 0, refused)
                print(json.dumps({"unreadable_availability":
                                  {name: value for name, value in refused.items()
                                   if name.startswith(("capsule.query.", key))}},
                                 sort_keys=True))
                return
            equal = generate("equal-switch", "retained")
            for name in ("availability_equal", "ordered_value_cutoffs",
                         "obsolete_edges_skipped", "equal_availability_traces_staged",
                         "equal_availability_traces_retained"):
                self.assertGreater(equal.get("capsule.query." + name, 0), 0, equal)
            self.assertEqual(equal.get("capsule.query.availability_recomputations"), 1, equal)
            self.assertEqual(equal.get("capsule.query.private_producer_recomputations", 0), 0,
                             equal)
            self.assertGreater(equal.get("capsule.accepted_packets", 0), 0, equal)
            if live_typed:
                self.assert_typed_selection_demand("equal-switch", equal)
                self.assertEqual(equal.get("capsule.consumed_target.result.cap"),
                                 1, equal)
            elif typed_demand:
                self.assertEqual(equal.get("capsule.aggregate.typed_demand_fallbacks"), 1,
                                 equal)
                self.assertEqual(equal.get("capsule.component.direct_roots", 0), 0, equal)
                self.assertEqual(equal.get("capsule.consumed_target.result.cap"), 1, equal)
            stable = generate("new-trace-warm", "retained")
            self.assertEqual(stable.get("capsule.query.availability_recomputations", 0), 0,
                             stable)
            self.assertGreater(stable.get("capsule.accepted_packets", 0), 0, stable)
            if live_typed:
                self.assert_typed_selection_demand("new-trace-warm", stable)
                for root in roots:
                    with (root / "Makefile").open("a") as stream:
                        stream.write("UNRELATED := different\n")
                unrelated = generate("unrelated-global", "retained")
                self.assert_typed_selection_demand("unrelated-global", unrelated)

            # Change only the leaf which had not been reached in the old branch.
            for root in roots:
                (root / "new_input").unlink()
            changed = generate("new-leaf-only", "retained")
            for name in ("availability_changed", "store_refused_components",
                         "authoritative_recaptures", "ordered_value_cutoffs"):
                self.assertGreater(changed.get("capsule.query." + name, 0), 0, changed)
            self.assertEqual(changed.get("capsule.query.availability_recomputations"), 1,
                             changed)
            self.assertEqual(changed.get("capsule.query.repeated_pure_refusals"), 1,
                             changed)
            if live_typed:
                self.assert_typed_selection_demand("new-leaf-only", changed)
                self.assertGreater(changed.get(
                    "capsule.mixed.selection_prelude_restored", 0), 0, changed)

            for root in roots:
                (root / "new_input").write_text("changed leaf")
                (root / "outer_gate").write_text("now eligible")
            selected = generate("new-graph", "selected")
            self.assertGreater(selected.get("capsule.query.store_refused_components", 0),
                               0, selected)
            if live_typed:
                self.assert_typed_selection_demand("new-graph", selected)
                for root in roots:
                    (root / "companion.in").unlink()
                    os.link(root / "outer_gate", root / "companion.in")
                    os.utime(root / "companion-output", (1, 1))
                overlap = generate("overlapping-source", "selected",
                                   companion="now eligible", companion_actions=2)
                self.assertEqual(overlap.get("capsule.mixed.selection_retained_roots", 0),
                                 0, overlap)
                self.assertEqual(overlap.get("capsule.paged.aggregate_consumed_roots", 0),
                                 0, overlap)
                for root in roots:
                    (root / "companion.in").unlink()
                    (root / "companion.in").write_text("independent")
                    path = root / "Makefile"
                    path.write_text(path.read_text().replace(
                        "cp companion.in companion-output",
                        "printf '%s' '$(LOCAL)' > companion-output")
                        + "companion-output: LOCAL := scoped\n")
                    os.utime(root / "companion-output", (1, 1))
                scoped = generate("changed-scope", "selected",
                                  companion="scoped", companion_actions=3)
                self.assertEqual(scoped.get("capsule.mixed.selection_retained_roots", 0),
                                 0, scoped)
                self.assertEqual(scoped.get("capsule.paged.aggregate_consumed_roots", 0),
                                 0, scoped)
            receipt = ("typed_owned_and_availability" if owned_launch
                       else "typed_and_availability" if live_typed
                       else "typed_demand_availability" if typed_demand
                       else "candidate_availability")
            print(json.dumps({receipt:
                              {label: {key: value for key, value in counters.items()
                                       if key.startswith("capsule.query.") or
                                       key.startswith("capsule.mixed.") or
                                       key.startswith("capsule.paged.aggregate_consumed_") or
                                       key in ("capsule.accepted_packets",
                                               "capsule.aggregate.typed_demand_fallbacks",
                                               "capsule.consumed_target.result.cap")}
                               for label, counters in (("warm", warm), ("equal", equal),
                                                       ("stable", stable), ("changed", changed),
                                                       ("selected", selected))}},
                             sort_keys=True))

    def assert_typed_selection_demand(self, phase, counters):
        self.assertEqual(counters.get("capsule.mixed.selection_retained_roots"),
                         1, counters)
        self.assertEqual(counters.get("capsule.paged.aggregate_consumed_roots"),
                         1, counters)
        self.assertEqual(counters.get("capsule.paged.aggregate_consumed_nodes"),
                         3, counters)
        self.assertEqual(counters.get("capsule.snapshot.aggregate_emitted"),
                         1, counters)
        if phase in ("warm", "provider-warm"):
            self.assertNotIn("capsule.ordinary_reconstructions", counters)
        print(json.dumps({"typed_selection_phase": phase,
                          "counters": {name: value for name, value in counters.items()
                                       if name.startswith(("capsule.mixed.",
                                                           "capsule.query.",
                                                           "capsule.paged.aggregate_consumed_"))
                                       or name == "capsule.snapshot.aggregate_emitted"}},
                         sort_keys=True), flush=True)

    def test_store_rechecks_changed_private_source_kind(self):
        with tempfile.TemporaryDirectory(prefix="omktr-source-kind-") as tmp:
            enabled, ordinary, direct = (Path(tmp) / name
                                         for name in ("enabled", "ordinary", "direct"))
            for root in (enabled, ordinary, direct):
                root.mkdir()
                (root / "Makefile").write_text(
                    ".SUFFIXES:\nresult.cap: input.dat\n"
                    "\t@if test -d $<; then printf directory; else cat $<; fi > $@\n")
                (root / "input.dat").write_text("regular")

            def convert(root, label, expected):
                flags = ["--internal-graph-capsules=off"]
                if root == enabled:
                    flags = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                             f"--stats-json={label}.jsonl"]
                if root != direct:
                    flags.extend(("--emit-ninja=.", "--no-cache"))
                run([str(BINARY), "-r", "-j1", *flags, "result.cap"], cwd=root)
                if root != direct:
                    run(["ninja", "-j1"], cwd=root)
                self.assertEqual((root / "result.cap").read_text(), expected)

            for label in ("cold", "output-kind", "warm"):
                convert(enabled, label, "regular")
            warm = read_counters(enabled / "warm.jsonl")
            self.assertGreater(warm.get("capsule.accepted_packets", 0), 0, warm)
            for root in (enabled, ordinary, direct):
                if root != enabled:
                    convert(root, "before", "regular")
                source = root / "input.dat"
                source.unlink()
                source.mkdir()
                later = (root / "result.cap").stat().st_mtime_ns + 1_000_000_000
                os.utime(source, ns=(later, later))
                convert(root, "changed", "directory")
            changed = read_counters(enabled / "changed.jsonl")
            for name in ("ordered_value_cutoffs", "authoritative_private_leaves",
                         "store_refused_components"):
                self.assertGreater(changed.get("capsule.query." + name, 0), 0, changed)

    def test_private_pattern_provider_and_exported_shadow_fall_back(self):
        provider = (".SUFFIXES:\nVPATH = early:late\nresult.cap: item.mid\n"
                    "\t@cp $< $@\n%.mid: input\n\t@cp $< $@\n")
        exported = (".SUFFIXES:\nexport MODE = global\n"
                    "item.mid: export MODE = shadow\nresult.cap: item.mid\n"
                    "\t@cp $< $@\n%.mid: input\n\t@printf '%s' \"$$MODE\" > $@\n")
        for makefile in (provider, exported):
            with self.subTest(vpath=makefile == provider), tempfile.TemporaryDirectory(
                    prefix="omktr-private-selected-refused-") as tmp:
                for policy in ("reuse", "off"):
                    root = Path(tmp) / policy
                    root.mkdir()
                    (root / "Makefile").write_text(makefile)
                    if makefile == provider:
                        (root / "early").mkdir()
                        (root / "late").mkdir()
                        paths = ["late/input", "early/input"]
                    else:
                        paths = ["input", "input"]
                    for step, path in enumerate(paths):
                        (root / path).write_text(f"bytes-{step}")
                        if step == 1 and makefile == exported:
                            (root / "Makefile").write_text(
                                makefile.replace("export MODE = shadow", "export MODE = changed"))
                        stats = root / f"stats-{step}.jsonl"
                        controls = [f"--internal-graph-capsules={policy}"]
                        if policy == "reuse":
                            controls += ["--internal-capsule-engine=arena",
                                         "--internal-capsule-validation=scan"]
                        run([str(BINARY), "--emit-ninja=.", "--no-cache", "-r", "-j1",
                             *controls,
                             f"--stats-json={stats}", "result.cap"], cwd=root)
                        run(["ninja", "-j1"], cwd=root)
                        expected = (f"bytes-{step}" if makefile == provider
                                    else ("shadow", "changed")[step])
                        self.assertEqual((root / "result.cap").read_text(), expected)
                        counters = read_counters(stats)
                        self.assertEqual(
                            counters.get("capsule.query.authoritative_private_selections", 0),
                            0, counters)

    def test_scoped_private_selection_uses_current_ordinary_resolution(self):
        makefile = (".SUFFIXES:\nresult.cap: export MODE = scoped\n"
                    "result.cap: item.mid\n\t@cp $< $@\n"
                    "%.mid: gate\n\t@printf 'first:%s' \"$$MODE\" > $@\n"
                    "%.mid: base\n\t@printf 'second:%s' \"$$MODE\" > $@\n")
        with tempfile.TemporaryDirectory(prefix="omktr-scoped-selection-") as tmp:
            roots = {name: Path(tmp) / name for name in ("reuse", "off", "direct")}
            for root in roots.values():
                root.mkdir()
                (root / "Makefile").write_text(makefile)
                (root / "base").write_text("base")
            for step in range(4):
                if step == 3:
                    for root in roots.values():
                        (root / "gate").write_text("gate")
                expected = "first:scoped" if step == 3 else "second:scoped"
                for name, root in roots.items():
                    for output in ("result.cap", "item.mid"):
                        (root / output).unlink(missing_ok=True)
                    stats = root / f"stats-{step}.jsonl"
                    flags = ["--internal-graph-capsules=off"]
                    if name == "reuse":
                        flags = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                 "--internal-capsule-validation=scan"]
                    if name != "direct":
                        flags.extend(("--emit-ninja=.", "--no-cache"))
                    run([str(BINARY), "-r", "-j1", *flags,
                         f"--stats-json={stats}", "result.cap"], cwd=root)
                    if name != "direct":
                        run(["ninja", "-j1"], cwd=root)
                    self.assertEqual((root / "result.cap").read_text(), expected)
                    if name == "reuse":
                        counters = read_counters(stats)
                        self.assertEqual(counters.get(
                            "capsule.query.authoritative_private_selections", 0),
                            0, counters)

    def test_vpath_inherited_edges_keep_current_ordinary_scope(self):
        with tempfile.TemporaryDirectory(prefix="omktr-vpath-inherited-") as tmp:
            parent = "OMKTR_VPATH_SCOPE_PARENT"
            env = dict(os.environ)
            env.pop(parent, None)
            for mode in ("reuse", "off", "direct"):
                with self.subTest(mode=mode):
                    root = Path(tmp) / mode
                    (root / "later").mkdir(parents=True)
                    (root / "earlier").mkdir()
                    rules = [
                        ".SUFFIXES:", "VPATH := later", "vpath %.src earlier",
                        ".PHONY: all", f"all: export {parent} := inherited",
                        "all: normal.cap | order.cap",
                        "normal.cap: .KATI_VALIDATIONS := check.cap",
                    ]
                    for path in ("normal", "order", "check"):
                        (root / "later" / f"{path}.src").touch()
                        rules.extend([
                            f"{path}.cap: MODE := {path}",
                            f"{path}.cap: {path}.src",
                            f"\t@printf '%s|%s|%s|%s' '$({parent})' "
                            f"\"$${{{parent}-absent}}\" '$(MODE)' '$<' > $@",
                        ])
                    (root / "Makefile").write_text("\n".join(rules) + "\n")
                    flags = ["--internal-graph-capsules=off"]
                    if mode == "reuse":
                        flags = ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                                 "--internal-capsule-validation=scan"]
                    flags.append("--use-ninja-validations")
                    if mode != "direct":
                        flags.extend(("--emit-ninja=.", "--no-cache"))
                    for step in range(3):
                        if step == 2:
                            for name in ("normal", "order", "check"):
                                candidate = root / "earlier" / f"{name}.src"
                                candidate.touch()
                                output = root / f"{name}.cap"
                                if output.exists():
                                    os.utime(output, (1, 1))
                                    self.assertLess(output.stat().st_mtime_ns,
                                                    candidate.stat().st_mtime_ns)
                        location = "earlier" if step == 2 else "later"
                        stats = root / f"stats-{step}.jsonl"
                        run([str(BINARY), "-r", "-j1", *flags,
                             f"--stats-json={stats}", "all"], cwd=root, env=env)
                        if mode != "direct":
                            run(["ninja", "-j1", "all"], cwd=root, env=env)
                            self.assertEqual((root / "check.cap").read_text(),
                                             f"inherited|absent|check|{location}/check.src")
                        for name in ("normal", "order"):
                            self.assertEqual(
                                (root / f"{name}.cap").read_text(),
                                f"inherited|inherited|{name}|{location}/{name}.src")
                        if mode == "reuse":
                            counters = read_counters(stats)
                            self.assertGreater(
                                counters.get("resolved.vpath_live_queries", 0), 0,
                                counters)
                            for name in ("normal", "order", "check"):
                                self.assertEqual(counters.get(
                                    f"capsule.consumed_target.{name}.cap", 0), 0,
                                    counters)

    def test_journal_disconnection_falls_back_to_current_resolution(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as tmp, running_monitor(
                tmp, "query-disconnected-daemon.log"):
            root = Path(tmp)
            (root / "a.c").write_text("c")
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: a.o\n"
                "%.o: %.x\n\t@printf x > $@\n"
                "%.o: %.c\n\t@printf c > $@\n")
            sequence = 0

            def generate():
                nonlocal sequence
                sequence += 1
                stats = root / f"disconnect-{sequence}.jsonl"
                run([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                     "--internal-capsule-engine=arena", "--internal-capsule-validation=journal",
                     f"--stats-json={stats}", "all"], cwd=root)
                run(["ninja", "-j1"], cwd=root)
                return read_counters(stats)

            generate()
            generate()
            generate()
            run([str(BINARY), "--monitor", "stop"], cwd=root)
            (root / "a.x").write_text("x")
            counters = generate()
            self.assertEqual((root / "a.o").read_text(), "x")
            self.assertGreater(counters.get("capsule.journal.monitor_unavailable", 0), 0)
            self.assertGreater(counters.get("capsule.journal.fallback_ordinary", 0), 0)

    def test_journal_external_provider_root_rechecks_candidates(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as tmp:
            root = Path(tmp)
            build, source = root / "build", root / "source"
            build.mkdir()
            source.mkdir()
            (source / "item.c").write_text("c")
            (build / "Makefile").write_text(
                f"VPATH := {source}\n.SUFFIXES:\n.PHONY: all\nall: item.o\n"
                "%.o: %.x\n\t@printf x > $@\n"
                "%.o: %.c\n\t@printf c > $@\n")
            with running_monitor(build, "query-external-daemon.log"):
                sequence = 0

                def generate():
                    nonlocal sequence
                    sequence += 1
                    stats = build / f"external-{sequence}.jsonl"
                    run([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                         "--internal-capsule-engine=arena", "--internal-capsule-validation=journal",
                         f"--stats-json={stats}", "all"], cwd=build)
                    run(["ninja", "-j1"], cwd=build)
                    return read_counters(stats)

                generate()
                generate()
                (source / "item.x").write_text("x")
                counters = generate()
                self.assertEqual((build / "item.o").read_text(), "x")
                # The current VPATH graph gate conservatively uses ordinary
                # resolution; the native client separately exercises intervals.
                self.assertEqual(counters.get("capsule.journal.intervals", 0), 0)

    def test_journal_mmap_source_uses_ordinary_freshness(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as tmp, running_monitor(
                tmp, "query-mmap-daemon.log"):
            root = Path(tmp)
            source = root / "leaf.src"
            source.write_bytes(b"before")
            (root / "Makefile").write_text(
                ".SUFFIXES:\nresult.cap: leaf.src\n\tcp $< $@\n")
            sequence = 0

            def generate():
                nonlocal sequence
                sequence += 1
                stats = root / f"mmap-{sequence}.jsonl"
                run([str(BINARY), "--emit-ninja=.", "--no-cache", "-r", "--internal-graph-capsules=reuse",
                     "--internal-capsule-engine=arena", "--internal-capsule-validation=journal",
                     f"--stats-json={stats}", "result.cap"], cwd=root)
                run(["ninja", "-j1"], cwd=root)
                return read_counters(stats)

            generate()
            generate()
            generate()
            with source.open("r+b") as stream, mmap.mmap(
                    stream.fileno(), 0, access=mmap.ACCESS_WRITE) as view:
                view[:] = b"after!"
                view.flush()
                counters = generate()
                self.assertEqual((root / "result.cap").read_bytes(), b"after!")
                self.assertGreater(counters.get("capsule.journal.ordinary_reads", 0), 0)

    def test_fact_census_deduplicates_probe_shared_by_two_roots(self):
        with tempfile.TemporaryDirectory(prefix="omktr-fact-census-") as tmp:
            root = Path(tmp)
            stats = root / "census.jsonl"
            (root / "common").write_text("authoritative")
            (root / "Makefile").write_text(
                ".SUFFIXES:\n%.output: common\n\t@cp $< $@\n")
            args = [str(BINARY), "--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=off"]
            goals = ["a.output", "b.output"]
            run([*args, *goals], cwd=root)
            self.assertFalse(stats.exists())
            run([*args, f"--stats-json={stats}", *goals], cwd=root)
            row = json.loads(stats.read_text())
            census = row["converter_route"]["fact_census"]
            self.assertEqual(census["identity"], "scoped-logical-operation")
            observations = census["by_route"]["ordinary"]["exists"]
            self.assertEqual(census["by_scope"]["workspace-lexical"]["exists"], observations)
            self.assertGreater(observations["unique"], 0)
            self.assertGreater(observations["repeated"], 0)
            self.assertEqual(observations["overflow"], 0)
            run(["ninja", "-j1", *goals], cwd=root)
            for goal in goals:
                self.assertEqual((root / goal).read_text(), "authoritative")
            print(json.dumps({"fact_census_phase": "shared-probe",
                              "conversion": row}, sort_keys=True), flush=True)

    def test_journal_fallback_does_not_repeat_evaluation_effects(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as tmp, running_monitor(
                tmp, "query-effect-daemon.log"):
            root = Path(tmp)
            (root / "a.c").write_text("source")
            makefile = (".SUFFIXES:\n.PHONY: all\nall: a.o\n"
                        "%.o: %.x\n\t@printf x > $@\n"
                        "%.o: %.c\n\t@printf c > $@\n")
            (root / "Makefile").write_text(makefile)
            sequence = 0

            def generate(drop=None):
                nonlocal sequence
                sequence += 1
                stats = root / f"effects-{sequence}.jsonl"
                env = dict(os.environ)
                if drop:
                    env["OMKTR_TEST_FACT_METRICS_DROP"] = drop
                run([str(BINARY), "--emit-ninja=.", "--no-cache", "--internal-graph-capsules=reuse",
                     "--internal-capsule-engine=arena", "--internal-capsule-validation=journal",
                     f"--stats-json={stats}", "-j1", "all"], cwd=root, env=env)
                run(["ninja", "-j1"], cwd=root)
                row = json.loads(stats.read_text())
                if drop:
                    counters = row["counters"]
                    if ("converter_route_status" not in row and
                            not counters.get("capsule.converter.monitor_reads", 0)):
                        # Changing the environment can first replace the
                        # capsule advice without checking a retained fact.
                        return False
                    self.assertEqual(row["converter_route_status"], "incomplete")
                    self.assertNotIn("converter_route", row)
                    self.assertGreater(counters.get("capsule.journal.ordinary_reads", 0), 0)
                    if drop in ("dispatch", "both"):
                        self.assertNotIn("capsule.fact_checks.ledger.journal_requests",
                                         counters)
                    if drop in ("outcome", "both"):
                        self.assertNotIn("capsule.converter.ledger.journal_checked",
                                         counters)
                        self.assertNotIn("capsule.converter.ledger.journal_refused",
                                         counters)
                    print(json.dumps({"fact_census_phase": "forced-drop-" + drop,
                                      "conversion": row}, sort_keys=True), flush=True)
                    return True
                route = row["converter_route"]
                self.assertEqual(route["role"], "external")
                self.assertEqual(route["validation"], "journal")
                events = route["events"]
                self.assertEqual(route["monitor"],
                                 "invoked" if events["capsule.converter.monitor_reads"]
                                 else "selected-uninvoked")
                self.assertEqual(
                    events["capsule.fact_checks.ledger.journal_requests"],
                    events["capsule.converter.ledger.journal_checked"] +
                    events["capsule.converter.ledger.journal_refused"])
                self.assertLessEqual(events["capsule.journal.covered_intervals"],
                                     events["capsule.journal.intervals"])
                return events | row["counters"]

            generate()
            generate()
            warm = generate()
            self.assertGreater(warm.get("capsule.journal.intervals", 0), 0)
            run([str(BINARY), "--monitor", "stop"], cwd=root)
            offline = generate()
            self.assertEqual(offline["capsule.journal.covered_intervals"], 0)
            self.assertGreater(offline["capsule.journal.ordinary_reads"], 0)
            self.assertGreater(offline.get("capsule.journal.monitor_unavailable", 0), 0)
            self.assertGreater(offline.get("capsule.journal.fallback_ordinary", 0), 0)
            self.assertGreater(offline["capsule.converter.monitor_reads"], 0)
            for drop in ("dispatch", "outcome", "both"):
                self.assertTrue(any(generate(drop) for _ in range(3)), drop)
            (root / "Makefile").write_text("$(file >>effects,once)\n" + makefile)
            generate()
            effectful = generate()
            self.assertGreater(effectful.get("capsule.journal.fallback_ordinary", 0), 0)
            self.assertGreater(effectful.get("capsule.query.store_accepted_components", 0), 0)
            self.assertEqual((root / "effects").read_text(), "once\nonce\n")

    def test_live_selection_replaces_equal_trace(self):
        for mode in ([], ["--emit-ninja=.", "--no-cache"]):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(
                    prefix="omktr-query-selection-") as tmp:
                root = Path(tmp)
                (root / "Makefile").write_text(
                    ".SUFFIXES:\n.PHONY: all\nall: item.o\n"
                    "%.o: first second\n\t@printf preferred > $@\n"
                    "%.o: %.c\n\t@printf fallback > $@\n")
                (root / "item.c").write_text("source")
                sequence = 0

                def invoke():
                    nonlocal sequence
                    sequence += 1
                    stats = root / f"stats-{sequence}.jsonl"
                    run([str(BINARY), *mode, *ALL_FEATURES,
                         "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                         "--internal-selection-queries=reuse", "-j1",
                         f"--stats-json={stats}", "all"], cwd=root)
                    if mode:
                        run(["ninja", "-j1"], cwd=root)
                    return read_counters(stats)

                for _ in range(3):
                    invoke()
                self.assertEqual((root / "item.o").read_text(), "fallback")
                (root / "first").write_text("new prerequisite")
                counters = invoke()
                self.assertEqual((root / "item.o").read_text(), "fallback")
                self.assertGreater(
                    counters.get("capsule.query.selection_recomputed_equal", 0), 0)
                (root / "second").write_text("newly read prerequisite")
                counters = invoke()
                self.assertEqual((root / "item.o").read_text(), "preferred")
                self.assertGreater(
                    counters.get("capsule.query.selection_recomputed_changed", 0), 0)
                (root / "first").unlink()
                (root / "second").unlink()
                (root / "second").symlink_to("second")
                stamp = (root / "item.o").stat().st_mtime_ns + 2_000_000_000
                os.utime(root / "item.c", ns=(stamp, stamp))
                counters = invoke()
                self.assertEqual((root / "item.o").read_text(), "fallback")
                self.assertGreater(
                    counters.get("capsule.query.selection_recomputed_changed", 0), 0)
                self.assertEqual(
                    counters.get("capsule.query.selection_refresh_refusals", 0), 0)

    def test_live_selection_preserves_effects_and_symbol_order(self):
        effect = (".SUFFIXES:\n.SECONDEXPANSION:\n.PHONY: all\nall: item.o\n"
                  "%.o: $$(shell printf effect >> effects) %.c\n\t@cp $< $@\n")
        observer = (".SUFFIXES:\n.PHONY: all symbols\nall: item.o symbols\n"
                    "%.o: %.c\n\t@cp $< $@\n"
                    "symbols:\n\t@printf '%s' '$(.KATI_SYMBOLS)' > symbols\n")
        for mode in ([], ["--emit-ninja=.", "--no-cache"]):
            for source, witness in ((effect, "effects"), (observer, "symbols")):
                with self.subTest(mode=mode, witness=witness), tempfile.TemporaryDirectory(
                        prefix="omktr-query-observer-") as tmp:
                    root = Path(tmp) / "same-cwd"
                    results = []
                    for selection in ("off", "reuse"):
                        root.mkdir()
                        (root / "Makefile").write_text(source)
                        (root / "item.c").write_text("input")
                        command = [
                            str(BINARY), *mode, *ALL_FEATURES,
                            "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                            f"--internal-selection-queries={selection}", "-j1", "all",
                        ]
                        for edit in (False, True):
                            if edit:
                                (root / "Makefile").write_text(
                                    source + "\n.PHONY: witness\nwitness: ;\n")
                            run(command, cwd=root)
                            if mode:
                                run(["ninja", "-j1"], cwd=root)
                        self.assertEqual((root / "item.o").read_text(), "input")
                        results.append((root / witness).read_bytes())
                        shutil.rmtree(root)
                    self.assertTrue(results[0])
                    self.assertEqual(results[0], results[1])

    def test_live_selection_reads_nested_candidate_before_parent_tail(self):
        with tempfile.TemporaryDirectory(prefix="omktr-query-interleaved-") as tmp:
            root = Path(tmp)
            (root / "Makefile").write_text(
                ".SUFFIXES:\n.PHONY: all\nall: item.o\n"
                "%.o: first second\n\t@printf preferred > $@\n"
                "%.o: %.c\n\t@printf fallback > $@\n"
                "%irst: seed\n\t@cp $< $@\n")
            (root / "item.c").write_text("source")
            (root / "seed").write_text("first can be built")
            sequence = 0

            def invoke():
                nonlocal sequence
                sequence += 1
                stats = root / f"stats-{sequence}.jsonl"
                run([str(BINARY), "--emit-ninja=.", "--no-cache", *ALL_FEATURES,
                     "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena",
                     "--internal-selection-queries=reuse", "-j1",
                     f"--stats-json={stats}", "all"], cwd=root)
                run(["ninja", "-j1"], cwd=root)
                return read_counters(stats)

            def traces():
                _, _, payload = graph_fields((root / ".kati_selection").read_bytes())
                _, *entries = graph_fields(payload)
                self.assertEqual(len(entries) % 3, 0)
                result = []
                for key, answer, transcript in zip(entries[::3], entries[1::3],
                                                   entries[2::3]):
                    kind, *_ = graph_fields(key)
                    if kind != b"pick" or answer != b"0":
                        continue
                    observed = []
                    for record in graph_fields(transcript):
                        observation, *fields = graph_fields(record)
                        if observation == b"exists":
                            observed.append(fields[0])
                    if b"first" in observed:
                        result.append(observed)
                return result

            for _ in range(3):
                invoke()
            original, = traces()
            self.assertLess(original.index(b"first"), original.index(b"seed"))
            self.assertLess(original.index(b"seed"), original.index(b"second"))
            self.assertEqual((root / "item.o").read_text(), "fallback")
            (root / "seed").unlink()
            (root / "second").symlink_to("second")
            counters = invoke()
            changed, = traces()
            self.assertIn(b"seed", changed)
            self.assertNotIn(b"second", changed)
            self.assertEqual((root / "item.o").read_text(), "fallback")
            self.assertGreater(
                counters.get("capsule.query.selection_recomputed_equal", 0), 0)
            self.assertEqual(counters.get("capsule.query.selection_refresh_refusals", 0), 0)

    def test_reused_vpath_selection_keeps_regeneration_proof(self):
        for engine in (["--internal-graph-capsules=off"],
                       ["--internal-graph-capsules=reuse", "--internal-capsule-engine=arena"]):
            with self.subTest(engine=engine), tempfile.TemporaryDirectory(
                    prefix="omktr-selection-vpath-proof-") as tmp:
                root = Path(tmp)
                for directory in ("first", "second"):
                    (root / directory).mkdir()
                (root / "second/item.c").write_text("fallback")
                (root / "Makefile").write_text(
                    ".SUFFIXES:\nVPATH = first second\n.PHONY: all\nall: item.o\n"
                    "%.o: %.fast\n\t@cp $< $@\n%.o: %.c\n\t@cp $< $@\n")
                sequence = 0

                def invoke(extra=()):
                    nonlocal sequence
                    sequence += 1
                    stats = root / f"stats-{sequence}.jsonl"
                    run([str(BINARY), "--emit-ninja=.", *ALL_FEATURES,
                         *engine, "--internal-selection-queries=reuse", "-j1", *extra,
                         f"--stats-json={stats}", "all"], cwd=root)
                    run(["ninja", "-j1"], cwd=root)
                    return read_counters(stats)

                invoke()
                counters = invoke()
                self.assertGreater(counters.get("selection_pick_hits", 0), 0)
                self.assertGreater(counters.get("selection.provider_regen_rechecks", 0), 0)
                self.assertEqual((root / "item.o").read_text(), "fallback")
                (root / "first/item.fast").write_text("preferred")
                counters = invoke(())
                self.assertGreater(counters.get("regen.vpath_proof_refusals", 0), 0)
                self.assertEqual((root / "item.o").read_text(), "preferred")

    def test_provider_retarget_and_candidate_creation_in_both_modes(self):
        for mode in ([], ["--ninja", "--internal-graph-capsules=off"],
                     ["--ninja", "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena"]):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(
                    prefix="omktr-runtime-query-provider-") as tmp:
                root = Path(tmp)
                (root / "first").mkdir()
                (root / "second").mkdir()
                (root / "second/input").write_text("second")
                (root / "Makefile").write_text(
                    ".SUFFIXES:\nVPATH = first second\n.PHONY: all\n"
                    "all: output\noutput: input\n\t@cat $< > $@\n")
                command = [str(BINARY), *mode, "-j1", "all"]
                run(command, cwd=root)
                self.assertEqual((root / "output").read_text(), "second")
                stamp = (root / "output").stat().st_mtime_ns
                (root / "first/input").write_text("first")
                os.utime(root / "first/input", ns=(stamp + 2_000_000_000,) * 2)
                run(command, cwd=root)
                self.assertEqual((root / "output").read_text(), "first")
                (root / "first/input").unlink()
                os.utime(root / "second/input", ns=(stamp + 4_000_000_000,) * 2)
                run(command, cwd=root)
                self.assertEqual((root / "output").read_text(), "second")

    def test_build_provider_sidecar_order_and_content_projection(self):
        for mode in (["--ninja", "--internal-graph-capsules=off"],
                     ["--ninja", "--internal-graph-capsules=reuse", "--internal-capsule-engine=arena"]):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(
                    prefix="omktr-runtime-query-sidecar-") as tmp:
                root = Path(tmp)
                for directory in ("first", "second"):
                    (root / directory).mkdir()
                (root / "second/input").write_text("second")
                makefile = root / "Makefile"

                def configure(order):
                    makefile.write_text(
                        f".SUFFIXES:\nVPATH = {order}\n.PHONY: all\n"
                        "all: output\noutput: input\n\t@cat $< > $@\n")

                sequence = 0

                def invoke():
                    nonlocal sequence
                    sequence += 1
                    stats = root / f"stats-{sequence}.jsonl"
                    run([str(BINARY), *mode, "-j1", f"--stats-json={stats}", "all"], cwd=root)
                    return read_counters(stats)

                configure("first second")
                invoke()
                # Settle the first recipe's missing -> existing output probe
                # before isolating an independent source-content-only change.
                invoke()

                def current_sidecar():
                    stamp_path = (root / ".openmktr/ninja/.kati_stamp").resolve(strict=True)
                    return Path(str(stamp_path) + ".vpath")

                sidecar = current_sidecar()
                self.assertTrue(sidecar.is_file(), "VPATH proof was not published")
                original_proof = sidecar.read_bytes()
                sidecar_mtime = sidecar.stat().st_mtime_ns
                stamp = (root / "output").stat().st_mtime_ns
                (root / "second/input").write_text("content-only change")
                os.utime(root / "second/input", ns=(stamp + 2_000_000_000,) * 2)
                counters = invoke()
                self.assertEqual((root / "output").read_text(), "content-only change")
                self.assertEqual(current_sidecar(), sidecar)
                self.assertEqual(sidecar.read_bytes(), original_proof)
                self.assertEqual(sidecar.stat().st_mtime_ns, sidecar_mtime)
                self.assertGreater(counters.get("regen.vpath_proof_validations", 0), 0)
                self.assertEqual(counters.get("regen.vpath_proof_refusals", 0), 0)

                (root / "first/input").write_text("first")
                stamp = (root / "output").stat().st_mtime_ns
                os.utime(root / "first/input", ns=(stamp + 2_000_000_000,) * 2)
                configure("second first")
                invoke()
                self.assertEqual((root / "output").read_text(), "content-only change")
                configure("first second")
                invoke()
                self.assertEqual((root / "output").read_text(), "first")

                # A missing/corrupt proof cannot carry validation authority.
                for corrupt in (False, True):
                    sidecar = current_sidecar()
                    if corrupt:
                        sidecar.write_bytes(b"invalid VPATH proof")
                    else:
                        sidecar.unlink()
                    counters = invoke()
                    self.assertGreater(counters.get("regen.vpath_proof_refusals", 0), 0)
                    self.assertNotEqual(current_sidecar().read_bytes(), b"invalid VPATH proof")
                    self.assertEqual((root / "output").read_text(), "first")


if __name__ == "__main__":
    unittest.main()

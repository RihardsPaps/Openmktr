#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""VPATH snapshot reuse preserves effects, source selection and include proofs."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from graph_features import ALL_FEATURES


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve()
sys.path.insert(0, str(ROOT / "tools"))
from capsule_worker import W05Worker


MODES = {
    "direct": [],
    "direct-features": [*ALL_FEATURES],
    "build-off": ["--ninja", "--internal-graph-optimizations=off"],
    "build-default": ["--ninja", "--internal-graph-optimizations=default"],
    "build-features": ["--ninja", *ALL_FEATURES],
    "launcher-features": ["--emit-ninja=.", *ALL_FEATURES],
}


class VpathResolution(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="omktr-vpath-resolution-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def cases(self, source, setup):
        for mode, options in MODES.items():
            with self.subTest(mode=mode):
                root = self.root / mode
                root.mkdir()
                (root / "Makefile").write_text(source)
                setup(root)
                yield root, lambda *extra: self.invoke(root, mode, options, extra)

    def invoke(self, root, mode, options, extra=()):
        env = dict(os.environ)
        env.pop("MAKEFLAGS", None)
        env.pop("MFLAGS", None)
        commands = [[str(BINARY), *options, "-j4", *extra, "all"]]
        if mode.startswith("launcher"):
            commands.append(["sh", "ninja.sh", "-j4"])
        output = ""
        for command in commands:
            result = subprocess.run(command, cwd=root, env=env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=60)
            output += result.stdout
            self.assertEqual(result.returncode, 0, output)
        return output

    def test_repeated_prerequisites_preserve_paths_content_and_rebuilding(self):
        targets = ["out" + str(i) for i in range(48)]
        source = (".SUFFIXES:\nVPATH = source\n.PHONY: all\nall: " + " ".join(targets) +
                  "\n" + " ".join(targets) + ": shared.h other.h\n"
                  "\t@printf '%s|' '$^' > $@; cat $^ >> $@\n")

        def setup(root):
            (root / "source").mkdir()
            (root / "source/shared.h").write_text("first\n")
            (root / "source/other.h").write_text("other\n")

        for root, invoke in self.cases(source, setup):
            invoke("--stats-json=stats.jsonl")
            expected = "source/shared.h source/other.h|first\nother\n"
            for target in targets:
                self.assertEqual((root / target).read_text(), expected)
            if root.name in ("direct-features", "build-features", "launcher-features"):
                counters = [json.loads(line)["counters"]
                            for line in (root / "stats.jsonl").read_text().splitlines()]
                self.assertGreater(sum(row.get("vpath_input_hits", 0) for row in counters), 0)
            before = (root / targets[0]).stat().st_mtime_ns
            invoke()
            self.assertEqual((root / targets[0]).stat().st_mtime_ns, before)
            header = root / "source/shared.h"
            header.write_text("changed\n")
            os.utime(header, ns=(before + 2_000_000_000, before + 2_000_000_000))
            invoke()
            for target in targets:
                self.assertEqual((root / target).read_text(),
                                 "source/shared.h source/other.h|changed\nother\n")

    def test_secondary_expansion_creates_an_earlier_provider(self):
        source = (".SUFFIXES:\n.SECONDEXPANSION:\nVPATH = first second\n"
                  ".PHONY: all before after\nall: before after\n"
                  "before: input\n\t@printf '%s' '$<' > before-result\n"
                  "after: $$(shell printf first > first/input) input\n"
                  "\t@printf '%s' '$<' > after-result\n")

        def setup(root):
            (root / "first").mkdir()
            (root / "second").mkdir()
            (root / "second/input").write_text("second")

        for root, invoke in self.cases(source, setup):
            invoke()
            self.assertEqual((root / "before-result").read_text(), "second/input")
            self.assertEqual((root / "after-result").read_text(), "first/input")

    def test_secondary_expansion_retargets_a_source_following_link(self):
        source = (".SUFFIXES:\n.SECONDEXPANSION:\nVPATH = first second\n"
                  ".PHONY: all before after\nall: before after\n"
                  "before: input\n\t@printf '%s' '$<' > before-result\n"
                  "after: $$(shell ln -sf second/input input) input\n"
                  "\t@printf '%s' '$<' > after-result\n")

        def setup(root):
            for directory in ("first", "second"):
                (root / directory).mkdir()
                (root / directory / "input").write_text(directory)
            (root / "input").symlink_to("first/input")

        for root, invoke in self.cases(source, setup):
            invoke()
            self.assertEqual((root / "before-result").read_text(), "first/input")
            self.assertEqual((root / "after-result").read_text(), "second/input")

    def test_secondary_vpath_clear_and_append_preserve_search_order(self):
        source = (".SUFFIXES:\n.SECONDEXPANSION:\nvpath %.src first\n"
                  ".PHONY: all before after appended\nall: before after appended\n"
                  "before: item.src\n\t@printf '%s' '$<' > before-result\n"
                  "after: $$(eval vpath)$$(eval vpath %.src second) item.src\n"
                  "\t@printf '%s' '$<' > after-result\n"
                  "appended: $$(eval vpath %.src first) item.src\n"
                  "\t@printf '%s' '$<' > appended-result\n")

        def setup(root):
            for directory in ("first", "second"):
                (root / directory).mkdir()
                (root / directory / "item.src").write_text(directory)

        for root, invoke in self.cases(source, setup):
            invoke()
            self.assertEqual((root / "before-result").read_text(), "first/item.src")
            self.assertEqual((root / "after-result").read_text(), "second/item.src")
            self.assertEqual((root / "appended-result").read_text(), "second/item.src")

    def test_include_freshness_detects_a_new_earlier_provider(self):
        source = (".SUFFIXES:\nVPATH = first second\ninclude generated.mk\n"
                  "generated.mk: config.in\n\t@cp $< $@\n"
                  ".PHONY: all\nall: result\nresult: generated.mk\n"
                  "\t@printf '%s' '$(VALUE)' > $@\n")

        def setup(root):
            (root / "first").mkdir()
            (root / "second").mkdir()
            (root / "second/config.in").write_text("VALUE := second\n")

        for root, invoke in self.cases(source, setup):
            invoke()
            self.assertEqual((root / "result").read_text(), "second")
            before = (root / "generated.mk").stat().st_mtime_ns
            invoke()
            self.assertEqual((root / "generated.mk").stat().st_mtime_ns, before)
            earlier = root / "first/config.in"
            earlier.write_text("VALUE := first\n")
            os.utime(earlier, ns=(before + 2_000_000_000, before + 2_000_000_000))
            invoke()
            self.assertEqual((root / "result").read_text(), "first")

    def test_directory_rules_and_target_scopes_remain_logical(self):
        source = (".SUFFIXES:\nVPATH = source\n.PHONY: all dir\nall: a b dir\n"
                  "a: export LABEL = one\nb: export LABEL = two\n"
                  "a b: input\n\t@printf '%s:%s' \"$$LABEL\" '$<' > $@\n"
                  "dir:\n\t@printf directory > directory-result\n")

        def setup(root):
            (root / "source/dir").mkdir(parents=True)
            (root / "source/input").write_text("source")

        for root, invoke in self.cases(source, setup):
            invoke()
            self.assertEqual((root / "a").read_text(), "one:source/input")
            self.assertEqual((root / "b").read_text(), "two:source/input")
            self.assertEqual((root / "directory-result").read_text(), "directory")
            self.assertTrue((root / "source/dir").is_dir())

    def test_delta_worker_implicit_objects_follow_ordered_vpath_providers(self):
        work, reference = self.root / "worker", self.root / "reference"
        roots = (work, reference)
        changed, sibling = "libcodec/a.o", "libutil/b.o"
        options = ["--emit-ninja=.", "--no-cache", "-j1", "all"]
        ordinary = [*options, "--internal-graph-capsules=off"]
        delta = [*options, "--internal-graph-capsules=reuse", "--internal-capsule-recipe-identity=full",
                 "--internal-capsule-engine=arena", "--internal-capsule-snapshot=arena", "--internal-capsule-validation=scan",
                 "--internal-capsule-refresh=delta", "--internal-capsule-admission=forced", "--internal-recipe-preparation=off",
                 "--internal-incremental-emission=off", "--internal-resolved-subgraphs=off"]
        env = dict(os.environ)
        env.pop("MAKEFLAGS", None)
        env.pop("MFLAGS", None)

        def run(root, *command):
            result = subprocess.run(command, cwd=root, env=env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout)
            return result.stdout

        def write_makefile(order=("earlier", "later"), variant="initial"):
            other_suffixes = "h S asm inc m mm cu cl ptx metal ver v y l".split()
            directives = [f"vpath %.c {directory}" for directory in order]
            directives += [f"vpath %.{suffix} later" for suffix in other_suffixes]
            compile_object = "-DPREREQUISITES='\"$+\"' -c $< -o $@"
            makefile = "\n".join([
                ".SUFFIXES:", *directives, ".PHONY: all", f"all: {changed} {sibling}",
                # Model explicit prerequisites merged from generated .d files.
                "%.c: TAG = GEN",
                f"{changed} {sibling}: shared.h shared.h | libcodec libutil",
                "libcodec/%.o: libcodec/%.c",
                f"\tclang -Ilater -DVARIANT={variant} {compile_object}",
                "libutil/%.o: libutil/%.c",
                f"\tclang -Ilater -DVARIANT=stable {compile_object}", "",
            ])
            for root in roots:
                (root / "Makefile").write_text(makefile)

        def write_source(path, value, *, backdated=True):
            for root in roots:
                source = root / path
                source.write_text('#include "shared.h"\n'
                                  "#define STRINGIFY_INNER(value) #value\n"
                                  "#define STRINGIFY(value) STRINGIFY_INNER(value)\n"
                                  f'const char product[] = __FILE__ "|" STRINGIFY(VARIANT) "|{value}";\n'
                                  "const char prerequisites[] = PREREQUISITES;\n")
                if backdated:
                    os.utime(source, (1, 1))

        for root in roots:
            for directory in ("earlier/libcodec", "later/libcodec", "later/libutil",
                              "libcodec", "libutil"):
                (root / directory).mkdir(parents=True)
            (root / "later/shared.h").write_text("/* shared */\n")
        write_makefile()
        write_source("later/libcodec/a.c", "late")
        write_source("later/libutil/b.c", "sibling")

        for root, flags in ((work, delta), (reference, ordinary)):
            run(root, BINARY, *flags)
            run(root, "sh", "ninja.sh", "-j2", "all")
        run(work, BINARY, *delta)

        with W05Worker(BINARY, work) as worker:
            def build(label, expected, *, recipe_runs=False, provider_changes=False):
                previous = {(root, target): (root / target).stat().st_mtime_ns
                            for root in roots for target in (changed, sibling)}
                stats = work / f"{label}.jsonl"
                args = [*delta, f"--stats-json={stats}"]
                result = worker.request(args, env=env)
                self.assertEqual(result["returncode"], 0, result)
                run(work, "sh", "ninja.sh", "-j2", "all")
                run(reference, BINARY, *ordinary)
                run(reference, "sh", "ninja.sh", "-j2", "all")
                for target, marker in ((changed, expected),
                                       (sibling, "later/libutil/b.c|stable|sibling")):
                    observed = (work / target).read_bytes()
                    self.assertIn(marker.encode() + b"\0", observed, label)
                    provider = marker.split("|", 1)[0]
                    self.assertIn(f"{provider} later/shared.h later/shared.h\0".encode(),
                                  observed, label)
                    self.assertEqual(observed, (reference / target).read_bytes(), label)
                    for root in roots:
                        before = previous[root, target]
                        after = (root / target).stat().st_mtime_ns
                        if target == changed and recipe_runs:
                            self.assertGreater(after, before, (label, root, target))
                        else:
                            self.assertEqual(after, before, (label, root, target))
                refreshed = worker.refresh(args, env=env,
                                           base_generation=result["published_generation"],
                                           execution_status="succeeded")
                self.assertEqual(refreshed["returncode"], 0, refreshed)
                counters = json.loads(stats.read_text())["counters"]
                self.assertEqual(counters.get("capsule.arena.declarations", 0), 0,
                                 (label, counters))
                if label == "acquire":
                    self.assertGreater(counters.get("capsule.vpath.staged_components", 0), 0,
                                       (label, counters))
                if label != "acquire":
                    self.assertEqual(counters.get("capsule.vpath.reused_components", 0),
                                     1 if provider_changes else 2, (label, counters))
                    self.assertGreater(counters.get("capsule.vpath.reused_source_nodes", 0), 0,
                                       (label, counters))
                    self.assertGreater(counters.get("capsule.vpath.reused_edges", 0), 0,
                                       (label, counters))
                if provider_changes:
                    self.assertEqual(counters.get("capsule.vpath.changed_components", 0), 1,
                                     (label, counters))
                return counters

            def check_regeneration(expected):
                explanation = run(work, BINARY, *delta, "--why")
                self.assertIn(expected, explanation)

            cold = build("acquire", "later/libcodec/a.c|initial|late")
            warm = build("unchanged", "later/libcodec/a.c|initial|late")
            self.assertEqual(warm.get("capsule.vpath.staged_components", 0), 0)
            self.assertEqual(warm["capsule.vpath.reused_source_nodes"], 3)
            self.assertEqual(cold["dependency.rule_selection_calls"] -
                             warm["dependency.rule_selection_calls"], 3)
            check_regeneration("Regeneration: recorded inputs unchanged")

            write_source("earlier/libcodec/a.c", "early")
            self.assertLess((work / "earlier/libcodec/a.c").stat().st_mtime_ns,
                            (work / changed).stat().st_mtime_ns)
            check_regeneration("VPATH provider proof changed, regenerating...")
            build("appearance", "earlier/libcodec/a.c|initial|early", recipe_runs=True,
                  provider_changes=True)

            write_makefile(order=("later", "earlier"))
            build("priority", "later/libcodec/a.c|initial|late", recipe_runs=True,
                  provider_changes=True)

            for root in roots:
                (root / "later/libcodec/a.c").unlink()
            check_regeneration("VPATH provider proof changed, regenerating...")
            build("disappearance", "earlier/libcodec/a.c|initial|early", recipe_runs=True,
                  provider_changes=True)

            write_makefile(order=("later", "earlier"), variant="revised")
            build("recipe-edit", "earlier/libcodec/a.c|revised|early", recipe_runs=True)
            write_source("earlier/libcodec/a.c", "edited", backdated=False)
            build("source-edit", "earlier/libcodec/a.c|revised|edited", recipe_runs=True)

            # The parent's lexical lookup only probes the selected file's
            # existence. Regeneration also needs that provider's own readlink.
            for root in roots:
                path = root / "earlier/libcodec/a.c"
                path.rename(path.with_name("version-one"))
                path.symlink_to("version-one")
            build("symlink", "earlier/libcodec/a.c|revised|edited")
            check_regeneration("Regeneration: recorded inputs unchanged")
            write_source("earlier/libcodec/version-two", "retargeted", backdated=False)
            for root in roots:
                path = root / "earlier/libcodec/a.c"
                path.unlink()
                path.symlink_to("version-two")
            check_regeneration("VPATH provider proof changed, regenerating...")
            build("retarget", "earlier/libcodec/a.c|revised|retargeted", recipe_runs=True)


if __name__ == "__main__":
    unittest.main()

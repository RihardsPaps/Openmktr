#!/usr/bin/env python3
# Copyright 2026 Rihards Paps and Haralds Paps
# SPDX-License-Identifier: MPL-2.0
"""External differential incremental campaign (GNU Make is an oracle only).

Run on POSIX with Python, Clang, GNU Make, Ninja and a built Openmktr.
All source mutations and graph generation happen in retained disposable copies.
See incremental/README.md for the manifest contract and release policy.
"""

import argparse
import glob
import hashlib
import json
import math
import os
from pathlib import Path
import re
import select
import shutil
import signal
import subprocess
import sys
import time

MODES = ("make", "direct", "build", "ninja")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def contained(root, name):
    path = (root / name).resolve()
    if not path.is_relative_to(root.resolve()):
        raise ValueError(f"Path escapes disposable tree: {name}")
    return path


def inventory(root):
    return {p.relative_to(root).as_posix(): digest(p)
            for p in sorted(root.rglob("*")) if p.is_file()}


def relative(name):
    if not isinstance(name, str) or not name or Path(name).is_absolute() or ".." in Path(name).parts:
        raise ValueError(f"Expected a relative path within the build tree: {name!r}")
    return name


def snapshot(root, patterns, optional=(), *, require=None):
    """Keep every spelling. An optional glob cannot satisfy a missing required one."""
    result = {}
    missing = []
    for pattern in [*patterns, *optional]:
        matched = False
        for name in glob.iglob(relative(pattern), root_dir=root, recursive=True):
            path = contained(root, name)
            if path.is_file():
                matched = True
                stat = path.stat()
                result[Path(name).as_posix()] = {
                    "sha256": digest(path), "mtime_ns": stat.st_mtime_ns,
                    "size": stat.st_size, "inode": stat.st_ino,
                }
        if not matched and pattern in patterns:
            missing.append(pattern)
    if require and (missing or not result):
        raise ValueError(f"{require}: required artifact patterns matched no files: "
                         f"{', '.join(missing) or '(empty selection)'}")
    return result


def mismatches(expected, actual, deterministic):
    # Even nondeterministic artifacts must be present in exactly the same set.
    return sorted((expected.keys() ^ actual.keys()) |
                  {name for name, output in deterministic.items()
                   if actual.get(name, {}).get("sha256") != output["sha256"]})


def rebuilt(before, after):
    return {name for name in before.keys() | after.keys()
            if before.get(name) != after.get(name)}


def classify(reference, candidate, expected=None):
    """Keep correctness failures separate from performance defects."""
    required = set(reference) | set(expected or ())
    allowed = set(reference) if expected is None else set(expected)
    return {"missed_rebuilds": sorted(required - set(candidate)),
            "unnecessary_rebuilds": sorted(set(candidate) - allowed)}


def mutate(root, changes, *, wait=True):
    # Advance only edited inputs beyond every existing timestamp, then wait
    # until wall time catches up. No future-dated input or coarse-FS race.
    if not changes:
        return 0
    latest = max((p.stat().st_mtime_ns for p in root.rglob("*")
                  if p.is_file()), default=time.time_ns())
    stamp = max(time.time_ns(), latest) + 1_100_000_000
    for change in changes:
        path = contained(root, change["path"])
        action = change["action"]
        if action == "delete":
            path.unlink()
            continue
        if action == "touch":
            if not path.is_file():
                raise ValueError(f"Expected an existing input: {path}")
        elif action == "write":
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(change["text"], encoding="utf-8")
        elif action == "replace":
            text = path.read_text(encoding="utf-8")
            if not change["old"] or text.count(change["old"]) != 1:
                raise ValueError(f"Replacement must match exactly once: {path}")
            path.write_text(text.replace(change["old"], change["new"]),
                            encoding="utf-8")
        else:
            raise ValueError(f"Unknown mutation: {action}")
        os.utime(path, ns=(stamp, stamp))
    if wait:
        wait_until(stamp)
    return stamp


def wait_until(stamp):
    while time.time_ns() <= stamp:
        time.sleep(0.02)


class Campaign:
    def __init__(self, args):
        self.args = args
        self.root = args.output.resolve()
        self.root.mkdir(parents=True, exist_ok=False)
        self.commands = []
        # Do not inherit MAKEFLAGS, compiler caches, or a parent jobserver.
        self.env = {key: os.environ[key] for key in ("PATH", "HOME", "TMPDIR")
                    if key in os.environ}
        self.env.update(LC_ALL="C", TZ="UTC", CCACHE_DISABLE="1",
                        SOURCE_DATE_EPOCH="1700000000")
        for assignment in args.env:
            key, value = assignment.split("=", 1)
            self.env[key] = value
        # Look up the reference using the same PATH passed to recipes. Resolve
        # relative executables before switching into a disposable build tree.
        def executable(name):
            return os.path.abspath(shutil.which(name, path=self.env.get("PATH")) or name)

        self.tools = dict(make=executable(args.make), omktr=str(args.omktr.resolve()),
                          cc=executable(args.cc), python=sys.executable, ninja=executable("ninja"))
        self.measuring = False

    def expand(self, args):
        return [arg.format(**self.tools) for arg in args]

    def run(self, tree, command, label, interrupt=None):
        log = tree.parent / f"{tree.name}-{label}.log"
        command = self.expand(command)
        entry = dict(cwd=str(tree), command=command, log=str(log), phase=label)
        self.commands.append(entry)
        start = time.monotonic()
        with log.open("wb") as stream:
            child = subprocess.Popen(command, cwd=tree, env=self.env,
                                     stdout=stream, stderr=subprocess.STDOUT,
                                     start_new_session=True)
            try:
                if interrupt:
                    marker = contained(tree, interrupt)
                    while not marker.exists():
                        if child.poll() is not None:
                            raise RuntimeError("Build finished before interrupt marker")
                        if time.monotonic() - start > self.args.timeout:
                            raise RuntimeError("Interrupt marker timed out")
                        time.sleep(0.02)
                    entry["interrupted_at"] = interrupt
                    os.killpg(child.pid, signal.SIGINT)
                # Avoid the exponential polling delay in wait(timeout) on
                # short builds when the kernel supports waitable process FDs.
                fd = None
                if self.measuring and hasattr(os, "pidfd_open"):
                    try:
                        fd = os.pidfd_open(child.pid)
                    except OSError:
                        # Older Linux kernels may have Python's wrapper but
                        # lack pidfds. Preserve the portable wait path.
                        pass
                if fd is not None:
                    try:
                        if not select.select([fd], [], [], self.args.timeout)[0]:
                            raise subprocess.TimeoutExpired(command, self.args.timeout)
                    finally:
                        os.close(fd)
                    status = child.wait()
                else:
                    status = child.wait(timeout=self.args.timeout)
            except subprocess.TimeoutExpired as error:
                raise RuntimeError(f"{tree.name} {label}: timed out after "
                                   f"{self.args.timeout:g} s. Log: {log}") from error
            finally:
                # Reap the entire process group, including orphaned recipes.
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                child.wait()
                entry.update(status=child.returncode,
                             seconds=time.monotonic() - start)
                if not self.measuring:
                    self.save_commands()
        if interrupt and status == 0:
            raise RuntimeError("Interrupted build unexpectedly succeeded")
        if not interrupt and status:
            raise RuntimeError(f"{tree.name} {label}: expected exit 0, got {status}. Log: {log}")

    def save_commands(self):
        (self.root / "commands.json").write_text(json.dumps(self.commands, indent=2) + "\n")

    def build(self, tree, project, mode, label, interrupt=None):
        args = project.get("args", ["all"])
        options = ["-j" + str(self.args.jobs)] + args
        if mode != "make":
            options += getattr(self.args, "omktr_option", [])
        if mode == "build":
            self.run(tree, ["{omktr}", "--ninja"] + options, label, interrupt)
        elif mode == "ninja":
            self.run(tree, ["{omktr}", "--emit-ninja=."] + options,
                     label + "-generate")
            self.run(tree, ["sh", "./ninja.sh", "-j" + str(self.args.jobs)],
                     label, interrupt)
        else:
            self.run(tree, ["{make}" if mode == "make" else "{omktr}"] + options,
                     label, interrupt)

    def dependencies(self, tree, project):
        # Clang -MMD depfiles: fixture paths deliberately contain no whitespace.
        # External manifests use this same restricted depfile contract.
        coverage = {}
        for name, required in project.get("dependencies", {}).items():
            path = contained(tree, name)
            words = (path.read_text().replace("\\\n", " ").split()
                     if path.exists() else [])
            coverage[name] = {"required": required,
                              "missing": sorted(set(required) - set(words)),
                              "observed": sorted(words)}
        return coverage

    def case(self, project, case, directory):
        directory.mkdir(parents=True)
        source = project["source"]
        trees = {}
        before = {}
        baseline_noop = {}
        results = {}
        artifacts = project["artifacts"]
        optional = project.get("optional_artifacts", [])
        def outputs(tree, phase=None):
            try:
                return snapshot(tree, artifacts, optional,
                                require=f"{tree.name} {phase}" if phase else None)
            except ValueError as error:
                if phase is None:
                    raise
                raise ValueError(f"{error}. Log: {tree.parent / (tree.name+'-'+phase+'.log')}") from error

        def deterministic(tree, observed, phase):
            if "deterministic" not in project:
                return observed
            chosen = snapshot(tree, project["deterministic"], require=f"{tree.name} {phase}")
            if not chosen.keys() <= observed.keys():
                raise ValueError("Deterministic paths must also be selected as artifacts")
            return chosen

        for mode in MODES:
            tree = directory / mode
            shutil.copytree(source, tree)
            trees[mode] = tree
            for index, command in enumerate(project.get("prepare", [])):
                self.run(tree, command, f"prepare-{index}")
            self.build(tree, project, mode, "baseline")
            if case.get("prime"):
                mutate(tree, case["prime"])
                self.build(tree, project, mode, "prime-dependencies")
            baseline = outputs(tree, "baseline")
            if mode == "make":
                base = baseline
                base_hashes = deterministic(tree, base, "baseline")
            self.build(tree, project, mode, "baseline-noop")
            # Start the incremental measurement after the baseline check.
            # Report unexpected baseline work once, even on a quiet mutation.
            before[mode] = outputs(tree, "baseline-noop")
            baseline_noop[mode] = sorted(rebuilt(baseline, before[mode]))
            results[mode] = dict(baseline_mismatch=sorted(
                set(mismatches(base, baseline, base_hashes)) |
                set(mismatches(base, before[mode], base_hashes))))

        # Apply all copy-local changes before waiting once for their newest
        # timestamp. A missing output naturally starts absent in a clean tree.
        oracle = directory / "clean-oracle"
        shutil.copytree(source, oracle)
        for index, command in enumerate(project.get("prepare", [])):
            self.run(oracle, command, f"prepare-{index}")
        mutate(oracle, case.get("prime", []))
        stamps = [mutate(tree, case.get("changes", []), wait=False)
                  for tree in trees.values()]
        stamps.append(mutate(oracle, [change for change in case.get("changes", [])
                                      if change["action"] != "delete"
                                      or contained(oracle, change["path"]).exists()], wait=False))
        wait_until(max(stamps))
        for mode, tree in trees.items():
            recovery_before = before[mode]
            failure = None
            try:
                if "interrupt" in case:
                    control = case["interrupt"]
                    marker = contained(tree, control["marker"])
                    if marker.exists():
                        raise RuntimeError("Interrupt marker already exists")
                    contained(tree, control["arm"]).write_text("armed\n")
                    self.build(tree, project, mode, "interrupted", control["marker"])
                    contained(tree, control["arm"]).unlink()
                    # Count recovery work separately from the interrupted run.
                    recovery_before = outputs(tree)
                self.build(tree, project, mode, "incremental")
            except Exception as error:
                failure = str(error)
            after = outputs(tree)
            changed = rebuilt(recovery_before if "interrupt" in case else before[mode],
                              after)
            coverage = self.dependencies(tree, dict(project, dependencies=case.get(
                "dependencies", project.get("dependencies", {}))))
            results[mode].update({"rebuilt": sorted(changed), "before": before[mode],
                             "after": after, "dependencies": coverage,
                             "command_failure": failure,
                             "baseline_noop_rebuilt": baseline_noop[mode]})
            if not failure:
                self.build(tree, project, mode, "settled-noop")
            settled = outputs(tree)
            results[mode]["settled"] = settled
            results[mode]["noop_rebuilt"] = sorted(rebuilt(after, settled))

        # A fresh GNU Make build from mutated pristine sources is independent
        # of all warm caches and detects stale artifacts shared by both engines.
        self.build(oracle, project, "make", "clean")
        complete = outputs(oracle, "clean")
        clean = deterministic(oracle, complete, "clean")
        reference = results["make"]["rebuilt"]
        for mode, result in results.items():
            result.update(classify(reference, result["rebuilt"], case.get("expected")))
            result["stale_or_missing_outputs"] = mismatches(complete, result["after"], clean)
            result["settled_mismatch"] = mismatches(complete, result["settled"], clean)
            result["missing_dependencies"] = {
                name: item["missing"] for name, item in result["dependencies"].items()
                if item["missing"]}
            result["correctness_failure"] = bool(
                result["baseline_mismatch"] or result["settled_mismatch"]
                or result["missed_rebuilds"] or result["stale_or_missing_outputs"]
                or result["missing_dependencies"] or result["command_failure"])
            result["performance_defect"] = bool(
                result["unnecessary_rebuilds"] or result["noop_rebuilt"])
            result["performance_defect"] |= bool(result["baseline_noop_rebuilt"])
        report = dict(project=project["name"], scenario=case["name"],
                      results=results, clean_oracle=clean, clean_artifacts=sorted(complete))
        if getattr(self.args, "measure", None):
            if any(item["correctness_failure"] for item in results.values()):
                report["timing_skipped"] = "Output differences must be resolved first"
            else:
                report["timing"] = self.measure(directory, project, case, (base, base_hashes),
                                                (complete, clean))
        (directory / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        return report



    def measure(self, directory, project, case, initial, edited):
        """Fresh graph, repeated invocations. Only build commands count."""
        paths = {}
        samples = {mode: [] for mode in MODES}
        cumulative = {mode: [] for mode in MODES}
        for mode in MODES:
            tree = directory / "timing" / mode
            shutil.copytree(project["source"], tree)
            for i, command in enumerate(project.get("prepare", [])):
                self.run(tree, command, f"prepare-{i}")
            paths[mode] = tree
        change_at = (self.args.edit_at or 2) if case.get("changes") else None
        self.measuring = True
        try:
            for n in range(1, self.args.measure + 1):
                offset = (n - 1) % len(MODES)
                if change_at == n:
                    wait_until(max(mutate(tree, case["changes"], wait=False)
                                   for tree in paths.values()))
                for mode in MODES[offset:] + MODES[:offset]:
                    tree = paths[mode]
                    start = len(self.commands)
                    self.build(tree, project, mode, f"timing-{n}")
                    elapsed = sum(step["seconds"] for step in self.commands[start:])
                    samples[mode].append(elapsed)
                    cumulative[mode].append(sum(samples[mode]))
                    current = snapshot(tree, project["artifacts"], project.get("optional_artifacts", []))
                    expected, hashes = edited if change_at and n >= change_at else initial
                    bad = mismatches(expected, current, hashes)
                    if bad:
                        raise ValueError(f"{mode} timing call {n}: artifact mismatch {bad[0]}")
        finally:
            self.measuring = False
            self.save_commands()

        summary = {}
        for mode in MODES:
            totals = cumulative[mode]
            checkpoints = {str(n): round(totals[n - 1] * 1000, 3)
                           for n in sorted({1, 5, 20, 100, len(totals)}) if n <= len(totals)}
            row = dict(seconds=samples[mode], cumulative_ms=checkpoints)
            if mode != "make":
                row["sustained_lead"] = sustained_lead(cumulative["make"], totals)
            summary[mode] = row
        return dict(calls=self.args.measure, edit_at=change_at,
                    changed_paths=[c["path"] for c in case.get("changes", [])], modes=summary)


def sustained_lead(reference, totals):
    """First call after which the candidate remains strictly ahead to the end."""
    last = max((i for i, (a, b) in enumerate(zip(reference, totals), 1) if b >= a), default=0)
    return last + 1 if last < len(totals) else None


DIFFERENCES = {
    "baseline_mismatch": ("baseline", "baseline artifact mismatch"),
    "baseline_noop_rebuilt": ("baseline-noop", "expected no work, rebuilt"),
    "stale_or_missing_outputs": ("incremental", "clean output mismatch"),
    "missed_rebuilds": ("incremental", "expected a rebuild, observed none"),
    "unnecessary_rebuilds": ("incremental", "unexpected rebuild"),
    "missing_dependencies": ("incremental", "missing prerequisite in depfile"),
    "settled_mismatch": ("settled-noop", "clean output mismatch"),
    "noop_rebuilt": ("settled-noop", "expected no work, rebuilt"),
}


def summarize(report, root):
    for run in report["runs"]:
        base = root / run["project"] / run["scenario"]
        print(f'{run["project"]} / {run["scenario"]}')
        if run["results"]["make"]["correctness_failure"]:
            print("  The GNU Make incremental build also failed validation against the clean reference or the required work.")
        for mode, result in run["results"].items():
            print(f"  {mode}: {len(result['rebuilt'])} rebuilt, "
                  f"{len(result['stale_or_missing_outputs'])} stale/missing, "
                  f"{len(result['unnecessary_rebuilds'])} extra, "
                  f"{len(result['noop_rebuilt'])} on settled no-op")
            if result["command_failure"]:
                print(f"    {mode} command failure: {result['command_failure']}")
            for field, (phase, message) in DIFFERENCES.items():
                if result.get(field):
                    name = next(iter(result[field]))
                    detail = ""
                    if field == "missing_dependencies":
                        detail = f" (missing {', '.join(result[field][name])})"
                    elif field in ("stale_or_missing_outputs", "settled_mismatch"):
                        step = "after" if field == "stale_or_missing_outputs" else "settled"
                        want = run["clean_oracle"].get(name, {}).get("sha256", "absent")
                        got = result[step].get(name, {}).get("sha256", "absent")
                        detail = f" (expected {want}, observed {got})"
                    print(f"    {phase}: {message}: {name}{detail}. Log: {base / (mode+'-'+phase+'.log')}")
        if run["project"] == "migration":
            for name, item in run["clean_oracle"].items():
                print(f"  clean SHA-256 {item['sha256']}  {name}")
        if "timing_skipped" in run:
            print(f"  Timing skipped: {run['timing_skipped']}")
        if "timing" in run:
            timing = run["timing"]
            print(f"  Measured {timing['calls']} calls. Edit at {timing['edit_at']}: "
                  f"{', '.join(timing['changed_paths']) or 'none'}")
            for mode, summary in timing["modes"].items():
                checkpoint = ", ".join(f"#{k} {v} ms" for k, v in summary["cumulative_ms"].items())
                lead = summary.get("sustained_lead")
                detail = "" if mode == "make" else f". Sustained lead: {lead or 'none observed'}"
                print(f"  {mode} cumulative: {checkpoint}{detail}")
            print("  One local sequence. A crossover does not predict future workloads.")
    print(f"Detailed evidence: {root / 'report.json'}")


def shareable(report):
    """Build a separate allowlist. No free-form commands, error text or logs."""
    tools = {}
    for name in ("make", "omktr", "cc", "python", "ninja"):
        tool = report["tools"].get(name)
        if tool:
            # Compiler version banners may contain arbitrary text or host paths.
            version = re.search(r"\b\d+\.\d+(?:\.\d+)?\b", tool["version"])
            if name == "omktr":
                version = re.search(r"(?m)(?<=^omktr )(?:v\d+\.\d+\.\d+\+)?[a-f0-9]{7,40}\b",
                                    tool["version"])
            tools[name] = dict(sha256=tool["sha256"], version=version.group() if version else None)
    runs = []
    for run in report["runs"]:
        modes = {}
        for mode, result in run["results"].items():
            fields = {key: [relative(path) for path in result[key]]
                      for key in DIFFERENCES if result.get(key)}
            fields["command_failed"] = bool(result["command_failure"])
            modes[mode] = fields
        hashes = {relative(path): item["sha256"] for path, item in run["clean_oracle"].items()}
        runs.append(dict(project=run["project"], scenario=run["scenario"], modes=modes,
                         clean_sha256=hashes))
    return dict(schema=1, tools=tools, runs=runs, error_count=len(report["errors"]),
                jobs=report["selection"]["jobs"])


def validate_projects(args, manifest, source_base):
    projects = [dict(manifest.get("defaults", {}), **p) for p in manifest["projects"]]
    if not projects or (args.project and not set(args.project) <= {p["name"] for p in projects}):
        raise ValueError("Unknown project or empty selection")
    if args.project:
        projects = [p for p in projects if p["name"] in args.project]
    known = set()
    selected = []
    for project in projects:
        source = (source_base / project["source"]).resolve()
        if not source.is_dir() or not any(source.iterdir()):
            raise ValueError(f"Missing or empty source tree: {source}")
        for destination in (args.output, args.share_report):
            if destination and destination.resolve().is_relative_to(source):
                raise ValueError("Evidence must be outside pristine source trees")
        if not project.get("artifacts"):
            raise ValueError("Select at least one required artifact")
        for key in ("artifacts", "optional_artifacts", "deterministic"):
            patterns = project.get(key, [])
            if not isinstance(patterns, list):
                raise ValueError(f"{key} must be a list")
            for pattern in patterns:
                relative(pattern)
        if set(project["artifacts"]) & set(project.get("optional_artifacts", [])):
            raise ValueError("An artifact pattern cannot be both required and optional")
        for case in project["cases"]:
            labels = (project["name"], case["name"])
            if any(not re.fullmatch(r"[a-zA-Z0-9_-][a-zA-Z0-9._-]*", label) for label in labels):
                raise ValueError("Project and case names must be simple identifiers")
            if labels in known:
                raise ValueError(f"Duplicate case: {labels}")
            known.add(labels)
            if args.case and case["name"] not in args.case:
                continue
            selected.append(case)
            if args.measure and ("interrupt" in case or case.get("prime")):
                raise ValueError("Select a case without interruption or priming for --measure")
            if args.edit_at and not case.get("changes"):
                raise ValueError("--edit-at requires a change to measure")
            for name in [*project.get("dependencies", {}), *case.get("dependencies", {}),
                         *case.get("expected", [])]:
                relative(name)
            for op in case.get("changes", []) + case.get("prime", []):
                relative(op["path"])
    if not selected or (args.case and not set(args.case) <= {c["name"] for c in selected}):
        raise ValueError("Unknown scenario or empty selection")
    return projects


def main():
    integrated = sys.argv[1:2] == ["--omktr"]
    parser = argparse.ArgumentParser(
        prog="omktr --compare" if integrated else None,
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Examples:\n"
               "  omktr --compare --source ./project --artifact app --output ./proof\n"
               "  omktr --compare --manifest ./projects.json --output ./proof")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--manifest", type=Path, help="Run a differential campaign manifest")
    group.add_argument("--source", type=Path, help="Pristine project tree for a migration check")
    parser.add_argument("--artifact", action="append", help="Required deterministic output or glob (repeatable)")
    parser.add_argument("--optional-artifact", action="append", help="Optional output or glob (repeatable)")
    parser.add_argument("--target", action="append", help="Build goal (default: all)")
    parser.add_argument("--touch", action="append", help="Touch an input in disposable copies")
    parser.add_argument("--write", action="append", nargs=2, metavar=("PATH", "TEXT"),
                        help="Write UTF-8 text in copies (repeatable)")
    parser.add_argument("--replace", action="append", nargs=3, metavar=("PATH", "OLD", "NEW"),
                        help="Replace one unique occurrence in copies (repeatable)")
    parser.add_argument("--delete", action="append", help="Remove a file in warm copies (repeatable)")
    parser.add_argument("--expect-rebuild", action="append", metavar="PATH",
                        help="Exact expected output set after mutation (repeatable)")
    parser.add_argument("--measure", type=int, metavar="CALLS",
                        help="After correctness passes, measure a fresh sequence of at least two builds")
    parser.add_argument("--edit-at", type=int, metavar="CALL",
                        help="Apply changes before this measured invocation (default 2)")
    parser.add_argument("--share-report", type=Path, metavar="PATH",
                        help="Write a new, minimal JSON summary for review, excluding logs and environment")
    parser.add_argument("--preview-share", action="store_true",
                        help="Print the exact shareable summary without uploading it")
    parser.add_argument("--output", type=Path, required=True,
                        help="New directory for trees, logs and report")
    parser.add_argument("--omktr", type=Path, required=True,
                        help=argparse.SUPPRESS if integrated else "Candidate executable")
    parser.add_argument("--omktr-option", action="append", default=[],
                        help="extra Openmktr option only, repeat with =--OPTION")
    parser.add_argument("--make", default="make")
    parser.add_argument("--cc", default="clang")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=120)
    parser.add_argument("--env", action="append", default=[], metavar="NAME=VALUE",
                        help="Explicit environment override, recorded in report")
    parser.add_argument("--project", action="append")
    parser.add_argument("--case", action="append")
    args = parser.parse_args()
    if os.name != "posix" or args.jobs < 1 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("Requires POSIX, positive --jobs and --timeout")
    if any("=" not in value or not value.split("=", 1)[0] for value in args.env):
        parser.error("--env requires NAME=VALUE")
    if args.measure is not None and args.measure < 2:
        parser.error("--measure requires at least two calls")
    if args.edit_at is not None and not (args.measure and 2 <= args.edit_at <= args.measure):
        parser.error("--edit-at must be between 2 and --measure CALLS")
    if args.share_report and (args.share_report.exists() or args.share_report.is_symlink()
                              or not args.share_report.parent.is_dir()
                              or args.share_report.resolve().is_relative_to(args.output.resolve())):
        parser.error("--share-report requires a new file in an existing directory outside --output")
    try:
        if args.source:
            if not args.artifact:
                parser.error("--source requires at least one --artifact")
            source = args.source.resolve()
            for path in source.rglob("*"):
                if path.is_symlink() and (path.is_dir() or not path.resolve().is_relative_to(source)):
                    parser.error(f"Directory or external symlink in source: {path}")
            changes = [dict(action="touch", path=name) for name in args.touch or []]
            changes += [dict(action="delete", path=name) for name in args.delete or []]
            changes += [dict(action="write", path=path, text=text) for path, text in args.write or []]
            changes += [dict(action="replace", path=path, old=old, new=new)
                        for path, old, new in args.replace or []]
            paths = set()
            for change in changes:
                path = contained(source, relative(change["path"]))
                if path in paths:
                    parser.error(f"Multiple mutations of the same file: {change['path']}")
                paths.add(path)
                if change["action"] == "replace":
                    old = change["old"]
                    if not old or path.read_text(encoding="utf-8").count(old) != 1:
                        parser.error(f"Replacement must match exactly once: {change['path']}")
            name = "noop" if not changes else "touch" if len(changes) == len(args.touch or []) else "edit"
            case = dict(name=name, changes=changes)
            if args.expect_rebuild:
                case["expected"] = args.expect_rebuild
            manifest = dict(projects=[dict(name="migration", source=str(source),
                args=args.target or ["all"], artifacts=args.artifact,
                optional_artifacts=args.optional_artifact or [], cases=[case])])
            manifest_info = dict(content=manifest)
            source_base = source
        else:
            if any((args.artifact, args.optional_artifact, args.target, args.touch, args.write,
                    args.replace, args.delete, args.expect_rebuild)):
                parser.error("Artifact, goal and mutation options require --source")
            if not args.manifest:
                args.manifest = Path(__file__).with_name("incremental") / "projects.json"
                if not args.manifest.is_file():
                    parser.error("Supply --source or --manifest.\n" + parser.epilog)
            source_base = args.manifest.resolve().parent
            manifest = json.loads(args.manifest.read_text())
            manifest_info = dict(path=str(args.manifest.resolve()), sha256=digest(args.manifest), content=manifest)
        projects = validate_projects(args, manifest, source_base)
        campaign = Campaign(args)
    except (OSError, KeyError, ValueError, TypeError, AttributeError) as error:
        parser.error(str(error))
    report = {"schema": 1, "projects": [], "runs": [], "errors": [],
              "environment": campaign.env,
              "manifest": manifest_info,
              "selection": {"projects": args.project, "cases": args.case,
                            "jobs": args.jobs, "omktr_options": args.omktr_option,
                            "measure": args.measure, "edit_at": args.edit_at}, "tools": {}}
    try:
        for name, tool in campaign.tools.items():
            path = Path(tool).resolve()
            version = subprocess.check_output([tool, "--version"], timeout=args.timeout,
                                              env=campaign.env, text=True)
            report["tools"][name] = dict(path=str(path), sha256=digest(path),
                                           version=version)
        oracle = report["tools"]["make"]
        if (not oracle["version"].startswith("GNU Make ") or
                "\nomktr " in oracle["version"] or
                oracle["sha256"] == report["tools"]["omktr"]["sha256"]):
            raise RuntimeError("--make must be an external GNU Make oracle")
        for project in projects:
            source = (source_base / project["source"]).resolve()
            project["source"] = source
            pristine = inventory(source)
            report["projects"].append(dict(name=project["name"], source=str(source),
                                            source_hashes=pristine))
            for case in project["cases"]:
                if args.case and case["name"] not in args.case:
                    continue
                print(f"{project['name']}: {case['name']}", flush=True)
                directory = contained(campaign.root,
                                      project["name"] + "/" + case["name"])
                try:
                    report["runs"].append(campaign.case(project, case, directory))
                except Exception as error:
                    report["errors"].append(dict(project=project["name"],
                                                 scenario=case["name"], error=str(error)))
                finally:
                    if inventory(source) != pristine:
                        raise RuntimeError(f"Original source changed: {source}")
    except Exception as error:
        report["errors"].append(dict(error=str(error)))
    correctness = any(r["correctness_failure"] for run in report["runs"]
                      for r in run["results"].values())
    performance = any(r["performance_defect"] for run in report["runs"]
                      for r in run["results"].values())
    report.update(release_blocked=bool(correctness or report["errors"]),
                  performance_defects=performance)
    (campaign.root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({key: report[key] for key in (
        "release_blocked", "performance_defects", "errors")}, indent=2))
    summarize(report, campaign.root)
    if args.preview_share or args.share_report:
        shared = json.dumps(shareable(report), indent=2) + "\n"
        if args.preview_share:
            print(shared, end="")
        if args.share_report:
            try:
                with args.share_report.open("x", encoding="utf-8") as stream:
                    stream.write(shared)
            except OSError as exc:
                parser.error(f"Cannot write shareable report: {exc}")
    return 2 if report["errors"] else 1 if correctness else 3 if performance else 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Explicit experiments on trusted prepared trees. No automatic watch service."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import omktr_workspace as workspace


def resolve_file(root, name):
    path = root / name
    if not name or Path(name).is_absolute() or ".." in Path(name).parts or not path.resolve().is_relative_to(root):
        raise ValueError("expected a relative file inside the prepared tree")
    return path


def declared(root, goals):
    targets, _ = workspace.explain(root, goals)
    return {n for row in targets for n in row["prerequisites"] + row["order_only"]}


def verify(root, goals, state, record):
    """Compare explicitly declared file bytes without affecting execution."""
    if state.resolve().is_relative_to(root):
        raise ValueError("keep the snapshot outside the source tree")
    files, skipped, count = {}, [], 0
    start, cpu = time.monotonic_ns(), time.process_time_ns()
    for name in sorted(declared(root, goals)):
        path = root / name
        if not path.resolve().is_relative_to(root) or not path.is_file() or path.is_symlink():
            skipped.append(name)
            continue
        before = workspace.identity(path.stat())
        digest = workspace.digest(path)
        if before != workspace.identity(path.stat()):
            raise RuntimeError(f"file changed while hashing {name}")
        count += before[3]
        files[name] = dict(mtime_ns=before[4], size=before[3], sha256=digest)
    current = dict(schema=1, goals=goals, inputs=files)
    result = dict(recorded=record, elapsed_ns=time.monotonic_ns()-start,
                  cpu_ns=time.process_time_ns()-cpu, hashed_bytes=count, skipped=skipped,
                  files=len(files))
    if record:
        with open(state, "x", opener=lambda path, flags: os.open(path, flags, 0o600)) as stream:
            json.dump(current, stream)
        return result
    previous = workspace.read_json(state)
    if previous.get("schema") != 1 or previous["goals"] != goals:
        raise ValueError("snapshot goals or schema do not match")
    old = previous["inputs"]
    changed, preserved, metadata = [], [], []
    for name in sorted(old.keys() & files.keys()):
        if old[name]["sha256"] != files[name]["sha256"]:
            changed.append(name)
            if old[name]["mtime_ns"] == files[name]["mtime_ns"]:
                preserved.append(name)
        elif old[name]["mtime_ns"] != files[name]["mtime_ns"]:
            metadata.append(name)
    return result | dict(changed=changed, changed_at_same_mtime=preserved,
                         unchanged_with_new_mtime=metadata, added=sorted(files.keys()-old.keys()),
                         removed=sorted(old.keys()-files.keys()))


def run(command, directory, env=None):
    start = time.monotonic_ns()
    result = subprocess.run(command, cwd=directory, env=env, stdout=subprocess.PIPE, timeout=120)
    elapsed = time.monotonic_ns() - start
    if result.returncode:
        sys.stderr.buffer.write(result.stdout)
        result.check_returncode()
    return elapsed


def outputs(root, artifacts):
    result = {}
    for name in artifacts:
        path = resolve_file(root, name)
        if not path.is_file() or path.is_symlink():
            raise RuntimeError(f"missing or unsupported artifact {name}")
        result[name] = workspace.digest(path)
    return result


def observed(trace, root):
    """Map successful reads in child processes back to project-local paths."""
    names = set()
    unknown = 0
    for record in trace.parent.glob(trace.name + ".*"):
        with record.open(errors="replace") as stream:
            for line in stream:
                if not re.search(r" = (?:[1-9]\d*|0x[\da-f]+)$", line):
                    continue
                paths = re.findall(r"\d+<([^>]+)>", line)
                if not paths:
                    continue
                # In sendfile the first fd is the destination. In
                # copy_file_range the source comes first.
                path = Path(paths[-1] if line.startswith("sendfile(") else paths[0])
                if path.is_relative_to(root):
                    name = path.relative_to(root)
                    if name.parts[0] == ".openmktr" or name.name == ".openmktr/build.lock":
                        continue
                    if "\\" in str(name) or name.name.endswith(" (deleted)"):
                        unknown += 1
                    else:
                        names.add(str(name))
    return names, unknown


def audit(temp, source, goals, artifacts, managed):
    tracer = shutil.which("strace")
    if not tracer or sys.platform != "linux":
        raise RuntimeError("read observation requires Linux with strace and tracing permission")
    trace = temp / "files"
    # String contents are suppressed. Capture file descriptors and local
    # pathnames only, discarding raw traces with the disposable directory.
    prefix = [tracer, "-ff", "-yy", "-s", "0", "-e",
              "trace=read,readv,pread64,mmap,sendfile,copy_file_range", "-o", str(trace)]
    baseline = shutil.copytree(source, temp / "baseline")
    root = shutil.copytree(source, temp / "observed")
    engine = [workspace.executable(), *(["--ninja"] if managed else []), *goals]
    normal_ns = run(engine, baseline)
    traced_ns = run(prefix + engine, root)
    reads, unknown = observed(trace, root)
    # Exclude Make evaluation reads with a fresh, separately traced
    # inspection. This is a graph-wide lower bound, not a per-edge proof.
    probe = shutil.copytree(source, temp / "inspection")
    trace = temp / "evaluation"
    dump = subprocess.check_output([*prefix[:-1], str(trace), workspace.executable(),
                                    "--why", "--json", *goals], cwd=probe, timeout=120)
    engine_reads, unresolved = observed(trace, probe)
    rows = json.loads(dump)["targets"]
    inputs = {os.path.normpath(n) for row in rows for n in row["prerequisites"] + row["order_only"]}
    local = {n for n in reads if (source / n).is_file()}
    if outputs(baseline, artifacts) != outputs(root, artifacts):
        raise RuntimeError("tracing changed the selected artifacts")
    return dict(observed=sorted(local), evaluation_reads=sorted(local & engine_reads),
                candidates=sorted(local - engine_reads - inputs), unparsed=unknown+unresolved,
                scope="graph-wide project reads, possible undeclared inputs only",
                baseline_ns=normal_ns, observed_ns=traced_ns, identical_artifacts=True)


def session(temp, source, goals, artifacts, steps):
    """Compare ordinary managed invocations, a live monitor and fresh controls."""
    if not isinstance(steps, list) or not 1 <= len(steps) <= 256:
        raise ValueError("supply one to 256 edit steps")
    copies = {kind: shutil.copytree(source, temp / kind) for kind in ("normal", "monitored", "inputs")}
    tool = workspace.executable()
    results = []
    session_ns = 0
    active = False

    def monitor(action, **settings):
        nonlocal session_ns, active
        session_ns += run([tool, "--monitor", action], copies["monitored"], os.environ | settings)
        active = action == "start"

    env = os.environ.copy()
    try:
        monitor("start")
        for i, step in enumerate(steps):
            if set(step) - {"write", "delete", "environment", "event"}:
                raise ValueError("unknown edit field")
            event = step.get("event")
            if event in ("overflow", "loss", "restart"):
                if active:
                    monitor("stop")
                if event == "overflow":
                    monitor("start", OMKTR_MONITOR_TEST_JOURNAL_LIMIT="1")
                elif event == "restart":
                    monitor("start")
            elif event not in (None, "interrupt"):
                raise ValueError("unknown session event")
            env.update(step.get("environment", {}))
            for root in copies.values():
                for name in step.get("delete", []):
                    resolve_file(root, name).unlink()
                for name, text in step.get("write", {}).items():
                    path = resolve_file(root, name)
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_text(text)
            clean = shutil.copytree(copies["inputs"], temp / "clean")
            run([tool, "-B", *goals], clean, env)
            expected = outputs(clean, artifacts)
            shutil.rmtree(clean)
            observed = dict(step=i, event=event, clean=expected)
            for mode in (("normal", "monitored") if i % 2 == 0 else ("monitored", "normal")):
                options = ["--internal-enable-graph-optimization=monitor"] if mode == "monitored" else []
                command = [tool, "--ninja", *options, *goals]
                if event == "interrupt":
                    with subprocess.Popen(command, cwd=copies[mode], env=env, start_new_session=True,
                                          stdout=sys.stderr) as child:
                        child.send_signal(signal.SIGINT)
                        try:
                            observed[mode+"_interrupted_exit"] = child.wait(timeout=10)
                        except subprocess.TimeoutExpired:
                            try:
                                os.killpg(child.pid, signal.SIGKILL)
                            except ProcessLookupError:
                                pass
                            raise
                observed[mode+"_ns"] = run(command, copies[mode], env)
                if outputs(copies[mode], artifacts) != expected:
                    raise RuntimeError(f"{mode} differs from clean Direct output at edit {i}")
            results.append(observed)
    finally:
        if active:
            monitor("stop")
    return dict(steps=results, monitor_lifecycle_ns=session_ns,
                monitored_total_ns=sum(x["monitored_ns"] for x in results)+session_ns,
                normal_total_ns=sum(x["normal_ns"] for x in results),
                identical_artifacts=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("verify", "audit", "session"))
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--omktr", type=Path, default=Path(__file__).resolve().parents[1] / "omktr")
    parser.add_argument("--state", type=Path)
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--artifact", action="append")
    parser.add_argument("--goal", action="append", default=[])
    parser.add_argument("--managed", action="store_true", help="audit managed Ninja instead of Direct")
    parser.add_argument("--steps", type=Path)
    parser.add_argument("--temporary", type=Path)
    args = parser.parse_args()
    if any(n.startswith("-") for n in args.goal):
        parser.error("use target names for --goal")
    os.environ["OMKTR_WORKSPACE_TOOL"] = str(args.omktr.resolve(strict=True))
    root = args.source.resolve(strict=True)
    if args.action == "verify":
        if not args.state:
            parser.error("verify requires --state")
        data = verify(root, args.goal, args.state, args.record)
    else:
        if not args.artifact:
            parser.error("choose at least one --artifact to check against a fresh control")
        if (root / ".openmktr").exists() or any(path.is_symlink() for path in root.rglob("*")):
            parser.error("use a fresh source tree without symlinks or previous managed graphs")
        with tempfile.TemporaryDirectory(dir=args.temporary, prefix="omktr-lab-") as tmp:
            location = Path(tmp).resolve()
            if location.is_relative_to(root):
                parser.error("keep temporary storage outside the input tree")
            if args.action == "audit":
                data = audit(location, root, args.goal, args.artifact, args.managed)
            else:
                if not args.steps:
                    parser.error("session requires --steps")
                data = session(location, root, args.goal, args.artifact, json.loads(args.steps.read_text()))
    print(json.dumps(data, indent=2))
    if data.get("changed_at_same_mtime"):
        return 1
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, KeyError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"workspace lab failed: {error}", file=sys.stderr)
        sys.exit(2)

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Small GNU reference cases and reproducible ready-order perturbations."""
import argparse
import json
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from incremental import MODES, digest, inventory, snapshot  # noqa: E402


def cases():
    # Each case has a literal independent control as well as the GNU oracle.
    # The repeated invocation has to leave the selected outputs untouched.
    simple = {
        "private": ("result: private X := parent\nresult: child\n"
                    "\t@echo $(X) > $@\nchild:\n\t@echo child$(X) > $@\n",
                    {"child": "child\n", "result": "parent\n"}),
        "private-export": ("result: private export LOCAL_ONLY := value\nresult: child\n"
                           "\t@echo parent-$$LOCAL_ONLY > $@\nchild:\n\t@echo child-$$LOCAL_ONLY > $@\n",
                           {"child": "child-\n", "result": "parent-value\n"}),
        "feature-check": ("result:\n\t@echo '$(filter order-only,$(.FEATURES))' > $@\n",
                          {"result": "order-only\n"}),
        "makefile-list": ("result:\n\t@echo '$(MAKEFILE_LIST)' > $@\n", {"result": "Makefile\n"}),
        "default-goal": (".hidden:\n\t@echo hidden > result\nresult:\n\t@echo all > $@\n",
                         {"result": "all\n"}),
        "goal-reset": ("first:\n\t@echo wrong > result\n.DEFAULT_GOAL :=\nresult:\n\t@echo second > $@\n",
                       {"result": "second\n"}),
        "shell-assignment": ("X != echo hello && exit 6\nresult:\n\t@echo $(X)-$(.SHELLSTATUS) > $@\n",
                             {"result": "hello-6\n"}),
        "immediate": ("X ::= fast\nY :::= hi$$there\nresult:\n"
                      "\t@printf '%s\\n' '$(X)-$(value Y)' > $@\n", {"result": "fast-hi$$there\n"}),
    }
    for name, (makefile, expected) in simple.items():
        yield name, dict(files={"Makefile": makefile}, expected=expected)
    yield "private-global-export", dict(
        files={"Makefile": "private export LOCAL_ONLY := secret\nresult:\n"
               "\t@echo '$(LOCAL_ONLY)':\"$$LOCAL_ONLY\" > $@\n"
               "\t@$(MAKE) -f sub.mk child\n",
               "sub.mk": "child:\n\t@echo '$(LOCAL_ONLY)':\"$$LOCAL_ONLY\" > $@\n"},
        expected={"result": ":\n", "child": ":\n"})
    yield "command-line", dict(
        files={"Makefile": "result:\n\t@echo '$(VALUE) $(filter -O%,$(MAKEFLAGS))' > $@\n"},
        args=["--eval=VALUE := cli", "--jobserver-style=fifo", "-Otarget", "result"],
        expected={"result": "cli -Otarget\n"})
    yield "intermediate", dict(
        files={"Makefile": ".NOTINTERMEDIATE:\nall: x.out\n%.out: %.mid\n\t@cp $< $@\n"
               "%.mid: %.in\n\t@cp $< $@\n", "x.in": "ok"},
        expected={"x.mid": "ok", "x.out": "ok"})
    for key, name, spelling in (("space", "a b", r"a\ b"), ("colon", "a:b", r"a\:b"),
                                ("hash", "a#b", r"a\#b"), ("dollar", "a$b", "a$$b")):
        yield "escaped-" + key, dict(
            files={"Makefile": f"all: {spelling}\n{spelling}: input\n"
                   "\t@printf '%s' '$@' > '$@'\n", "input": "ok"}, expected={name: name})
    # A phony reporter observes each invocation's restart count. A regular
    # target interpolating MAKE_RESTARTS would itself change command text.
    yield "restart", dict(files={"Makefile": "include config.mk\n.PHONY: all\nall: result\n"
                                 "\t@echo $(VALUE)-$(MAKE_RESTARTS) > report\n"
                                 "result: config.mk\n\t@cp $< $@\n"
                                 "config.mk:\n\t@echo 'VALUE = ready' > $@\n"},
                          expected={"result": "VALUE = ready\n", "report": "ready-1\n"},
                          after={"result": "VALUE = ready\n", "report": "ready-\n"},
                          observed=["result"])
    yield "preload", dict(files={"Makefile": "result:\n\t@echo $(VALUE) > result\n",
                                 "local.mk": "VALUE := loaded\n"},
                          env={"MAKEFILES": "local.mk"}, expected={"result": "loaded\n"})
    yield "nested-c", dict(files={"one/two/Makefile": "result:\n\t@echo done > ../../result\n\t@touch result\n"},
                           args=["-C", "one", "-C", "two"], launcher_dir="one/two",
                           expected={"result": "done\n"})
    yield "recipe-prefix", dict(files={"Makefile": "include prefix.mk\nresult:\n>@echo yes > $@\n",
                                       "prefix.mk": ".RECIPEPREFIX := >\n"}, expected={"result": "yes\n"})
    yield "recipe-after-endif", dict(
        files={"Makefile": "ifeq (yes,yes)\ninclude prefix.mk\nresult:\nendif\n>@echo $@ > $@\n",
               "prefix.mk": ".RECIPEPREFIX := >\n"},
        expected={"result": "result\n"})
    yield "extra", dict(files={"Makefile": "result: input\n\t@cat $^ config > $@\n"
                               "result: .EXTRA_PREREQS := config\n", "input": "a", "config": "b"},
                        expected={"result": "ab"}, edit=("config", "c"), after={"result": "ac"})
    for name, args, value in (("what-if", ["-W", "input", "result"], "new"),
                              ("assume-old", ["-o", "input", "result"], "old")):
        yield name, dict(files={"Makefile": "result: input\n\t@cp input $@\n",
                                "result": "old", "input": "new"},
                         args=args, expected={"result": value}, populated=True,
                         after={"result": "new"})
    yield "grouped-missing", dict(files={"Makefile": "all: b\na b &: input\n"
                                         "\t@echo action >> actions; cp input a; cp input b\n",
                                         "input": "ok", "b": "ok"},
                                  expected={"a": "ok", "b": "ok", "actions": "action\n"})


def schedules(seed):
    # Perturb independent names within each group, never across a barrier.
    rng = random.Random(seed)
    siblings = ["a", "b", "c", "d"]
    rng.shuffle(siblings)
    group = " ".join(siblings)
    yield "grouped", dict(
        files={"Makefile": f"all: {group}\na b &: input\n"
               "\t@echo action >> actions; cp input a; cp input b\n"
               "c d: input\n\t@echo $@ >> actions; cp input $@\n", "input": "ok"},
        expected={name: "ok" for name in siblings}, order=group, actions=["action", "c", "d"])
    for label, prefix, goals, prereq in (
        ("missing-edge", ".NOTPARALLEL: all\n", "consumer producer", ""),
        ("repaired-edge", "", "consumer producer", "producer"),
        ("serial", ".NOTPARALLEL: all\n", "producer consumer", ""),
        ("barrier", "", "producer .WAIT consumer", ""),
    ):
        makefile = (prefix + "all: " + goals + "\nproducer:\n\t@echo producer >> actions; echo ok > $@\n"
                    + f"consumer: {prereq}\n\t@echo consumer >> actions; cat producer > $@\n")
        yield label, dict(files={"Makefile": makefile}, order=goals,
                          expected={"producer": "ok\n", "consumer": "ok\n"},
                          actions=["producer", "consumer"], negative=label == "missing-edge")


def run_case(root, name, case, tools, jobs, seed):
    directory = root / (f"seed-{seed}" if seed is not None else "cases") / name
    pristine = directory / "source"
    pristine.mkdir(parents=True)
    for idx, (file, value) in enumerate(case["files"].items()):
        path = pristine / file
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(value)
        # Controlled old/new input order, including already populated targets.
        stamp = 1700000000 + (5 - idx if name == "what-if" else idx)
        os.utime(path, (stamp, stamp))
    original = inventory(pristine)
    evidence = dict(case=name, seed=seed, jobs=jobs, order=case.get("order"), modes={}, failures=[])
    expected_actions = case.get("actions", [])
    forbidden = ("MAKE", "MFLAGS", "KATI_", "OMKTR_", "NINJA")
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(forbidden) and k not in ("X", "LOCAL_ONLY", "VALUE")}
    env.update(case.get("env", {}))
    for mode in MODES:
        tree = directory / mode
        shutil.copytree(pristine, tree)
        history = evidence["modes"][mode] = []
        expected = case["expected"]
        for phase in (["initial"] if case.get("negative") else ["initial", "repeat", "settled"]):
            options = list(case.get("args", []))
            if phase == "repeat" and case.get("edit"):
                path, data = case["edit"]
                (tree / path).write_text(data)
            if phase != "initial" and case.get("populated"):
                options = ["result"]
            if phase != "initial":
                expected = case.get("after", expected)
            args = ["-j" + str(jobs)] + options
            command = {
                "make": [tools["make"], *args],
                "direct": [tools["omktr"], *args],
                "build": [tools["omktr"], "build", *args],
                "ninja": [tools["omktr"], "--ninja", "--regen", *args],
            }[mode]
            steps = [command]
            if mode == "ninja":
                steps.append(["sh", "./ninja.sh", "-j" + str(jobs)])
            result = dict(phase=phase, steps=[])
            history.append(result)
            for number, step in enumerate(steps):
                log = directory / f"{mode}-{phase}-{number}.log"
                working = tree / case.get("launcher_dir", ".") if number else tree
                with log.open("wb") as stream:
                    run = subprocess.run(step, cwd=working, env=env, timeout=20,
                                         stdout=stream, stderr=subprocess.STDOUT)
                result["steps"].append(dict(command=step, exit=run.returncode, log=log.name))
                if run.returncode:
                    break
            trace = tree / "actions"
            result["actions"] = trace.read_text().splitlines() if trace.is_file() else []
            actual = {file: (tree / file).read_text() if (tree / file).is_file() else None for file in expected}
            result["outputs"] = actual
            result["files"] = snapshot(tree, case.get("observed", expected))
            if case.get("negative"):
                if not run.returncode or result["actions"][:1] != ["consumer"]:
                    evidence["failures"].append(f"{mode} missing-edge control did not reach the consumer failure")
                break
            if run.returncode or actual != expected:
                evidence["failures"].append(f"{mode} {phase} failed or output differs, see {log.name}")
                break
            if expected_actions and sorted(result["actions"]) != sorted(expected_actions):
                evidence["failures"].append(f"{mode} {phase} action count differs")
            if phase != "initial" and (phase == "settled" or "after" not in case):
                if result["files"] != history[-2]["files"]:
                    evidence["failures"].append(f"{mode} {phase} should have been quiet")
        if inventory(pristine) != original:
            raise RuntimeError(f"Pristine inputs modified in {name}")
    return evidence


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--omktr", type=Path, required=True)
    parser.add_argument("--make", default="gmake")
    parser.add_argument("--jobs", required=True, type=int)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--seed", type=int, action="append")
    parser.add_argument("--case", action="append")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("Positive job count required")
    tools = {"make": str(Path(shutil.which(args.make) or args.make).resolve()),
             "omktr": str(args.omktr.resolve())}
    runs = [(n, c, None) for n, c in cases()]
    for seed in args.seed or (42, 57, 79):
        runs.extend((n, c, seed) for n, c in schedules(seed))
    if args.case:
        if not set(args.case) <= {n for n, _, _ in runs}:
            parser.error("Unknown case")
        runs = [row for row in runs if row[0] in args.case]
    versions = {name: subprocess.check_output([cmd, "--version"], text=True) for name, cmd in tools.items()}
    if not versions["make"].startswith("GNU Make ") or "\nomktr " in versions["make"]:
        parser.error("GNU Make reference required")
    args.output.mkdir(parents=True)
    versions["ninja"] = subprocess.check_output(["ninja", "--version"], text=True).strip()
    report = dict(versions=versions, jobs=args.jobs, results=[], failures=[],
                  sha256={name: digest(Path(path)) for name, path in tools.items()})
    for name, case, seed in runs:
        try:
            result = run_case(args.output, name, case, tools, args.jobs, seed)
            report["results"].append(result)
            failures = result["failures"]
        except Exception as error:
            failures = [str(error)]
        for failure in failures:
            message = f"{name} seed={seed} jobs={args.jobs}: {failure}"
            report["failures"].append(message)
            print(message)
        (args.output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"{len(runs)} cases and repeated schedules, {len(report['failures'])} failures")
    return bool(report["failures"])


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise pinned release trees. Only for the external oracle environment."""
import argparse
import json
from pathlib import Path
import shutil
import sys
import tarfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from incremental import Campaign, MODES, digest, inventory, mutate, rebuilt, snapshot  # noqa: E402


PROJECTS = {
    "make": dict(configure=["--disable-nls", "--without-guile"],
                 artifacts=["make", "lib/libgnu.a", "src/*.o", "lib/*.o"],
                 leaf="src/ar.c", header="src/config.h", binary="make"),
    "sqlite": dict(configure=["--disable-readline", "--disable-shared"],
                   artifacts=["sqlite3", "sqlite3.o", "libsqlite3.a"],
                   leaf="sqlite3.c", header="sqlite3.h", binary="sqlite3"),
}


def source(campaign, project, archives):
    pins = json.loads((HERE.parent / "dependency-campaign.json").read_text())
    pin, = [p for p in pins["components"] if p["id"] == project]
    archive = archives / pin["archive"]
    if digest(archive) != pin["sha256"]:
        raise ValueError(f"Digest mismatch for {archive.name}")
    root = campaign.root / project / "pristine"
    with tarfile.open(archive) as release:
        release.extractall(root, filter="data")
    tree, = root.iterdir()
    return tree, pin


def smoke(campaign, tree, project, binary, phase):
    if project == "sqlite":
        command = [str(binary), ":memory:", "create table t(i);insert into t values(42);select * from t;"]
    else:
        makefile = tree.parent / "probe.mk"
        makefile.write_text("all:\n\t@echo 42\n")
        command = [str(binary), "-f", str(makefile), "all"]
    campaign.run(tree, command, phase)
    log = Path(campaign.commands[-1]["log"])
    if log.read_text().strip() != "42":
        raise ValueError(f"Failed {phase} probe: {log}")


def check_mode(campaign, project, pristine, mode, directory):
    spec = PROJECTS[project]
    tree = directory / mode
    shutil.copytree(pristine, tree)
    campaign.run(tree, ["./configure", "--prefix=/usr", *spec["configure"]], "configure")
    probe = dict(configure_sha256=digest(tree / "Makefile"), stages={})
    last = {}
    for stage, changed in (("clean", None), ("no-change", None),
                           ("source", spec["leaf"]), ("header", spec["header"]),
                           ("repeat", None)):
        if changed:
            # Never change third-party source bytes to make a build succeed.
            mutate(tree, [dict(action="touch", path=changed)])
        campaign.build(tree, {}, mode, stage)
        current = snapshot(tree, spec["artifacts"], require=f"{mode} {stage}")
        probe["stages"][stage] = {
            "rebuilt": sorted(rebuilt(last, current)),
            "sha256": {path: output["sha256"] for path, output in current.items()},
        }
        last = current
    smoke(campaign, tree, project, tree / spec["binary"], "test")
    stage = directory / (mode + "-install")
    campaign.build(tree, {"args": [f"DESTDIR={stage}", "install"]}, mode, "install")
    installed = stage / "usr/bin" / spec["binary"]
    smoke(campaign, tree, project, installed, "installed-test")
    probe["installed"] = inventory(stage)
    if digest(installed) != digest(tree / spec["binary"]):
        raise ValueError(f"{mode} installed binary differs from its build")
    return probe


def compare(probes):
    failures = []
    oracle = probes["make"]
    for name, stage in oracle["stages"].items():
        if name in ("no-change", "repeat") and stage["rebuilt"]:
            failures.append(f"GNU reference unexpectedly rebuilt on {name}")
        if name in ("source", "header") and not stage["rebuilt"]:
            failures.append(f"GNU reference did not exercise {name}")
    for mode, probe in probes.items():
        if probe["installed"] != oracle["installed"]:
            failures.append(f"{mode} staged installation differs")
        for stage, result in probe["stages"].items():
            if result["sha256"] != oracle["stages"]["clean"]["sha256"]:
                failures.append(f"{mode} {stage} artifacts differ from clean build")
            if result["rebuilt"] != oracle["stages"][stage]["rebuilt"]:
                failures.append(f"{mode} {stage} changed target set differs")
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archives", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--omktr", type=Path, required=True)
    parser.add_argument("--make", default="gmake")
    parser.add_argument("--cc", default="clang")
    parser.add_argument("--project", choices=PROJECTS, action="append")
    parser.add_argument("--timeout", type=float, default=240)
    parser.set_defaults(env=["CFLAGS=-O0 -g0"])
    args = parser.parse_args()
    campaign = Campaign(args)
    report = dict(tools={}, projects={}, failures=[])
    compiler = campaign.root / "custom-cc"
    # SQLite's shell embeds __FILE__ from the configure-selected absolute
    # checkout. Normalize that input identically before compiling every tree.
    compiler.write_text('#!/bin/sh\nexec "$OMKTR_TRIAL_CC" "-ffile-prefix-map=$PWD=." "$@"\n')
    compiler.chmod(0o755)
    campaign.env.update(CC=str(compiler), OMKTR_TRIAL_CC=args.cc)
    try:
        versions = campaign.root / "versions"
        versions.mkdir()
        for tool in ("cc", "make", "omktr", "ninja"):
            path = Path(shutil.which(campaign.tools[tool]) or campaign.tools[tool]).resolve()
            campaign.run(versions, [str(path), "--version"], "version-" + tool)
            version = Path(campaign.commands[-1]["log"]).read_text()
            report["tools"][tool] = dict(path=str(path), sha256=digest(path), version=version)
        if not report["tools"]["make"]["version"].startswith("GNU Make ") or \
                "\nomktr " in report["tools"]["make"]["version"]:
            raise ValueError("An external GNU Make oracle is required")
        for project in args.project or PROJECTS:
            pristine, pin = source(campaign, project, args.archives)
            original = inventory(pristine)
            record = dict(pin=pin, jobs={})
            report["projects"][project] = record
            for jobs in (1, 4):
                directory = campaign.root / project / f"jobs-{jobs}"
                directory.mkdir()
                campaign.args.jobs = jobs
                probes = {}
                record["jobs"][jobs] = probes
                for mode in MODES:
                    print(f"{project} -j{jobs} {mode}", flush=True)
                    try:
                        probes[mode] = check_mode(campaign, project, pristine, mode, directory)
                    except Exception as error:
                        report["failures"].append(f"{project} -j{jobs} {mode}: {error}")
                    finally:
                        if inventory(pristine) != original:
                            raise ValueError(f"Modified pristine {project} sources")
                if "make" in probes:
                    report["failures"].extend(f"{project} -j{jobs} {msg}" for msg in compare(probes))
            record["source_verified"] = True
    except Exception as error:
        report["failures"].append(str(error))
    finally:
        (campaign.root / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report["failures"], indent=2))
    return bool(report["failures"])


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise pinned release trees. Only for the external oracle environment."""
import argparse
import json
import os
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


# Regressions from default-goal builds. Keep the original cross-mode trials
# usable with just the two archives they require.
DEFAULT_GOALS = {
    "busybox": ["busybox", "**/*.o"],
    "musl": ["lib/libc.a", "lib/libc.so", "obj/**/*.lo", "obj/crt/**/*.o"],
    "bzip2": ["libbz2.a", "bzip2", "bzip2recover", "*.o"],
}
EXTRA_PINS = [
    dict(id="bzip2", archive="bzip2-1.0.8.tar.gz",
         source="https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz",
         sha256="ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269"),
    dict(id="musl", archive="musl-1.2.5.tar.gz",
         source="https://musl.libc.org/releases/musl-1.2.5.tar.gz",
         sha256="a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4"),
]


def source(campaign, project, archives):
    pins = json.loads((HERE.parent / "dependency-campaign.json").read_text())
    pin, = [p for p in pins["components"] + EXTRA_PINS if p["id"] == project]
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


def default_goal(campaign, project, pristine):
    """Run both tools in the same path, including the unqualified omktr command."""
    parent = campaign.root / project
    configured = parent / "configured"
    shutil.copytree(pristine, configured, symlinks=True)
    reference = ["{make}", f"-j{len(os.sched_getaffinity(0))}"]
    if project == "busybox":
        campaign.env["HOST_EXTRACFLAGS"] = "-O0"
        campaign.run(configured, ["{make}", "allnoconfig"], "configure")
        config = configured / ".config"
        settings = config.read_text()
        for name in ("BUSYBOX", "SHOW_USAGE", "ECHO", "CAT", "WC", "TRUE", "FALSE"):
            settings = settings.replace(f"# CONFIG_{name} is not set", f"CONFIG_{name}=y")
        config.write_text(settings)
        campaign.run(configured, ["{make}", "oldconfig"], "oldconfig")
    elif project == "musl":
        campaign.run(configured, ["./configure", "--prefix=/usr", "--disable-wrapper"],
                     "configure")

    tree = parent / "src"
    patterns = DEFAULT_GOALS[project]
    results = {}

    def hashes(stage):
        snap = snapshot(tree, patterns, require=stage)
        return {name: item["sha256"] for name, item in snap.items()}

    def edit_version():
        header = tree / "bzlib_private.h"
        old = b"1.0.8, 13-Jul-2019"
        if header.read_bytes().count(old) != 1:
            raise ValueError("unexpected bzip2 version string")
        header.write_bytes(header.read_bytes().replace(old, b"1.0.8, edit-visible"))

    for mode, command in (("make", reference), ("plain", ["{omktr}"])):
        shutil.copytree(configured, tree, symlinks=True)
        campaign.run(tree, command, mode + "-clean")
        initial = snapshot(tree, patterns, require=mode)
        results[mode] = {name: item["sha256"] for name, item in initial.items()}
        if project == "busybox":
            if not (tree / "docs/busybox.net/BusyBox.html").stat().st_size:
                raise ValueError("empty BusyBox documentation")
            campaign.run(tree, ["./busybox", "echo", "42"], mode + "-probe")
            if Path(campaign.commands[-1]["log"]).read_text().strip() != "42":
                raise ValueError("BusyBox echo failed")
        campaign.run(tree, command, mode + "-repeat")
        if rebuilt(initial, snapshot(tree, patterns, require=mode)):
            raise ValueError(f"{mode} rewrote current outputs")
        if project == "bzip2":
            stage = parent / (mode + "-install")
            campaign.run(tree, command + [f"PREFIX={stage}", "install"], mode + "-install")
            if rebuilt(initial, snapshot(tree, patterns, require=mode)):
                raise ValueError(f"{mode} recompiled during installation")
            if digest(stage / "bin/bzip2") != results[mode]["bzip2"]:
                raise ValueError(f"{mode} installed a different bzip2")
            if mode == "plain":
                edit_version()
                campaign.run(tree, command, "edited")
                results["edited"] = hashes("edited")
                if b"edit-visible" not in (tree / "bzip2").read_bytes():
                    raise ValueError("incremental bzip2 still has the old version")
        tree.rename(parent / mode)
    if results["make"] != results["plain"]:
        raise ValueError("default goal changed the file set or output bytes")
    if project == "bzip2":
        shutil.copytree(configured, tree, symlinks=True)
        edit_version()
        campaign.run(tree, reference, "clean-edited")
        if hashes("clean-edited") != results["edited"]:
            raise ValueError("incremental bzip2 differs from clean edited reference")
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archives", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--omktr", type=Path, required=True)
    parser.add_argument("--make", default="gmake")
    parser.add_argument("--cc", default="clang")
    parser.add_argument("--project", choices=(*PROJECTS, *DEFAULT_GOALS), action="append")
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
            if project in DEFAULT_GOALS:
                previous = campaign.env
                campaign.env = dict(previous, CC=campaign.tools["cc"])
                try:
                    record["default"] = default_goal(campaign, project, pristine)
                except Exception as error:
                    report["failures"].append(f"{project} default: {error}")
                finally:
                    campaign.env = previous
                    if inventory(pristine) != original:
                        raise ValueError(f"Modified pristine {project} sources")
                record["source_verified"] = True
                continue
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

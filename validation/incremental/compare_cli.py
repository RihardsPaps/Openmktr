#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise the installed comparison CLI in the external GNU reference gate."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def check(directory, binary, make):
    directory.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="omktr-cli-") as scratch:
        # The evidence upload only needs the results, never another binary.
        tool = Path(scratch) / "bin/omktr"
        tool.parent.mkdir()
        shutil.copy(binary, tool)
        helper = Path(scratch) / "libexec/openmktr/compare.py"
        helper.parent.mkdir(parents=True)
        shutil.copy(Path(__file__).resolve().parents[1] / "incremental.py", helper)
        check_commands(directory, tool, make)


def check_commands(directory, tool, make):
    source = directory / "project"
    source.mkdir()
    source.joinpath("input").write_text("old")
    base = "all: result\nresult: input\n\t@cp input result\n"
    source.joinpath("Makefile").write_text(base)

    def compare(name, expected, *options):
        command = [str(tool), "--compare", "--make", make, "--source", str(source),
                   "--artifact", "result", "--output", str(directory / name), *options]
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=90)
        (directory / f"{name}.log").write_text(result.stdout)
        if result.returncode != expected:
            raise RuntimeError(f"Unexpected {name} status {result.returncode}: {result.stdout}")
        return result.stdout

    invalid = subprocess.run([tool, "--compare", "--make", make, "--output", directory / "empty"],
                             capture_output=True, text=True, timeout=10)
    if invalid.returncode != 2 or "--source" not in invalid.stderr or (directory / "empty").exists():
        raise RuntimeError("Missing selection should show usage before creating a report")
    missing = compare("missing", 2, "--artifact", "missing.bin")
    if "missing.bin" not in missing or "baseline" not in missing:
        raise RuntimeError("Missing required artifact was not identified")
    public = directory / "summary.json"
    diagnostic = compare("edit", 0, "--replace", "input", "old", "new",
                         "--optional-artifact", "missing.*", "--expect-rebuild", "result",
                         "--measure", "5", "--edit-at", "3", "--preview-share",
                         "--share-report", str(public), "--env", "TEST_VALUE=do-not-share")
    text = public.read_text()
    if str(directory) in text or "do-not-share" in text or text not in diagnostic:
        raise RuntimeError("Unexpected shareable report contents")
    valid = json.loads((directory / "edit/report.json").read_text())
    timing = valid["runs"][0]["timing"]
    if timing["edit_at"] != 3 or any(len(row["seconds"]) != 5 for row in timing["modes"].values()):
        raise RuntimeError("The timing sequence is incomplete")
    source.joinpath("Makefile").write_text("all: result\nresult:\n\t@cp input result\n")
    shared = compare("shared", 1, "--write", "input", "new")
    if "GNU Make incremental build" not in shared or "clean output mismatch" not in shared:
        raise RuntimeError("Shared stale artifacts were not explained")
    source.joinpath("Makefile").write_text(".PHONY: result\n" + base)
    work = compare("excess", 3)
    if "baseline-noop" not in work or "settled-noop" not in work:
        raise RuntimeError("Excess work was not explained")
    source.joinpath("Makefile").write_text("all:\n\t@false\n")
    failure = compare("failure", 2)
    if "expected exit 0" not in failure or "baseline.log" not in failure:
        raise RuntimeError("Failed baseline was not explained")
    if source.joinpath("input").read_text() != "old" or source.joinpath("result").exists():
        raise RuntimeError("Source inputs were modified")
    print(f"Installed comparison CLI passed for {os.path.basename(tool)}")

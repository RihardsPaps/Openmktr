#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Local AArch64 candidate checks, with no release or upload operation."""
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import package_release as package  # noqa: E402


def trial(root, binary):
    """Compile and execute through the archive's installed helper layout."""
    payload = {name: (ROOT / name).read_bytes() for name in package.LICENSE_FILES}
    payload.update({name: (ROOT / source).read_bytes()
                    for name, source in package.SUPPORT_FILES.items()})
    payload.update({"bin/omktr": binary.read_bytes(), "README.txt": b"Openmktr v0.0.0 local trial\n",
                    "runtime-dependencies.txt": b"Local trial only\n"})
    archive = root / "local-trial.tar.gz"
    package.write_archive(archive, "trial", payload)
    with tarfile.open(archive) as opened:
        opened.extractall(root, filter="data")
    prefix = root / "local prefix"
    subprocess.run(["sh", root / "trial/install.sh", "--versioned", prefix], check=True)
    tool = prefix / "bin/omktr"
    subprocess.run([tool, "--compare", "--help"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([tool, "--workspace", "--help"], check=True, stdout=subprocess.DEVNULL)
    (root / "Makefile").write_text("build:\n\t@echo literal > result\n")
    subprocess.run([prefix / "bin/omktr", "build"], cwd=root, check=True)
    if (root / "result").read_text() != "literal\n":
        raise ValueError("Installed Make entry point failed to run the build goal")
    digests = set()
    for mode, options in (("direct", []), ("managed", ["--ninja"]),
                          ("standalone", ["--emit-ninja=."])):
        tree = root / mode
        tree.mkdir()
        (tree / "Makefile").write_text("all: check\ncheck: check.c\n\t@clang $< -o $@\n")
        (tree / "check.c").write_text('#include <stdio.h>\nint main(void){puts("ok");}\n')
        for jobs in (1, 4):
            subprocess.run([tool, *options, "-j" + str(jobs), "all"], cwd=tree, check=True)
            if mode == "standalone":
                subprocess.run(["sh", "./ninja.sh", "-j" + str(jobs)], cwd=tree, check=True)
            if subprocess.check_output([tree / "check"]) != b"ok\n":
                raise ValueError(f"{mode} executable returned unexpected bytes")
            digests.add(hashlib.sha256((tree / "check").read_bytes()).hexdigest())
    if len(digests) != 1:
        raise ValueError("Compiler outputs differ across modes")
    return hashlib.sha256(binary.read_bytes()).hexdigest()


def main():
    if platform.system() != "Linux" or platform.machine() != "aarch64":
        sys.exit("Requires a native AArch64 Linux/musl runner")
    for target in ("out/capsule_atom_store_test", "out/capsule_atom_pages_test", "out/capsule_graph_test"):
        subprocess.run([ROOT / target], cwd=ROOT, check=True)
    results = {}
    for name in ("omktr", "omktr-static"):
        binary = ROOT / name
        package.musl_interpreter(binary.read_bytes(), architecture="aarch64", static=name == "omktr-static")
        subprocess.run([sys.executable, ROOT / "tests/build_tools.py"], cwd=ROOT,
                       env={**os.environ, "OMKTR_BINARY": str(binary)}, check=True)
        with tempfile.TemporaryDirectory() as scratch:
            results[name] = trial(Path(scratch), binary)
    print(json.dumps({"architecture": platform.machine(), "candidate_sha256": results}, indent=2))


if __name__ == "__main__":
    main()

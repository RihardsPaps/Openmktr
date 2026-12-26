#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Build an external module in a disposable directory against prepared Linux headers."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def exercise(args, root, mode, jobs):
    module = root / "module"
    module.mkdir()
    (module / "Kbuild").write_text("obj-m := smoke.o\n")
    source = module / "smoke.c"
    obj = module / "smoke.o"
    ko = module / "smoke.ko"
    order = module / "modules.order"
    graph = root / "graph"
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("MAKE", "KATI_", "OMKTR_"))}

    def build(target):
        cmd = [args.omktr]
        if mode == "managed":
            cmd.extend(["--ninja", "--output-dir", graph])
        if mode == "standalone":
            cmd.append(f"--emit-ninja={graph}")
        if mode == "direct":
            cmd.extend(["-C", args.kernel_dir])
        else:
            # Linux 6.13+ accepts -f. Keep Ninja's working directory and
            # managed build lock out of the read-only kernel headers.
            cmd.extend(["-f", args.kernel_dir / "Makefile"])
        cmd.extend([f"-j{jobs}", f"M={module}"])
        if args.llvm:
            cmd.append("LLVM=1")
        subprocess.run([*cmd, target], cwd=module, env=env, check=True, timeout=120)
        if mode == "standalone":
            subprocess.run(["sh", graph / "ninja.sh", f"-j{jobs}"], cwd=module,
                           env=env, check=True, timeout=120)

    def compile_module(description):
        source.write_text('#include <linux/module.h>\n'
                          f'MODULE_DESCRIPTION("{description}");\n'
                          'MODULE_LICENSE("GPL");\n')
        build("modules")
        if not any(Path(line).name in ("smoke.o", "smoke.ko")
                   for line in order.read_text().splitlines()):
            raise RuntimeError("modules.order omitted smoke")
        data = ko.read_bytes()
        if not data.startswith(b"\x7fELF") or f"description={description}\0".encode() not in data:
            raise RuntimeError("smoke.ko is missing the expected module description")

    compile_module("initial")
    stamps = [output.stat().st_mtime_ns for output in (obj, ko)]
    build("modules")
    if stamps != [output.stat().st_mtime_ns for output in (obj, ko)]:
        raise RuntimeError("unchanged module was rebuilt")
    compile_module("updated")
    build("clean")
    for output in (obj, ko, order, module / "Module.symvers"):
        if output.exists():
            raise RuntimeError(f"clean left {output.name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel_dir", type=Path, nargs="?",
                        help="prepared kernel build directory (auto-detect if unique)")
    parser.add_argument("--omktr", type=Path, default=Path(__file__).resolve().parents[2] / "omktr")
    parser.add_argument("--llvm", action="store_true", help="pass LLVM=1 to Kbuild")
    args = parser.parse_args()
    if args.kernel_dir is None:
        trees = [path for path in Path("/lib/modules").glob("*/build")
                 if (path / "Makefile").is_file()]
        if len(trees) != 1:
            parser.error(f"found {len(trees)} kernel build trees under /lib/modules, "
                         "specify kernel_dir explicitly")
        args.kernel_dir = trees[0]
    args.kernel_dir = args.kernel_dir.resolve(strict=True)
    args.omktr = args.omktr.resolve(strict=True)
    for mode in ("direct", "managed", "standalone"):
        for jobs in (1, 4):
            print(f"Kbuild {args.kernel_dir} {mode} -j{jobs}", flush=True)
            with tempfile.TemporaryDirectory() as temp:
                exercise(args, Path(temp), mode, jobs)


if __name__ == "__main__":
    main()

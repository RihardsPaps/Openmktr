#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Derive isolated LLVM PGO graphs; never build or train them here.

Run from a source checkout, then use the printed Ninja command. Each invocation
owns a fresh output directory (or verifies an identical prior generation).
Instrumented executables embed a mergeable raw-profile directory, including
children that do not inherit LLVM_PROFILE_FILE. That environment variable still
overrides LLVM's compiled default; the receipt records both filename patterns.
Profile-use snapshots the supplied indexed profile before generating its graph.
The receipt describes graph-generation inputs; the eventual build must separately
bind its actual source, toolchain and binary before performance qualification.

Example: python tools/gen_profile_build.py instrumented --profile-dir /tmp/raw
See https://clang.llvm.org/docs/UsersManual.html#profile-guided-optimization.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess


ROOT = Path(__file__).resolve().parents[1]
COMPILE_FLAGS = ("-std=c++17 -O2 -DNOLOG -Wall -Wextra -stdlib=libc++ -pthread "
                 "-flto=thin -ffunction-sections -fdata-sections")
LINK_FLAGS = ("-stdlib=libc++ -fuse-ld=lld -pthread -flto=thin "
              "-Wl,--gc-sections -Wl,--icf=safe")
RULES = {
    "mkdir": "  command = mkdir -p $out\n  description = MKDIR $out",
    "cxx": ("  command = $cxx $cxxflags -MMD -MF $out.d -c $in -o $out\n"
            "  depfile = $out.d\n  deps = gcc\n  description = CXX $out"),
    "version": ("  command = python3 tools/gen_version.py $out\n"
                "  description = VERSION $out\n  restat = 1"),
    "link": ("  command = $cxx $ldflags $runtime_flags $test_ldflags $in -o $out\n"
             "  description = LINK $out"),
}


class ProfileBuildError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise ProfileBuildError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def ninja_path(value):
    return str(value).replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def shell_value(value):
    # Shell quoting and Ninja escaping are distinct operations, in this order.
    return shlex.quote(str(value)).replace("$", "$$")


def validate_template(source):
    """Accept this small audited template dialect, not arbitrary Ninja syntax."""
    anchors = ["ninja_required_version = 1.13.2", "cxx = clang++",
               "cxxflags = " + COMPILE_FLAGS, "ldflags = " + LINK_FLAGS,
               "build out: mkdir", "default omktr",
               "build out/version_generated.cc: version tools/gen_version.py || out",
               "build out/version_generated.o: cxx out/version_generated.cc || out",
               '  runtime_flags = $$(if [ "$runtime" = static ] || { [ "$runtime" != dynamic ] && '
               "printf '%s\\n' 'int main() { throw 1; }' | $cxx -stdlib=libc++ -fuse-ld=lld "
               "-static-libstdc++ -x c++ - -o /dev/null 2>/dev/null; }; then printf '%s' -static-libstdc++; fi)",
               "  test_ldflags = -Wl,--wrap=clock_gettime"]
    lines = source.splitlines()
    for anchor in anchors:
        require(lines.count(anchor) == 1, "expected exactly one template anchor: " + anchor)
    require(lines[lines.index(anchors[-2]) - 1].startswith("build omktr: link "),
            "runtime selection moved to another edge")
    require(lines[lines.index(anchors[-1]) - 1].startswith("build out/timeutil_test: link "),
            "test-only linker flags moved to another edge")
    remainder = source
    for name, body in RULES.items():
        block = "rule " + name + "\n" + body + "\n"
        require(source.count(block) == 1, "unsupported rule template: " + name)
        remainder = remainder.replace(block, "")
    outputs = {}
    for line in remainder.splitlines():
        if not line or line.startswith("#"):
            continue
        if not line.startswith("build "):
            require(line in anchors, "unsupported template line: " + line)
            continue
        match = re.fullmatch(r"build ([A-Za-z0-9_./-]+): ([a-z]+)(.*)", line)
        require(match is not None, "unsupported build edge: " + line)
        output, rule, tail = match.groups()
        require(output not in outputs, "duplicate output: " + output)
        tokens = tail.split()
        ordered = tokens[-2:] == ["||", "out"]
        inputs = tokens[:-2] if ordered else tokens
        safe = lambda p: re.fullmatch(r"(?:src|out)/[A-Za-z0-9_-]+\.[a-z]+", p)
        if rule == "mkdir":
            valid = output == "out" and not tokens
        elif rule == "cxx":
            valid = (safe(output) and output.startswith("out/") and output.endswith(".o") and ordered and
                     len(inputs) == 1 and inputs[0].endswith(".cc") and
                     (safe(inputs[0]) or
                      (output.endswith("_test.o") and inputs[0] == "tests/" + output[4:-2] + ".cc")))
        elif rule == "version":
            valid = line == anchors[6]
        elif rule == "link":
            valid = (output == "omktr" or re.fullmatch(r"out/[A-Za-z0-9_]+", output))
            valid = valid and not ordered and bool(inputs) and all(
                safe(p) and p.startswith("out/") and p.endswith(".o") for p in inputs)
        elif rule == "phony":
            valid = output == "tests" and not ordered and bool(inputs) and all(
                re.fullmatch(r"out/[A-Za-z0-9_]+", p) for p in inputs)
        else:
            valid = False
        require(valid, "unsupported build edge: " + line)
        outputs[output] = (rule, inputs)
    require(outputs.get("omktr", (None,))[0] == "link", "missing omktr link")
    require(outputs.get("tests", (None,))[0] == "phony", "missing tests aggregate")
    for _, inputs in outputs.values():
        for value in inputs:
            require(not value.startswith("out/") or value in outputs,
                    "unbound generated input: " + value)
    return outputs


def toolchain_identity():
    result = {}
    releases = []
    for tool, pattern in [("clang++", r"clang version (\d+\.\d+\.\d+)"),
                          ("llvm-profdata", r"LLVM version (\d+\.\d+\.\d+)"),
                          ("ld.lld", r"LLD (\d+\.\d+\.\d+)"),
                          ("ninja", None)]:
        executable = shutil.which(tool)
        require(executable, "required tool missing: " + tool)
        completed = subprocess.run([executable, "--version"], text=True,
                                   capture_output=True, check=False)
        version = (completed.stdout + completed.stderr).strip()
        require(completed.returncode == 0, "cannot identify tool: " + tool)
        result[tool] = {"path": str(Path(executable).resolve()), "version": version}
        if pattern:
            match = re.search(pattern, version)
            require(match is not None, "unrecognized LLVM version: " + tool)
            releases.append(match.group(1))
    require(len(set(releases)) == 1, "compiler, linker and llvm-profdata releases differ")
    return result


def absolute_profile_path(value, label):
    require(value is not None, label + " is required")
    path = Path(value)
    require(path.is_absolute(), label + " must be absolute")
    require(not any(ord(c) < 32 or ord(c) == 127 for c in str(path)), "invalid " + label)
    path = path.resolve()
    require(not any(ord(c) < 32 or ord(c) == 127 for c in str(path)), "invalid resolved " + label)
    return path


def generate(root, mode, output_root="out/profile", profile_dir=None,
             profile_data=None, revision=None, toolchain=None):
    root = Path(root).resolve()
    require(not any(ord(c) < 32 or ord(c) == 127 for c in str(root)), "invalid source root")
    require(mode in ("baseline", "instrumented", "use"), "unknown profile mode")
    require(re.fullmatch(r"out/(?:[A-Za-z0-9_-]+/)*[A-Za-z0-9_-]+", output_root),
            "output root must be a relative directory below out/ with simple components")
    prefix = output_root + "/" + mode
    destination = root / prefix
    require(not any(ord(c) < 32 or ord(c) == 127 for c in str(destination.resolve())),
            "invalid resolved output directory")
    require(destination.resolve().is_relative_to(root / "out"), "output escapes source out/")
    require(not destination.is_symlink(), "output directory must not be a symlink")
    source_bytes = (root / "build.ninja").read_bytes()
    source = source_bytes.decode("utf-8").replace("\r\n", "\n").replace("\r", "\n")
    outputs = validate_template(source)
    require(profile_dir is None or mode == "instrumented", "profile directory requires instrumented mode")
    require(profile_data is None or mode == "use", "profile data requires use mode")
    profile = None
    snapshot = None
    flags = []
    if mode == "instrumented":
        path = absolute_profile_path(profile_dir, "profile directory")
        require("%" not in str(path), "profile directory must not contain LLVM filename pattern modifiers")
        require(not path.exists() or path.is_dir(), "profile directory is not a directory")
        # IR PGO's compiled default uses %m and merges concurrent writers, without
        # relying on recipe/recursive children preserving environment variables.
        flags = ["-fprofile-generate=" + str(path)]
        profile = {"directory": str(path), "compiled_pattern": str(path / "default_%m.profraw"),
                   "optional_LLVM_PROFILE_FILE": str(path / "%m-%p.profraw")}
    elif mode == "use":
        path = absolute_profile_path(profile_data, "profile data")
        require(path.is_file(), "profile data is not a file")
        snapshot = path.read_bytes()
        require(snapshot, "profile data is empty")
        stored = destination.resolve() / "input.profdata"
        flags = ["-fprofile-use=" + str(stored)]
        profile = {"input": str(path), "sha256": digest(snapshot), "snapshot": str(stored)}
    identities = {"build.ninja": digest(source_bytes),
                  "tools/gen_profile_build.py": digest(Path(__file__).read_bytes())}
    sources = {value for _, inputs in outputs.values() for value in inputs
               if not value.startswith("out/")}
    sources.update(path.relative_to(root).as_posix() for path in (root / "src").glob("*")
                   if path.suffix in (".h", ".cc") and path.is_file())
    for value in sorted(sources):
        require((root / value).is_file(), "source input missing: " + value)
        identities[value] = digest((root / value).read_bytes())
    source_hash = digest(json.dumps(identities, sort_keys=True).encode())
    revision = revision or os.environ.get("OMKTR_SOURCE_REVISION") or "source-" + source_hash[:16]
    require(re.fullmatch(r"[A-Za-z0-9_.+-]+", revision), "invalid source revision")
    toolchain = toolchain if toolchain is not None else toolchain_identity()
    mapped = {p: prefix + ("/" + p[4:] if p.startswith("out/") else
                           "" if p == "out" else "/" + p) for p in outputs}
    rendered = []
    for line in source.splitlines():
        if line.startswith("cxxflags = ") or line.startswith("ldflags = "):
            line += (" " + " ".join(shell_value(x) for x in flags)) if flags else ""
        elif line == "  command = python3 tools/gen_version.py $out":
            line = "  command = OMKTR_SOURCE_REVISION=" + shell_value(revision) + " python3 tools/gen_version.py $out"
        elif line.startswith("build "):
            output = line[6:].split(":", 1)[0]
            rule, inputs = outputs[output]
            line = "build " + mapped[output] + ": " + rule
            if inputs:
                line += " " + " ".join(mapped.get(p, p) for p in inputs)
            if mode == "use" and rule in ("cxx", "link"):
                line += " | " + ninja_path(profile["snapshot"])
            if rule in ("cxx", "version"):
                line += " || " + prefix
        elif line == "default omktr":
            line = "default " + mapped["omktr"]
        rendered.append(line)
        if line == "ninja_required_version = 1.13.2":
            rendered.append("builddir = " + prefix)
    graph = "\n".join(rendered) + "\n"
    metadata = {"schema": 1, "mode": mode, "source_root": str(root),
                "provenance_scope": "Graph-generation inputs only; bind actual build source, toolchain and binary separately.",
                "source_revision": revision, "source_sha256": source_hash,
                "source_inputs": identities, "toolchain": toolchain,
                "profile": profile, "extra_compile_and_link_flags": flags,
                "graph_sha256": digest(graph.encode()), "binary": mapped["omktr"],
                "tests_target": mapped["tests"],
                "command": ["ninja", "-f", prefix + "/build.ninja"],
                "working_directory": str(root)}
    documents = {"build.ninja": graph.encode(),
                 "build.json": (json.dumps(metadata, indent=2, sort_keys=True) + "\n").encode()}
    if snapshot is not None:
        documents["input.profdata"] = snapshot
    if destination.exists():
        require(all((destination / p).is_file() and (destination / p).read_bytes() == data
                    for p, data in documents.items()),
                "output configuration already exists and differs; choose a fresh --output-root")
    else:
        destination.mkdir(parents=True)
        for name, data in documents.items():
            (destination / name).write_bytes(data)
        if snapshot is not None:
            (destination / "input.profdata").chmod(0o444)
    return metadata


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("baseline", "instrumented", "use"))
    parser.add_argument("--output-root", default="out/profile")
    parser.add_argument("--profile-dir")
    parser.add_argument("--profile-data")
    parser.add_argument("--source-revision")
    args = parser.parse_args()
    try:
        result = generate(ROOT, args.mode, args.output_root, args.profile_dir,
                          args.profile_data, args.source_revision)
    except (ProfileBuildError, OSError) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()

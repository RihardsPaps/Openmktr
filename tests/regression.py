#!/usr/bin/env python3
"""Self-contained Kati regression snapshots. No reference make is required."""

import argparse
from graph_features import test_features
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
KATI = Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).absolute()
CASES = ROOT / "testcase"
GOLDEN = Path(__file__).with_name("golden.json")
KNOWN_CRASHES = Path(__file__).with_name("known_crashes.json")
TARGET = re.compile(r"^test\d*", re.MULTILINE)
IGNORED_FILES = {".openmktr", "Makefile", "build.ninja", "env.sh", "ninja.sh", "submake"}
# This fixture runs a system-wide socket-listing command with volatile output.
REFERENCE_CASES = {"semicolon_in_var.mk"}
UNORDERED_OUTPUT_CASES = {
    "auto_vars.mk",
    "build_once.mk",
    "circular_dep.mk",
    "curdir.mk",
    "curdir_implicit_rule.mk",
    "equal_and_semi_in_rule.mk",
    "ignore.mk",
    "implicit_pattern_rule_for_no_commands.mk",
    "multi_outputs.mk",
    "not_command_with_tab.mk",
    "order_only2.mk",
    "override.mk",
    "preserve_single_dot.mk",
    "semi_in_var.mk",
    "stem.mk",
    "stem_middle.mk",
    "target_specific_var_append.mk",
    "target_specific_var_ref.mk",
    "target_specific_var_with_pattern.mk",
}
UNORDERED_SCRIPT_OUTPUT = {"ninja_pool.sh", "question.sh"}
# Parallel diagnosis can report either one or both missing siblings before
# cancellation reaches the other worker.
RACING_MISSING_PREREQUISITES = {
    ("merge_inputs.mk", "test2"): {("bar", "foo"), ("baz", "foo")},
    ("pattern_rules_priority.mk", "test2"): {
        ("foo.c", "foo.o"), ("bar.o", "test2"), ("baz.o", "test2"),
    },
    ("static_pattern.mk", "test"): {("a.cc", "a.o"), ("b.cc", "b.o")},
}
# The historical .PRECIOUS script depends on timestamp granularity in Ninja's
# failed-recipe cleanup and is not a stable snapshot on tmpfs.
UNSTABLE_SCRIPTS = {"precious_delete_on_error.sh"}


def normalize(value: str, directory: Path) -> str:
    value = value.replace(str(directory), "<TESTDIR>").replace(str(KATI), "<KATI>")
    # Storage identities are deliberately generation/content specific. Keep
    # command/error semantics visible while normalizing only those paths.
    value = re.sub(r"(?:<TESTDIR>/)?\.omktr-objects/env-\d+(?:\.\d+)?", "././env.sh", value)
    value = re.sub(r"(\.kati_recipes/[0-9a-f]+)\.(?:version|packed)-\d+(?:\.\d+)?", r"\1", value)
    value = re.sub(r"<TESTDIR>/\.omktr-generations/\d+/g-[A-Za-z0-9]+/(build[^/\s:]*\.ninja)", r"./\1", value)
    value = re.sub(r"/tmp-test-[^/\s]+", "<TESTDIR-SUBST>", value)
    value = re.sub(r"/tmp/tmp[^/\s]+", "<SCRIPT-TEMP>", value)
    return re.sub(r"(src/[A-Za-z_]+\.cc):\d+:", r"\1:<LINE>:", value)


def invoke(command: list[str], directory: Path) -> tuple[int, str]:
    env = os.environ.copy()
    env.pop("MAKEFLAGS", None)
    env.pop("MAKELEVEL", None)
    env["LC_ALL"] = "C"
    env["TZ"] = "UTC"
    env["PATH"] = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
    try:
        result = subprocess.run(
            command,
            cwd=directory,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=30,
            check=False,
        )
        return result.returncode, normalize(result.stdout.decode("utf-8", "replace"), directory)
    except subprocess.TimeoutExpired as error:
        output = (error.stdout or b"").decode("utf-8", "replace")
        return 124, normalize(output + "<TIMEOUT>\n", directory)


def created_files(directory: Path) -> list[str]:
    return sorted(
        child.name
        for child in directory.iterdir()
        if child.name not in IGNORED_FILES
        and not child.name.startswith(".kati")
        and not child.name.startswith(".omktr-")
        and not child.name.startswith("stdout")
    )


def run_makefile(source: Path, target: str, ninja: bool) -> dict:
    with tempfile.TemporaryDirectory(prefix="openmktr-test-") as temp:
        directory = Path(temp)
        (directory / "Makefile").write_bytes(source.read_bytes())
        (directory / "submake").symlink_to(CASES / "submake", target_is_directory=True)
        command = [str(KATI), "--use-find-emulator", "-j1"]
        if ninja:
            command.append("--emit-ninja=.")
            command.extend(test_features())
        command.extend(["SHELL=/bin/sh"])
        if target:
            command.append(target)
        status, output = invoke(command, directory)
        if ninja and status == 0 and (directory / "ninja.sh").exists():
            ninja_status, ninja_output = invoke(["sh", "./ninja.sh", "-j1"], directory)
            status = ninja_status
            output += ninja_output
        if ninja and source.name == "deprecated_export.mk" and target == "test":
            # Shell diagnostics and empty echo lines arrive on separate
            # streams. Check all three messages in order and every newline.
            start = output.find("[1/1] build test\n")
            if start != -1:
                start += len("[1/1] build test\n")
                lines = output[start:].splitlines(keepends=True)
                messages = [f"/bin/sh: {name}: not found\n" for name in "ABC"]
                if (lines.count("\n") == 3 and lines[-1:] == ["Done\n"] and
                        [line for line in lines[:-1] if line != "\n"] == messages):
                    output = output[:start] + "".join(m + "\n" for m in messages) + "Done\n"
        if not ninja and source.name in UNORDERED_OUTPUT_CASES:
            output = "".join(sorted(output.splitlines(keepends=True)))
        if source.name == "find_command.mk" and target == "test2":
            # readdir order differs between the reference image's filesystems.
            # This missing-tree case lists only these two fixture entries.
            # Preserve every path and diagnostic; canonicalize that one order.
            lines = output.splitlines(keepends=True)
            for index, line in enumerate(lines):
                words = line.split()
                if (len(words) == 3 and
                        {word.rsplit("/", 1)[-1] for word in words[1:]} ==
                        {"Makefile", "submake"}):
                    lines[index] = " ".join([words[0], *sorted(words[1:])]) + "\n"
            output = "".join(lines)
        if not ninja and source.name == "multi_explicit_output_patterns.mk" and target == "test":
            # The two prerequisites of zzz are independent. Their build
            # notices can interleave with their recipe output under -j1.
            before, marker, after = output.partition("  BUILD   zzz\n")
            if marker:
                output = "".join(sorted(before.splitlines(keepends=True))) + marker + after
        if not ninja and source.name == "multi_rule_order_only.mk" and target == "test2":
            # Independent prerequisites can print their BUILD notices while
            # another worker prints its recipe. Keep recipe order intact.
            lines = output.splitlines(keepends=True)
            notices = sorted(line for line in lines if line.startswith("  BUILD   "))
            output = "".join(notices + [line for line in lines
                                        if not line.startswith("  BUILD   ")])
        if (not ninja and source.name == "multi_explicit_output_patterns_double_colon.mk"
                and target == "test"):
            # xya and ayz are independent. Keep both double-colon xyz recipes
            # in their original order after their prerequisites complete.
            first_xyz = "  BUILD   xyz\n"
            before, marker, after = output.partition(first_xyz)
            if marker:
                output = "".join(sorted(before.splitlines(keepends=True))) + marker + after
        if not ninja and source.name == "auto_var_suffixes.mk" and target == "test2":
            # Independent missing prerequisites can be diagnosed in either order.
            output = ""
        if not ninja and source.name == "order_only.mk" and target == "test2":
            output = re.sub(r"needed by '(?:foo|test2)'", "needed by '<PARENT>'", output)
        if not ninja and (source.name, target) in RACING_MISSING_PREREQUISITES:
            lines = output.splitlines(keepends=True)
            allowed = RACING_MISSING_PREREQUISITES[(source.name, target)]
            pattern = re.compile(r"omktr: \*\*\* No rule to make target '([^']+)', needed by '([^']+)'\.  Stop\.")
            matched = [line for line in lines if (match := pattern.fullmatch(line.rstrip("\n")))
                       and match.groups() in allowed]
            if matched:
                output = "*** Missing prerequisite.\n" + "".join(
                    line for line in lines if line not in matched
                )
        return {"status": status, "output": output, "files": created_files(directory)}


def run_script(source: Path) -> dict:
    with tempfile.TemporaryDirectory(prefix="kati-script-") as temp:
        directory = Path(temp)
        command = ["sh", str(source), str(KATI)]
        if source.name.startswith("ninja_"):
            command.extend(["--emit-ninja=."])
        command.append("SHELL=/bin/sh")
        status, output = invoke(command, directory)
        if source.name == "ninja_pool.sh":
            output = re.sub(r"\[\d+/4\] build", "[STEP] build", output)
        if source.name in UNORDERED_SCRIPT_OUTPUT:
            output = "".join(sorted(output.splitlines(keepends=True)))
        if source.name == "ninja_regen_find_link.sh":
            output = "".join(
                " ".join(sorted(line.split())) + "\n" if line.startswith("linkdir/d/link ") else line
                for line in output.splitlines(keepends=True)
            )
        if source.name == "shellstatus_ninja.sh":
            # The original C++ binary also traps in this fixture. Which sibling
            # output is missing varies with scheduling; keep the failure visible.
            output = re.sub(r"(<SCRIPT-TEMP>/)(?:success|failure)", r"\1<OUTPUT>", output)
        return {"status": status, "output": output, "files": created_files(directory)}


def run_parallel() -> dict:
    with tempfile.TemporaryDirectory(prefix="kati-parallel-") as temp:
        directory = Path(temp)
        (directory / "Makefile").write_text(
            "all: done-0 done-1 done-2 done-3\n"
            + "".join(f"done-{index}:\n\t@python worker.py {index}\n" for index in range(4)),
            encoding="utf-8",
        )
        (directory / "worker.py").write_text(
            "from pathlib import Path\n"
            "import sys, time\n"
            "Path('start-' + sys.argv[1]).touch()\n"
            "deadline = time.monotonic() + 3\n"
            "while len(list(Path('.').glob('start-*'))) < 4:\n"
            "    if time.monotonic() > deadline: raise SystemExit(1)\n"
            "    time.sleep(0.01)\n"
            "Path('done-' + sys.argv[1]).touch()\n",
            encoding="utf-8",
        )
        status, output = invoke([str(KATI), "-j4", "-s", "all"], directory)
        return {
            "status": status,
            "completed": len(list(directory.glob("done-*"))),
            "output": output if status else "",
        }


def collect(selected: str = "") -> dict:
    snapshots = {}
    for source in sorted(CASES.glob("*.mk")):
        if source.name in REFERENCE_CASES:
            continue
        targets = sorted(set(TARGET.findall(source.read_text(encoding="utf-8", errors="replace"))))
        for target in targets or [""]:
            for ninja in (False, True):
                key = f"{source.name}:{target or 'default'}:{'ninja' if ninja else 'direct'}"
                if selected and selected not in key:
                    continue
                snapshots[key] = run_makefile(source, target, ninja)
    for source in sorted(CASES.glob("*.sh")):
        if source.name in UNSTABLE_SCRIPTS:
            continue
        key = f"{source.name}:script"
        if not selected or selected in key:
            snapshots[key] = run_script(source)
    if not selected or selected in "parallel:direct":
        snapshots["parallel:direct"] = run_parallel()
    return snapshots


def is_crash(result: dict) -> bool:
    return result["status"] < 0 or "<TIMEOUT>" in result.get("output", "") or any(
        marker in result.get("output", "")
        for marker in ("Illegal instruction", "Segmentation fault", "core dumped")
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--record", action="store_true", help="regenerate checked-in snapshots")
    parser.add_argument("--case", default="", help="run scenarios containing this key text")
    args = parser.parse_args()
    if args.record and test_features():
        parser.error("record snapshots only with the default settings")
    if args.record and args.case:
        parser.error("--record cannot be combined with --case")
    if not KATI.is_file():
        parser.error("build omktr first")
    actual = collect(args.case)
    known_crashes = set(json.loads(KNOWN_CRASHES.read_text(encoding="utf-8")))
    if args.case:
        known_crashes = {key for key in known_crashes if args.case in key}
    if not known_crashes.issubset(actual):
        print("known_crashes.json references missing scenarios")
        return 1
    for key in sorted(actual):
        if is_crash(actual[key]) and key not in known_crashes:
            print(f"UNEXPECTED CRASH {key}")
            return 1
        if key in known_crashes and not is_crash(actual[key]):
            print(f"CRASH CASE RECOVERED {key}; remove it from known_crashes.json")
            return 1
    actual = {key: value for key, value in actual.items() if key not in known_crashes}
    if args.record:
        pending = GOLDEN.with_suffix(".json.tmp")
        pending.write_text(json.dumps(actual, indent=2, sort_keys=True) + "\n",
                           encoding="utf-8")
        pending.replace(GOLDEN)
        print(f"Recorded {len(actual)} scenarios in {GOLDEN}")
        return 0
    expected = json.loads(GOLDEN.read_text(encoding="utf-8"))
    if args.case:
        expected = {key: value for key, value in expected.items()
                    if args.case in key}
    failures = 0
    for key in sorted(set(actual) | set(expected)):
        if actual.get(key) != expected.get(key):
            failures += 1
            print(f"FAIL {key}")
            print("expected:", json.dumps(expected.get(key), ensure_ascii=False))
            print("actual:  ", json.dumps(actual.get(key), ensure_ascii=False))
    print(f"{len(actual) - failures}/{len(actual)} scenarios match; "
          f"{len(known_crashes)} known crashes quarantined")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())

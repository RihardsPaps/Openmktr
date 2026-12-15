# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Capture exact monitor build/test commands, exits, hashes and daemon logs."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tarfile

mode = sys.argv[1]
if mode not in {"normal", "strict", "privileged", "privileged-strict"}:
    raise SystemExit("invalid evidence mode")
revision = os.environ["OMKTR_SOURCE_REVISION"]
strict = "strict" in mode
privileged = "privileged" in mode
out = Path("w04c-evidence")
out.mkdir(exist_ok=True)
daemon_logs = out / (mode + "-daemon-logs")
daemon_logs.mkdir(exist_ok=True)
transcript = out / (mode + ".txt")
env = dict(os.environ, OMKTR_MONITOR_TEST_LOG_DIR=str(daemon_logs.resolve()))
env["OMKTR_BINARY"] = str(Path("omktr-sanitized" if strict else "omktr").resolve())
env["OMKTR_MONITOR_CLIENT"] = str(Path(
    "out/capsule_monitor_client_sanitized" if strict else
    "out/capsule_monitor_client").resolve())
if strict:
    env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
if privileged:
    env["OMKTR_MONITOR_PRIVILEGED"] = "1"


def emit(text):
    print(text, end="", flush=True)
    with transcript.open("a", encoding="utf-8") as stream:
        stream.write(text)


def run(*command, env_override=None):
    emit("$ " + " ".join(command) + "\n")
    result = subprocess.run(command, capture_output=True, text=True,
                            env=env_override or env)
    emit(result.stdout)
    emit(result.stderr)
    emit(f"exit={result.returncode}\n")
    if result.returncode:
        raise SystemExit(result.returncode)


transcript.write_text("", encoding="utf-8")
emit(f"mode={mode}\nsource_revision={revision}\n"
     f"ASAN_OPTIONS={env.get('ASAN_OPTIONS', '<unset>')}\n"
     f"UBSAN_OPTIONS={env.get('UBSAN_OPTIONS', '<unset>')}\n"
     f"OMKTR_MONITOR_PRIVILEGED={env.get('OMKTR_MONITOR_PRIVILEGED', '0')}\n")
if not privileged:
    if strict:
        run("python3", "tools/gen_sanitizer_build.py")
        run("python3", "tools/gen_version.py", "out/sanitized/version_generated.cc")
        run("ninja", "-f", "build.sanitizer.ninja", "-j2", "omktr-sanitized")
        run("clang++", "-std=c++17", "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-stdlib=libc++", "-pthread",
            "-fuse-ld=lld", "-Wl,--gc-sections", "tests/capsule_monitor_client.cc",
            "out/sanitized/monitor.o", "out/sanitized/graph_optimization.o", "-o",
            env["OMKTR_MONITOR_CLIENT"])
    else:
        run("python3", "tools/gen_version.py", "out/version_generated.cc")
        run("ninja", "-f", "build.ninja", "-j2", "omktr")
        run("clang++", "-std=c++17", "-stdlib=libc++", "-pthread", "-flto=thin",
            "-fuse-ld=lld", "-Wl,--gc-sections", "tests/capsule_monitor_client.cc",
            "out/monitor.o", "out/graph_optimization.o", "-o",
            env["OMKTR_MONITOR_CLIENT"])
        format_env = dict(env, CLANG_FORMAT_FILES="src/monitor.cc src/monitor.h "
                                                  "tests/capsule_monitor_client.cc")
        run("sh", "clang-format-check", env_override=format_env)
run(env["OMKTR_BINARY"], "--version")
for path in ("src/monitor.cc", "src/monitor.h", "tests/capsule_monitor.py",
             "tests/capsule_monitor_client.cc", "tests/capsule_monitor_evidence.py",
             env["OMKTR_BINARY"], env["OMKTR_MONITOR_CLIENT"]):
    emit(f"sha256 {hashlib.sha256(Path(path).read_bytes()).hexdigest()} {path}\n")
run("python3", "tests/capsule_monitor.py")
if mode == "normal":
    run("python3", "tests/graph_optimizations.py", "-k", "monitor")
if mode == "privileged":
    run("python3", "tests/capsule_mount_probe.py")
logs = list(daemon_logs.glob("*.log"))
unexpected = [(str(p), p.read_text()) for p in logs if any(
    line != "monitor-diagnostics: clean shutdown" for line in p.read_text().splitlines())]
emit(f"daemon_logs={len(logs)} markers={sum(p.read_text().count('monitor-diagnostics: clean shutdown') for p in logs)} unexpected={unexpected!r}\n")
if unexpected:
    raise SystemExit(1)
if mode == "normal":
    archive = tarfile.open("w04c-source.tar")
    files = {m.name: archive.extractfile(m).read()
             for m in archive.getmembers() if m.isfile()}
    bad = [name for name, data in files.items() if not Path(name).is_file() or
           Path(name).read_bytes() != data]
    manifest = "".join(hashlib.sha256(data).hexdigest() + "  " + name + "\n"
                       for name, data in sorted(files.items()))
    (out / "source-manifest.sha256").write_text(manifest)
    emit(f"tracked_files={len(files)} mismatches={bad!r} manifest_sha256="
         f"{hashlib.sha256(manifest.encode()).hexdigest()}\n")
    if bad:
        raise SystemExit(1)
emit("evidence_status=pass\n")

#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Disposable external-project adapters for the local performance campaign.

The caller owns timing and qualification. These adapters never edit a shared
release tree or an individual private Openmktr cache. ``checkpoint``/``restore``
copy the complete valid workspace, retaining the same absolute working paths.
Variants run sequentially at one canonical active-jN directory; whole inactive
workspaces are parked by rename, preserving inodes and embedded source/prefix
paths. The coordinator must hold its exclusive workload lock while using them.
External GNU tools are prerequisites of these workloads, not of Openmktr.
"""

import hashlib
import importlib.util
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import sys
import tarfile
import tempfile
import threading
import time


HERE = Path(__file__).resolve().parent
SCENARIOS = ("clean", "cold-noop", "warm-noop", "source", "header",
             "multi-source", "missing", "configuration", "graph", "recursive",
             "relink", "repeated", "end-to-end")
PROJECTS = ("ffmpeg", "linux", "libreoffice", "gcc", "uboot", "buildroot")
PHASES = {"ffmpeg": 1, "linux": 1, "libreoffice": 2, "gcc": 3,
          "uboot": 4, "buildroot": 4, "synthetic": 0}


class AdapterBlocked(RuntimeError):
    """A prerequisite or required correctness proof is unavailable."""


def digest(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def inventory(root):
    """Content and symlink identity; never follow directory symlinks."""
    return {p.relative_to(root).as_posix():
            {"symlink": os.readlink(p)} if p.is_symlink() else {"sha256": digest(p)}
            for p in sorted(Path(root).rglob("*")) if p.is_symlink() or p.is_file()}


def contained(root, name):
    require_local_path(root)
    require_local_path(Path(root) / name)
    root = Path(root).resolve()
    path = root / name
    if not path.resolve().is_relative_to(root) or path.resolve() == root:
        raise ValueError(f"Path escapes owned workspace: {name}")
    return path


def require_local_path(path):
    # Deferred import keeps pure adapter fixtures independent of Linux mount
    # probes; real callers always require the campaign's fail-closed guard.
    from campaign_measure import require_local_path as guard
    return guard(path)


DEFAULT_PROBES = {
    "ffmpeg": dict(sources=["fftools/ffmpeg.c", "libavutil/adler32.c"],
                   headers=["libavutil/common.h"], objects=["fftools/ffmpeg.o", "libavutil/adler32.o"],
                   unrelated="libavutil/aes.o", graph="Makefile", artifacts=["ffmpeg", "ffprobe"]),
    "linux": dict(sources=["init/main.c", "kernel/fork.c"], headers=["init/do_mounts.h"],
                  objects=["init/main.o", "kernel/fork.o"], unrelated="kernel/panic.o",
                  graph="Makefile", artifacts=["vmlinux", "arch/x86/boot/bzImage"]),
    "libreoffice": dict(sources=["sal/osl/unx/file.cxx", "sal/osl/unx/thread.cxx"],
                        headers=["include/osl/file.hxx"],
                        objects=["workdir/CxxObject/sal/osl/unx/file.o", "workdir/CxxObject/sal/osl/unx/thread.o"],
                        unrelated="workdir/CxxObject/sal/osl/unx/time.o", graph="Makefile.gbuild",
                        artifacts=["instdir/program/soffice", "instdir/program/soffice.bin"]),
    "gcc": dict(sources=["gcc/toplev.cc", "gcc/tree.cc"], headers=["gcc/tree.h"],
                objects=["gcc/toplev.o", "gcc/tree.o"], unrelated="gcc/diagnostic.o",
                graph="Makefile.in", artifacts=["gcc/xgcc", "gcc/cc1", "gcc/cc1plus"]),
    "uboot": dict(sources=["common/main.c", "common/cli.c"], headers=["include/command.h"],
                  objects=["common/main.o", "common/cli.o"], unrelated="lib/crc32.o",
                  graph="Makefile", artifacts=["u-boot", "u-boot.bin"]),
    "buildroot": dict(sources=[], headers=[], objects=[], graph="Makefile",
                      artifacts=["images/bzImage", "images/rootfs.ext2"]),
    "synthetic": dict(sources=["first.txt", "second.txt"], headers=["shared.h"],
                      objects=["first.o", "second.o"], unrelated="unrelated.o",
                      graph="Makefile", artifacts=["result"]),
}


class Adapter:
    """Six pinned releases and a small deterministic harness fixture.

    ``config`` contains candidate/make executable paths, archives directory and
    optional cc/cxx, toolchain_dir, ninja_dir, projects[project] configuration.
    runner(argv, cwd, env, category) must raise on a failed command.
    """

    def __init__(self, project, config, root, runner):
        if project not in (*PROJECTS, "synthetic"):
            raise ValueError(f"Unknown campaign project: {project}")
        self.project, self.config = project, config
        require_local_path(root)
        self.root = Path(root).resolve()
        self.runner = runner
        self.options = config.get("projects", {}).get(project, {})
        self.probes = {**DEFAULT_PROBES[project], **self.options.get("probes", {})}
        releases = json.loads((HERE / "dependency-campaign.json").read_text())
        self.release = next((r for r in releases["components"] if r["id"] == project), None)

    def environment(self):
        # A curated environment makes container names and inherited shell state
        # irrelevant to resume and prevents secrets entering child environments.
        env = {key: os.environ[key] for key in (
            "PATH", "HOME", "USER", "LOGNAME", "SHELL", "TMPDIR", "LANG", "LD_LIBRARY_PATH")
            if key in os.environ}
        env.update(LC_ALL="C", TZ="UTC", CCACHE_DISABLE="1", SOURCE_DATE_EPOCH="1731888000",
                   KBUILD_BUILD_USER="openmktr", KBUILD_BUILD_HOST="benchmark",
                   KBUILD_BUILD_VERSION="1", KBUILD_BUILD_TIMESTAMP="2024-11-18T00:00:00Z",
                   CC=self.config.get("cc", "clang"), CXX=self.config.get("cxx", "clang++"))
        paths = [str(self.config[k]) for k in ("toolchain_dir", "ninja_dir") if self.config.get(k)]
        env["PATH"] = os.pathsep.join([*paths, env.get("PATH", os.defpath)])
        for overrides in (self.config.get("environment", {}), self.options.get("environment", {})):
            if any(key.startswith(("KATI_", "OMKTR_")) or key in (
                    "MAKE", "MAKEFLAGS", "MAKEOVERRIDES", "MFLAGS", "MAKELEVEL") for key in overrides):
                raise ValueError("Campaign environment cannot override Make/Openmktr execution controls")
            env.update(overrides)
        # These cannot be silently re-enabled by a project environment.
        env["CCACHE_DISABLE"] = "1"
        return env

    def _tool(self, variant):
        key = "make" if variant == "baseline" else "candidate"
        return str(self.config[key])

    def _run(self, state, command, category="preparation"):
        self._activate_state(state)
        result = self.runner(list(map(str, command)), state["cwd"], state["env"], category)
        if isinstance(result, dict) and result.get("status", result.get("exit_code", 0)):
            raise RuntimeError(f"{self.project} command failed: {command}")
        return result

    def _remove(self, path):
        require_local_path(self.root)
        path = contained(self.root, Path(path).relative_to(self.root))
        if path.is_symlink():
            raise ValueError(f"Refusing recursive removal of symlink: {path}")
        if path.exists():
            shutil.rmtree(path)

    def _owner(self, work, jobs):
        require_local_path(work)
        require_local_path(work / "campaign-owner.json")
        owner = json.loads((work / "campaign-owner.json").read_text())
        if (owner.get("project"), owner.get("release"), owner.get("jobs"), owner.get("layout")) != (
                self.project, self.release, jobs, "sequential-canonical-v1") or owner.get("variant") not in ("baseline", "candidate"):
            raise AdapterBlocked("Workspace owner identity/layout differs; preserve legacy cohorts")
        return owner

    def _write_owner(self, work, variant, jobs):
        temporary = work / "campaign-owner.tmp"
        temporary.write_text(json.dumps(dict(project=self.project, release=self.release,
                                             variant=variant, jobs=jobs, layout="sequential-canonical-v1"),
                                        sort_keys=True, indent=2) + "\n")
        temporary.replace(work / "campaign-owner.json")

    def _recover_activation(self, jobs):
        marker = contained(self.root, f"activation-j{jobs}.json")
        if not marker.exists():
            return
        transaction = json.loads(marker.read_text())
        previous, requested = transaction.get("from"), transaction.get("to")
        if previous not in ("baseline", "candidate") or requested not in ("baseline", "candidate") or previous == requested:
            raise AdapterBlocked("Invalid workspace activation transaction")
        active = contained(self.root, f"active-j{jobs}")
        parked = contained(self.root, f"{previous}-j{jobs}")
        if active.exists():
            if not (active / "campaign-owner.json").exists() and not any(active.iterdir()):
                active.rmdir()
            else:
                owner = self._owner(active, jobs)
                if owner["variant"] not in (previous, requested):
                    raise AdapterBlocked("Ambiguous interrupted workspace activation")
                if owner["variant"] == previous and parked.exists():
                    raise AdapterBlocked("Interrupted activation has duplicate previous workspaces")
                if owner["variant"] == requested and contained(self.root, f"{requested}-j{jobs}").exists():
                    raise AdapterBlocked("Interrupted activation has duplicate requested workspaces")
                marker.unlink()
                return
        if not parked.exists() or self._owner(parked, jobs)["variant"] != previous:
            raise AdapterBlocked("Interrupted activation has no intact previous workspace")
        parked.rename(active)
        marker.unlink()

    def _activate(self, variant, jobs, create=False):
        if variant not in ("baseline", "candidate") or isinstance(jobs, bool) or not isinstance(jobs, int) or jobs < 1:
            raise ValueError("Expected baseline/candidate and positive jobs")
        require_local_path(self.root)
        self.root.mkdir(parents=True, exist_ok=True)
        self._recover_activation(jobs)
        active = contained(self.root, f"active-j{jobs}")
        requested = contained(self.root, f"{variant}-j{jobs}")
        current = self._owner(active, jobs)["variant"] if active.exists() else None
        if create and (requested.exists() or current == variant):
            raise AdapterBlocked(f"Workspace already exists; load its recorded checkpoint: {variant}-j{jobs}")
        if not create and current == variant:
            if requested.exists():
                raise AdapterBlocked("Both active and parked copies exist for the same variant")
            return active
        if not create and not requested.exists():
            raise AdapterBlocked(f"No recorded {variant} workspace at {requested}")
        if requested.exists() and self._owner(requested, jobs)["variant"] != variant:
            raise AdapterBlocked("Parked workspace identity differs")
        marker = None
        if current is not None:
            parked = contained(self.root, f"{current}-j{jobs}")
            if parked.exists():
                raise AdapterBlocked("Both active and parked copies exist for the same variant")
            marker = contained(self.root, f"activation-j{jobs}.json")
            temporary = marker.with_suffix(".tmp")
            temporary.write_text(json.dumps({"from": current, "to": variant}) + "\n")
            temporary.replace(marker)
            active.rename(parked)
        if requested.exists():
            requested.rename(active)
        else:
            active.mkdir()
            self._write_owner(active, variant, jobs)
        if marker:
            marker.unlink()
        return active

    def _activate_state(self, state):
        if state.get("layout") == "sequential-canonical-v1":
            # Workspace ownership remains fixed while an oracle temporarily
            # selects GNU execution inside a candidate-owned active workspace.
            work = self._activate(state.get("owner_variant", state["variant"]), state["jobs"])
            if work != state["work"]:
                raise AdapterBlocked("State does not point at its canonical active workspace")

    def prepare(self, variant, jobs):
        if variant not in ("baseline", "candidate") or isinstance(jobs, bool) or jobs < 1:
            raise ValueError("Expected baseline/candidate and positive jobs")
        work = self._activate(variant, jobs, create=True)
        state = dict(work=work, source=work / "source", build=work / "build",
                     cwd=work / "build", env=self.environment(), variant=variant,
                     jobs=jobs, pending=[], scenario="clean", layout="sequential-canonical-v1",
                     owner_variant=variant)
        try:
            if self.project == "synthetic":
                state["source"].mkdir()
                self._synthetic_source(state["source"])
            else:
                require_local_path(self.config["archives"])
                archive = Path(self.config["archives"]) / self.release["archive"]
                require_local_path(archive)
                if not archive.is_file():
                    raise AdapterBlocked(f"Missing pinned archive: {archive}")
                if digest(archive) != self.release["sha256"]:
                    raise AdapterBlocked(f"Pinned archive SHA-256 mismatch: {archive}")
                extracted = work / "extracted"
                extracted.mkdir()
                with tarfile.open(archive) as stream:
                    stream.extractall(extracted, filter="data")
                entries = list(extracted.iterdir())
                if len(entries) != 1 or not entries[0].is_dir():
                    raise AdapterBlocked("Release archive must have one top-level directory")
                entries[0].rename(state["source"])
                extracted.rmdir()
            state["pristine_source"] = inventory(state["source"])
            state["build"].mkdir()
            for command in self.preparation_commands(state):
                self._run(state, command)
            if self.project == "libreoffice":
                self._lo_bootstrap(state)
            state["configured_source"] = inventory(state["source"])
            self._save_state(state)
            return state
        except Exception:
            # Retain partial work and commands for diagnosis rather than retrying
            # a different release or patching sources to obtain a pass.
            raise

    def _save_state(self, state):
        data = {key: value for key, value in state.items() if key not in (
            "work", "source", "build", "cwd", "checkpoint", "env", "pending")}
        # Retain identity without writing inherited credentials to evidence.
        data["environment_sha256"] = hashlib.sha256(json.dumps(
            state["env"], sort_keys=True).encode()).hexdigest()
        path = state["work"] / "adapter-state.json"
        temporary = path.with_suffix(".tmp")
        temporary.write_text(json.dumps(data, sort_keys=True, indent=2) + "\n")
        temporary.replace(path)

    def load(self, variant, jobs):
        """Load identity-checked paths; always restore before timing on resume."""
        work = self._activate(variant, jobs)
        require_local_path(work)
        self._recover_oracle(work)
        owner = self._owner(work, jobs)
        if (owner["project"], owner["release"], owner["variant"], owner["jobs"]) != (
                self.project, self.release, variant, jobs):
            raise AdapterBlocked("Recorded adapter workspace identity changed")
        require_local_path(work / "adapter-state.json")
        saved = json.loads((work / "adapter-state.json").read_text())
        environment = self.environment()
        if self.project == "libreoffice":
            environment.update(SRCDIR=str(work / "source"), BUILDDIR=str(work / "build"),
                               WORKDIR=str(work / "build" / "workdir"))
        environment_sha = hashlib.sha256(json.dumps(environment, sort_keys=True).encode()).hexdigest()
        if saved.pop("environment_sha256") != environment_sha:
            raise AdapterBlocked("Recorded adapter environment changed")
        state = {**saved, "work": work, "source": work / "source", "build": work / "build",
                 "cwd": work / "build", "checkpoint": work / "checkpoint", "pending": [],
                 "env": environment}
        marker = self._checkpoint_marker(state)
        state["checkpoint_artifacts"] = marker["artifacts"]
        return state

    def _checkpoint_marker(self, state):
        checkpoint = state.get("checkpoint", state["work"] / "checkpoint")
        require_local_path(checkpoint)
        marker_path = checkpoint / "complete.json"
        require_local_path(marker_path)
        if not marker_path.is_file():
            raise AdapterBlocked("No completed checkpoint; partial setup cannot be resumed")
        marker = json.loads(marker_path.read_text())
        if (marker.get("status"), marker.get("project"), marker.get("release"), marker.get("jobs"),
                marker.get("owner_variant")) != ("complete", self.project, self.release, state["jobs"],
                                                state.get("owner_variant", state["variant"])):
            raise AdapterBlocked("Checkpoint owner/release identity differs")
        for name in ("source", "build"):
            require_local_path(checkpoint / name)
            if not (checkpoint / name).is_dir():
                raise AdapterBlocked("Completed checkpoint is missing a whole workspace tree")
        if not isinstance(marker.get("artifacts"), dict) or not marker["artifacts"]:
            raise AdapterBlocked("Completed checkpoint has no verified artifact identities")
        return marker

    def capabilities(self):
        """Enumerate evidence requirements without calling an unrun check a pass."""
        blockers = []
        if self.project in ("linux", "uboot", "buildroot"):
            blockers.append("boot verification must be collected")
        if self.project == "libreoffice":
            blockers.append("Writer/Calc/Impress verification must be collected")
        if self.project == "gcc":
            blockers.append("all three stages, stage comparison, per-stage timing and final C/C++ smoke must be collected")
        if self.project == "buildroot":
            blockers.append("selected Linux package transition and rebuilt-target evidence must be collected")
        if self.project != "synthetic":
            blockers.append("clean mutated GNU oracle comparison must be collected")
        return {"project": self.project, "phase": PHASES[self.project],
                "scenarios": list(SCENARIOS), "qualification_blockers": blockers,
                "inapplicable": {"recursive": "Selected FFmpeg all target uses one included Make graph, without recursive Make invocations"}
                if self.project == "ffmpeg" else {}}

    @contextmanager
    def observe(self, state, scenario):
        """Sample GCC's real stage_current transitions during an invocation.

        Wrap the actual command loop, including the initial seed. These are
        sampled stage-active intervals, not invented compiler-only CPU timings.
        Official clean/bootstrap runs must observe all three stages.
        """
        self._activate_state(state)
        if self.project != "gcc":
            yield
            return
        # This invocation must never inherit a previous invocation's timing.
        # A complete checkpoint has a separate, explicitly retained seed proof.
        state.pop("stage_timing_receipt", None)
        state.pop("stage_observation", None)
        state.pop("gcc_last_verification", None)
        observations, done = [], threading.Event()
        clock = lambda: time.clock_gettime_ns(getattr(time, "CLOCK_MONOTONIC_RAW", time.CLOCK_MONOTONIC))
        started = clock()

        def sample():
            try:
                stage = (state["build"] / "stage_current").read_text().strip()
            except OSError:
                return
            if stage in ("stage1", "stage2", "stage3") and (not observations or observations[-1]["stage"] != stage):
                observations.append({"stage": stage, "monotonic_raw_ns": clock()})

        def collect():
            while not done.wait(0.1):
                sample()
        sample()
        thread = threading.Thread(target=collect, daemon=True)
        thread.start()
        completed = False
        try:
            yield
            completed = True
        finally:
            sample()
            finished = clock()
            done.set()
            thread.join()
            intervals = [{"stage": observation["stage"],
                          "seconds": ((observations[index + 1]["monotonic_raw_ns"]
                                       if index + 1 < len(observations) else finished)
                                      - observation["monotonic_raw_ns"]) / 1e9}
                         for index, observation in enumerate(observations)]
            receipt = dict(kind="gcc-sampled-stage-timing", method="stage_current polling",
                           sample_interval_seconds=0.1, scenario=scenario,
                           completed=completed, total_observed_seconds=(finished-started)/1e9,
                           unassigned_setup_seconds=((observations[0]["monotonic_raw_ns"] if observations else finished)-started)/1e9,
                           observations=observations, stage_intervals=intervals,
                           all_three_stages_observed={x["stage"] for x in observations} == {"stage1", "stage2", "stage3"})
            position = 0
            for observation in observations:
                if position < 3 and observation["stage"] == ("stage1", "stage2", "stage3")[position]:
                    position += 1
            receipt["ordered_three_stages_observed"] = position == 3
            state["stage_observation"] = receipt
            if completed and receipt["ordered_three_stages_observed"]:
                state["stage_timing_receipt"] = receipt

    @staticmethod
    def _gcc_file(path):
        """Retain bytes/metadata without following an unexpected link."""
        try:
            info = path.lstat()
        except FileNotFoundError:
            return None
        result = {name: getattr(info, "st_" + name) for name in
                  ("mode", "uid", "gid", "dev", "ino", "nlink", "size", "mtime_ns", "ctime_ns")}
        if stat.S_ISREG(info.st_mode):
            result.update(kind="regular", sha256=digest(path))
        elif stat.S_ISLNK(info.st_mode):
            result.update(kind="symlink", target=os.readlink(path))
        else:
            result["kind"] = "other"
        return result

    def _gcc_layout(self, build):
        result = {name: self._gcc_file(build / name) for name in
                  ("stage_current", "stage_last", "stage_final", "compare", ".bad_compare")}
        result["directories"] = {}
        for name in ("gcc", "prev-gcc", "stage1-gcc", "stage2-gcc", "stage3-gcc"):
            directory = build / name
            if directory.is_symlink() or not directory.is_dir():
                result["directories"][name] = {"absent_or_link": self._gcc_file(directory)}
                continue
            result["directories"][name] = {
                "compilers": {file: self._gcc_file(directory / file)
                              for file in ("xgcc", "xg++", "cc1", "cc1plus")},
                "objects": {file.relative_to(directory).as_posix(): self._gcc_file(file)
                            for file in sorted(directory.rglob("*.o"))}}
        # The pinned upstream loop walks ALL stage3-* modules, not just GCC.
        # Missing stage2 counterparts are legitimate explicit skips there.
        result["comparison_objects"] = {}
        result["nonregular_staged_roots"] = []
        for directory in sorted(build.glob("stage3-*")):
            if directory.is_symlink():
                result["nonregular_staged_roots"].append(directory.name)
            elif directory.is_dir():
                for file in sorted(directory.rglob("*.o")):
                    name = file.relative_to(build).as_posix()
                    result["comparison_objects"][name] = {
                        "stage3": self._gcc_file(file),
                        "stage2": self._gcc_file(build / ("stage2-" + name[len("stage3-"):]))}
        return result

    def _gcc_owned_build(self, state):
        # Verify ownership before any operation that could activate/park a
        # workspace. The coordinator has already selected the active variant.
        work = self.root / f"active-j{state['jobs']}"
        if (state.get("layout") != "sequential-canonical-v1" or state["work"] != work
                or work.is_symlink() or state["build"] != work / "build"
                or state["cwd"] != work / "build" or (work / "build").is_symlink()):
            raise AdapterBlocked("GCC comparison requires the owned canonical build workspace")
        owner = self._owner(work, state["jobs"])
        if owner["variant"] != state.get("owner_variant", state["variant"]):
            raise AdapterBlocked("GCC comparison workspace owner differs")
        if (os.path.lexists(self.root / f"activation-j{state['jobs']}.json")
                or os.path.lexists(work / "oracle-transaction.json")):
            raise AdapterBlocked("GCC verification refuses an unfinished workspace transaction")
        build = contained(work, "build")
        if not build.is_dir():
            raise AdapterBlocked("GCC comparison build directory is absent")
        return build

    def _gcc_comparison(self, state):
        """Force ONLY the ordinary upstream comparison, outside sample timing.

        GCC's compare is a stamp target, not phony. Park an owned regular stamp
        in a new evidence directory; never restore an old successful stamp.
        Capture failure state BEFORE any explicit upstream layout restoration.
        """
        build = self._gcc_owned_build(state)
        evidence = contained(state["work"], "gcc-verifications")
        if evidence.is_symlink():
            raise AdapterBlocked("GCC verification evidence directory is a link")
        evidence.mkdir(exist_ok=True)
        attempt = Path(tempfile.mkdtemp(prefix="compare-", dir=evidence))

        def retain(name, value):
            with (attempt / (name + ".json")).open("x") as stream:
                json.dump(value, stream, sort_keys=True, indent=2)
                stream.write("\n")
            for marker in ("stage_current", "stage_last", "stage_final", "compare", ".bad_compare"):
                path = build / marker
                info = self._gcc_file(path)
                if info and info["kind"] == "regular":
                    shutil.copy2(path, attempt / (name + "-" + marker))

        def command_evidence(record, name):
            if not isinstance(record, dict):
                return record
            value = dict(record)
            if record.get("log"):
                log = Path(record["log"])
                info = self._gcc_file(log)
                if not info or info["kind"] != "regular":
                    raise AdapterBlocked("GCC command log is not a retained regular file")
                shutil.copy2(log, attempt / (name + ".log"))
                value["retained_log_sha256"] = info["sha256"]
            return value

        tool = self._tool(state["variant"])
        prefix = [tool] if state["variant"] == "baseline" else [
            tool, "build", "--graph_optimizations=aggressive", "--ninja_dir=" + str(attempt / "ninja")]
        before = self._gcc_layout(build)
        retain("before", dict(layout=before, seed_proof=state.get("gcc_seed_bootstrap")))
        comparison = None
        captured = False
        try:
            # A completed non-lean bootstrap leaves stage3 active. Refuse an
            # unowned or partial layout instead of guessing directory moves.
            if any(not before[name] or before[name]["kind"] != "regular"
                   for name in ("stage_current", "stage_last", "stage_final")):
                raise AdapterBlocked("GCC stage marker is missing or nonregular")
            if (build / "stage_current").read_text().strip() != "stage3":
                raise AdapterBlocked("GCC final active stage is not stage3")
            for name in ("gcc", "prev-gcc", "stage1-gcc"):
                if (build / name).is_symlink() or not (build / name).is_dir():
                    raise AdapterBlocked("GCC active compiler layout is incomplete")
            if any(os.path.lexists(build / name) for name in ("stage2-gcc", "stage3-gcc", ".bad_compare")):
                raise AdapterBlocked("GCC comparison refuses ambiguous or previously failed layout")
            if any(item["kind"] != "regular" for name in ("gcc", "prev-gcc", "stage1-gcc")
                   for item in before["directories"][name]["objects"].values()):
                raise AdapterBlocked("GCC object provenance contains a nonregular file")
            stamp = before["compare"]
            if stamp is not None:
                if (stamp["kind"] != "regular" or stamp["nlink"] != 1
                        or stamp["uid"] != build.stat().st_uid):
                    raise AdapterBlocked("GCC compare stamp is not an exclusively owned regular file")
                if (build / "compare").read_bytes() != b"timestamp\n":
                    raise AdapterBlocked("GCC compare stamp is not the pinned upstream marker")
                if self._gcc_file(build / "compare") != stamp:
                    raise AdapterBlocked("GCC compare stamp changed before transition")
                (build / "compare").rename(attempt / "compare-before")
            if os.path.lexists(build / "compare"):
                raise AdapterBlocked("GCC compare stamp did not become absent")
            comparison = self._run(state, [*prefix, f"-j{state['jobs']}", "compare"], "verification-gcc-stage-compare")
            after = self._gcc_layout(build)
            retain("after-comparison", dict(layout=after, command=command_evidence(comparison, "comparison")))
            captured = True
            if (not isinstance(comparison, dict) or not comparison.get("id")
                    or not comparison.get("log") or comparison.get("status") != 0):
                raise AdapterBlocked("GCC comparison has no successful command identity")
            if not after["compare"] or after["compare"]["kind"] != "regular" or after[".bad_compare"]:
                raise AdapterBlocked("GCC comparison did not publish a fresh successful stamp")
            if (build / "compare").read_bytes() != b"timestamp\n":
                raise AdapterBlocked("GCC comparison stamp is not the ordinary upstream output")
            if after["stage_current"] or any(os.path.lexists(build / name) for name in ("gcc", "prev-gcc")):
                raise AdapterBlocked("GCC comparison did not complete ordinary stage parking")
            for parked, active in (("stage1-gcc", "stage1-gcc"), ("stage2-gcc", "prev-gcc"), ("stage3-gcc", "gcc")):
                if after["directories"][parked] != before["directories"][active]:
                    raise AdapterBlocked("GCC comparison changed compiler/object provenance")
            stages = {}
            for stage in ("stage1", "stage2", "stage3"):
                value = after["directories"][stage + "-gcc"]
                if (not value.get("objects") or any(not value.get("compilers", {}).get(name)
                        or value["compilers"][name]["kind"] != "regular"
                        for name in ("xgcc", "xg++", "cc1", "cc1plus"))):
                    raise AdapterBlocked(f"GCC {stage} compiler/object evidence is incomplete")
                stages[stage] = dict(objects=len(value["objects"]),
                                     **{name + "_sha256": item["sha256"] for name, item in value["compilers"].items()})
            second = after["directories"]["stage2-gcc"]["objects"]
            third = after["directories"]["stage3-gcc"]["objects"]
            pairs = sorted(second.keys() & third.keys())
            required = [Path(name).relative_to("gcc").as_posix() for name in self.probes["objects"]]
            if not pairs or not set(required).issubset(pairs) or any(
                    second[name]["kind"] != "regular" or third[name]["kind"] != "regular" for name in pairs):
                raise AdapterBlocked("GCC stage2/stage3 corresponding object comparison evidence is incomplete")
            all_pairs = [name for name, value in after["comparison_objects"].items() if value["stage2"]]
            if after["nonregular_staged_roots"] or not all_pairs or any(
                    value[stage]["kind"] != "regular"
                    for name, value in after["comparison_objects"].items() if value["stage2"]
                    for stage in ("stage2", "stage3")):
                raise AdapterBlocked("GCC full comparison-object provenance is nonregular or empty")
            retain("comparison-objects", dict(paired_gcc_objects=pairs,
                   stage2_only=sorted(second.keys() - third.keys()), stage3_only=sorted(third.keys() - second.keys()),
                   all_upstream_paired_objects=all_pairs,
                   upstream_missing_stage2_skips=[name for name, value in after["comparison_objects"].items()
                                                if value["stage2"] is None],
                   method="Ordinary upstream compare/debug comparison; hashes retain provenance, not raw-byte equality"))
            return stages, comparison, attempt
        except BaseException as error:
            captured = False
            state.pop("gcc_seed_bootstrap", None)
            state.pop("gcc_last_verification", None)
            state.pop("stage_timing_receipt", None)
            try:
                retain("failure-before-restoration", dict(error=str(error), layout=self._gcc_layout(build),
                       command=command_evidence(getattr(error, "record", comparison), "failed-comparison")))
            finally:
                self._save_state(state)
            raise
        finally:
            # Restore only a successfully compared/proven configuration.
            # Any failure leaves its actual layout intact for investigation;
            # a partially failed stage-end must not be guessed back into place.
            if captured:
                current = build / "stage_current"
                if (not os.path.lexists(current) and not os.path.lexists(build / "gcc")
                        and not os.path.lexists(build / "prev-gcc")
                        and all((build / name).is_dir() and not (build / name).is_symlink()
                                for name in ("stage2-gcc", "stage3-gcc"))):
                    try:
                        restore = self._run(state, [*prefix, f"-j{state['jobs']}", "stage3-start"], "verification-gcc-stage-restore")
                    except BaseException as error:
                        retain("restoration-failure", dict(error=str(error), layout=self._gcc_layout(build),
                               command=command_evidence(getattr(error, "record", None), "restoration-failure")))
                        raise
                    restored = self._gcc_layout(build)
                    retain("restoration", dict(command=command_evidence(restore, "restoration"), layout=restored))
                    if (not isinstance(restore, dict) or restore.get("status") != 0
                            or not restore.get("id") or not restore.get("log")):
                        raise AdapterBlocked("GCC restoration has no successful command identity")
                    if (any(not restored[name] or restored[name]["kind"] != "regular"
                            or (build / name).read_text().strip() != "stage3"
                            for name in ("stage_current", "stage_last", "stage_final"))
                            or any(os.path.lexists(build / name) for name in ("stage2-gcc", "stage3-gcc"))):
                        raise AdapterBlocked("GCC stage restoration did not restore the final active stage3 layout")
                    for active, parked in (("gcc", "stage3-gcc"), ("prev-gcc", "stage2-gcc"), ("stage1-gcc", "stage1-gcc")):
                        if restored["directories"][active] != after["directories"][parked]:
                            raise AdapterBlocked("GCC stage restoration changed compiler/object provenance")

    def gcc_bootstrap_verify(self, state, scenario=None):
        if scenario is None:
            scenario = state.get("scenario", "clean")
        build = state["build"]
        self._gcc_owned_build(state)
        try:
            for marker in ("stage1-lean", "stage2-lean", "stage3-lean"):
                if (build / marker).exists():
                    raise RuntimeError("GCC bootstrap verification refuses deleted/lean stages")
            final = build / "stage_final"
            if final.is_symlink() or not final.is_file() or final.read_text().strip() != "stage3":
                raise AdapterBlocked("GCC stage_final does not identify a complete three-stage bootstrap")
            receipt = self._gcc_bootstrap_verify(state, scenario)
            state["gcc_last_verification"] = receipt["verification_evidence"]
            return receipt
        except BaseException as error:
            # This is additional post-restoration/full-verifier evidence. A
            # failed comparison's original layout is retained separately by
            # _gcc_comparison BEFORE its explicit restoration transition.
            seed = state.pop("gcc_seed_bootstrap", None)
            state.pop("gcc_last_verification", None)
            state.pop("stage_timing_receipt", None)
            self._save_state(state)
            root = contained(state["work"], "gcc-verifications")
            if root.is_symlink():
                raise AdapterBlocked("GCC verification evidence directory is a link") from error
            root.mkdir(exist_ok=True)
            attempt = Path(tempfile.mkdtemp(prefix="bootstrap-failure-", dir=root))
            with (attempt / "failure.json").open("x") as stream:
                json.dump(dict(error=str(error), layout=self._gcc_layout(build),
                               seed_proof=seed,
                               current_observation=state.get("stage_observation")), stream,
                          sort_keys=True, indent=2)
            raise

    def _gcc_verified_receipt(self, state, evidence):
        root = contained(state["work"], "gcc-verifications")
        path = Path(evidence.get("path", ""))
        if (not path.is_absolute() or not path.is_relative_to(root) or path.resolve() != path
                or path.name != "verified-bootstrap.json" or path.parent.parent != root
                or not path.parent.name.startswith("compare-") or not path.is_file()
                or path.is_symlink() or digest(path) != evidence.get("sha256")):
            raise AdapterBlocked("GCC complete bootstrap receipt is not bound to owned verification evidence")
        receipt = json.loads(path.read_text())
        timing = receipt.get("stage_timing") or {}
        if (receipt.get("kind") != "gcc-three-stage-bootstrap" or receipt.get("passed") is not True
                or receipt.get("stage_timing_scope") != "current_complete_bootstrap"
                or receipt.get("scenario") not in ("clean", "end-to-end")
                or timing.get("completed") is not True or timing.get("ordered_three_stages_observed") is not True):
            raise AdapterBlocked("GCC receipt is not a complete current bootstrap verification")
        self._gcc_restored_evidence(path, receipt)
        return receipt

    @staticmethod
    def _gcc_restored_evidence(receipt_path, receipt):
        reference = receipt.get("restored_layout_evidence") or {}
        path = Path(reference.get("path", ""))
        if (path != receipt_path.parent / "restoration.json" or path.resolve() != path
                or not path.is_file() or path.is_symlink() or digest(path) != reference.get("sha256")):
            raise AdapterBlocked("GCC seed restored-layout evidence is unbound")
        restored = json.loads(path.read_text())
        command = restored.get("command") or {}
        if command.get("status") != 0 or not command.get("id"):
            raise AdapterBlocked("GCC restored-layout evidence has no successful command")
        return restored["layout"]

    def _gcc_bootstrap_verify(self, state, scenario):
        build = state["build"]
        timing = state.get("stage_timing_receipt")
        current = (timing and timing == state.get("stage_observation")
                   and timing.get("completed") is True
                   and timing.get("ordered_three_stages_observed") is True
                   and timing.get("scenario") == scenario)
        if scenario in ("clean", "end-to-end") and not current:
            raise AdapterBlocked("GCC clean/end-to-end requires current complete ordered three-stage observation")
        if not current:
            seed = state.get("gcc_seed_bootstrap") or {}
            evidence = seed.get("verification") or {}
            timing = seed.get("stage_timing")
            if not timing:
                raise AdapterBlocked("GCC invocation has no retained complete seed bootstrap proof")
            verified = self._gcc_verified_receipt(state, evidence)
            if timing != verified["stage_timing"]:
                raise AdapterBlocked("GCC retained seed timing differs from verified bootstrap receipt")
        stages, comparison, attempt = self._gcc_comparison(state)
        if any(digest(build / "gcc" / compiler) != stages["stage3"][compiler + "_sha256"]
               for compiler in ("xgcc", "xg++", "cc1", "cc1plus")):
            raise RuntimeError("GCC final active compiler does not match the verified third stage")
        smoke = state["work"] / "gcc-smoke"
        smoke.mkdir(exist_ok=True)
        (smoke / "check.c").write_text("int main(void) { volatile int x=40; return x+2 != 42; }\n")
        (smoke / "check.cc").write_text(
            "template<int N> struct V { static constexpr int value=N; };\n"
            "int main() { auto f=[](int n) { return n+V<2>::value; }; return f(40)!=42; }\n")
        libraries = sorted(build.glob("*/libstdc++-v3/src/.libs"))
        if len(libraries) != 1:
            raise AdapterBlocked("GCC final target libstdc++ output directory is missing or ambiguous")
        for extension, driver in (("c", "xgcc"), ("cc", "xg++")):
            executable = smoke / ("check-" + extension)
            compiler = build / "gcc" / driver
            if not compiler.is_file():
                raise AdapterBlocked(f"GCC final compiler driver missing: {driver}")
            command = [str(compiler), "-B" + str(build / "gcc") + "/", "-O2",
                       str(smoke / ("check." + extension)), "-o", str(executable)]
            if extension == "cc":
                command += ["-L" + str(libraries[0]), "-Wl,-rpath," + str(libraries[0])]
            self._bounded_run(state, command, 120, "verification-gcc-smoke")
            self._bounded_run(state, [str(executable)], 20, "verification-gcc-smoke")
        receipt = dict(kind="gcc-three-stage-bootstrap", passed=True, stages=stages,
                       comparison_command_id=comparison["id"], scenario=scenario,
                       smoke_languages=["c", "c++"],
                       stage_timing=timing,
                       stage_timing_scope="current_complete_bootstrap" if current else "retained_complete_seed")
        receipt["restored_layout_evidence"] = {
            "path": str(attempt / "restoration.json"), "sha256": digest(attempt / "restoration.json")}
        evidence = attempt / "verified-bootstrap.json"
        with evidence.open("x") as stream:
            json.dump(receipt, stream, sort_keys=True, indent=2)
            stream.write("\n")
        receipt["verification_evidence"] = {"path": str(evidence), "sha256": digest(evidence)}
        return receipt

    def gcc_stabilization_verify(self, state, before):
        """Read-only readiness between untimed bootstrap and timed mutation.

        Forced compare, stage moves and smokes belong to seed validation or
        POST-sample verification. Even an isolated verification graph would
        otherwise perturb upstream stage marker/directory inputs before timing.
        """
        build = self._gcc_owned_build(state)
        seed = state.get("gcc_seed_bootstrap") or {}
        verified = self._gcc_verified_receipt(state, seed.get("verification") or {})
        if seed.get("stage_timing") != verified["stage_timing"]:
            raise AdapterBlocked("GCC retained seed timing differs from verified bootstrap receipt")
        expected = self._gcc_restored_evidence(Path(seed["verification"]["path"]), verified)
        current = self._gcc_layout(build)
        if (any(not current[name] or current[name]["kind"] != "regular"
                or (build / name).read_text().strip() != "stage3"
                for name in ("stage_current", "stage_last", "stage_final"))
                or not current["compare"] or current["compare"]["kind"] != "regular"
                or (build / "compare").read_bytes() != b"timestamp\n"
                or current[".bad_compare"] or any(os.path.lexists(build / name) for name in ("stage2-gcc", "stage3-gcc"))):
            raise AdapterBlocked("GCC stabilization is not the proven final active stage3 layout")

        def logical(layout):
            # Whole checkpoint copying deliberately changes inode/ctime.
            # Bytes, size, mode and mtime remain required, for every recorded
            # stage compiler/object; do not forge physical identity parity.
            result = {}
            for directory in ("gcc", "prev-gcc", "stage1-gcc"):
                value = layout["directories"][directory]
                result[directory] = {kind: {name: {key: item[key] for key in ("kind", "sha256", "size", "mode", "mtime_ns")}
                                           for name, item in value[kind].items()}
                                     for kind in ("compilers", "objects")}
            return result

        if logical(current) != logical(expected) or self.snapshot(state) != before:
            raise AdapterBlocked("GCC stabilization changed proven stage/compiler objects")
        source_sha = hashlib.sha256(json.dumps(inventory(state["source"]), sort_keys=True).encode()).hexdigest()
        if (source_sha != seed.get("source_inventory_sha256")
                or self.configuration(state) != seed.get("configuration")
                or self.artifacts(state) != seed.get("artifacts")):
            raise AdapterBlocked("GCC stabilization changed complete checkpoint source/configuration/artifacts")
        return dict(kind="gcc-read-only-stabilization", passed=True,
                    seed_verification=seed["verification"], seed_stage_timing_scope="retained_complete_seed",
                    objects=len(before), source_inventory_sha256=source_sha,
                    commands_executed=0, stage_marker_or_graph_writes=0)

    def preparation_commands(self, state, changed=False):
        source, build, env = state["source"], state["build"], state["env"]
        jobs = state["jobs"]
        tool = self._tool(state["variant"])
        if self.project == "ffmpeg":
            command = [str(source / "configure"), f"--cc={env['CC']}", f"--cxx={env['CXX']}",
                       f"--ld={env['CC']}", "--disable-autodetect", "--disable-doc", "--disable-debug"]
            return [command + (["--extra-cflags=-DOMKTR_CAMPAIGN_CONFIGURATION=1"] if changed else [])]
        if self.project in ("linux", "uboot"):
            args = self._common(state)
            if changed:
                # Supported Kconfig input, followed by normal olddefconfig.
                (build / ".config").write_text((build / ".config").read_text() +
                                               '\nCONFIG_LOCALVERSION="-campaign"\n')
                return [[tool, *args, "olddefconfig"]]
            return [[tool, *args, "defconfig" if self.project == "linux" else "qemu_arm64_defconfig"]]
        if self.project == "gcc":
            command = [str(source / "configure"), f"--prefix={state['work'] / 'install'}",
                       "--enable-bootstrap", "--enable-languages=c,c++", "--disable-multilib",
                       "--disable-nls", "--disable-werror"]
            return [command + (["--with-pkgversion=OpenmktrCampaign"] if changed else [])]
        if self.project == "libreoffice":
            recorded = json.loads((HERE / "libreoffice-benchmark-results.json").read_text())
            options = [option for option in recorded["configure_options"]
                       if not option.startswith(("--with-parallelism=", "--with-external-tar="))]
            downloads = self.options.get("downloads")
            if not downloads:
                raise AdapterBlocked("LibreOffice requires a verified prefetched projects.libreoffice.downloads directory")
            require_local_path(downloads)
            options += [f"--with-parallelism={jobs}", f"--with-external-tar={downloads}"]
            if changed:
                options = [x for x in options if not x.startswith("--with-vendor=")]
                options.append("--with-vendor=OpenmktrCampaignChanged")
            return [[str(source / "configure"), *options]]
        if self.project == "buildroot":
            if changed:
                path = build / ".config"
                text = path.read_text()
                text = re.sub(r'^BR2_TARGET_GENERIC_HOSTNAME=.*$', 'BR2_TARGET_GENERIC_HOSTNAME="campaign"', text, flags=re.M)
                if 'BR2_TARGET_GENERIC_HOSTNAME="campaign"' not in text:
                    text += '\nBR2_TARGET_GENERIC_HOSTNAME="campaign"\n'
                path.write_text(text)
                return [[tool, *self._common(state), "olddefconfig"]]
            return [[tool, *self._common(state), "qemu_x86_64_defconfig"]]
        return []

    def _lo_bootstrap(self, state, category="preparation"):
        self._lo_context(state)
        self._run(state, self._lo_bootstrap_command(state), category)

    def _lo_context(self, state):
        language_file = state["build"] / "config_host_lang.mk"
        match = re.search(r"^ALL_LANGS=(.*)$", language_file.read_text(), re.M)
        if not match:
            raise AdapterBlocked("LibreOffice configured ALL_LANGS is missing")
        state["all_langs"] = match.group(1)
        state["env"].update(SRCDIR=str(state["source"]), BUILDDIR=str(state["build"]),
                            WORKDIR=str(state["build"] / "workdir"))

    def _lo_bootstrap_command(self, state):
        tool = self._tool(state["variant"])
        return [tool, f"-j{state['jobs']}", f"MAKE={tool}",
                f"ALL_LANGS={state['all_langs']}", "bootstrap", "fetch", "install-gdb-printers"]

    def _bounded_run(self, state, command, timeout, category="verification"):
        """Bound an owned process group without relying on GNU timeout."""
        script = (
            "import os,signal,subprocess,sys\n"
            "if os.getpgrp()!=os.getpid(): os.setsid()\n"
            "p=subprocess.Popen(sys.argv[2:],stdout=subprocess.PIPE,stderr=subprocess.STDOUT)\n"
            "try:\n"
            " output,_=p.communicate(timeout=float(sys.argv[1]));status=p.returncode\n"
            "except subprocess.TimeoutExpired:\n"
            " signal.signal(signal.SIGTERM,signal.SIG_IGN);os.killpg(os.getpgrp(),signal.SIGTERM)\n"
            " try: output,_=p.communicate(timeout=5)\n"
            " except subprocess.TimeoutExpired:\n"
            "  p.kill()\n"
            "  try: output,_=p.communicate(timeout=5)\n"
            "  except subprocess.TimeoutExpired: output=b''\n"
            " status=124\n"
            "sys.stdout.buffer.write(output);raise SystemExit(status)\n")
        return self._run(state, [sys.executable, "-c", script, str(timeout), *command], category)

    def _supervise_boot(self, state, command, groups, timeout, interrupt_autoboot=False):
        """Stop an owned emulator group immediately after serial proof appears."""
        script = (
            "import json,os,selectors,signal,subprocess,sys,time\n"
            "command=json.loads(sys.argv[1]);groups=json.loads(sys.argv[2]);timeout=float(sys.argv[3])\n"
            "if os.getpgrp()!=os.getpid(): os.setsid()\n"
            "p=subprocess.Popen(command,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)\n"
            "selector=selectors.DefaultSelector();selector.register(p.stdout,selectors.EVENT_READ)\n"
            "output=bytearray();passed=False;interrupted=False;deadline=time.monotonic()+timeout\n"
            "try:\n"
            " while time.monotonic()<deadline:\n"
            "  events=selector.select(min(1,max(0,deadline-time.monotonic())))\n"
            "  if events:\n"
            "   chunk=os.read(p.stdout.fileno(),65536)\n"
            "   if not chunk: break\n"
            "   output.extend(chunk);text=output.decode('utf-8','replace')\n"
            "   if sys.argv[4]=='1' and not interrupted and 'Hit any key to stop autoboot' in text:\n"
            "    p.stdin.write(b'\\n');p.stdin.flush();interrupted=True\n"
            "   passed=all(any(token in text for token in group) for group in groups)\n"
            "   if passed: break\n"
            "  elif p.poll() is not None: break\n"
            "finally:\n"
            " selector.close()\n"
            " signal.signal(signal.SIGTERM,signal.SIG_IGN)\n"
            " try: os.killpg(os.getpgrp(),signal.SIGTERM)\n"
            " except ProcessLookupError: pass\n"
            " try: rest,_=p.communicate(timeout=5)\n"
            " except subprocess.TimeoutExpired:\n"
            "  try: p.kill()\n"
            "  except ProcessLookupError: pass\n"
            "  try: rest,_=p.communicate(timeout=5)\n"
            "  except subprocess.TimeoutExpired: rest=b'';passed=False\n"
            " output.extend(rest)\n"
            "sys.stdout.buffer.write(output)\n"
            "if not passed: raise SystemExit('Required serial boot proof was not observed')\n")
        self._run(state, [sys.executable, "-c", script, json.dumps(list(map(str, command))),
                          json.dumps(groups), str(timeout), "1" if interrupt_autoboot else "0"], "verification-image-boot")

    def image_boot(self, state):
        if self.project == "uboot":
            name = self.options.get("qemu", "qemu-system-aarch64")
            qemu = shutil.which(name, path=state["env"]["PATH"])
            if not qemu:
                raise AdapterBlocked("U-Boot boot verification requires qemu-system-aarch64")
            command = [qemu, "-machine", "virt", "-cpu", "cortex-a53", "-m", "512",
                       "-nographic", "-no-reboot", "-bios", state["build"] / "u-boot.bin"]
            tokens = [["U-Boot " + self.release["version"]], ["=> "]]
        elif self.project == "buildroot":
            qemu = state["build"] / "host/bin/qemu-system-x86_64"
            script = state["build"] / "images/start-qemu.sh"
            if not qemu.is_file() or not script.is_file():
                raise AdapterBlocked("Buildroot boot requires the configured host QEMU and generated start-qemu.sh")
            configuration = (state["build"] / ".config").read_text()
            match = re.search(r'^BR2_TARGET_GENERIC_HOSTNAME="([^"\n]+)"$', configuration, re.M)
            hostname = match.group(1) if match else "buildroot"
            command = [str(script), "--serial-only", "--", "-m", "512", "-no-reboot"]
            tokens = [[hostname + " login:"]]
        else:
            raise ValueError("image_boot supports U-Boot and Buildroot")
        identity = dict(project=self.project, artifacts=self.artifacts(state), qemu_sha256=digest(qemu),
                        command=list(map(str, command)), serial_groups=tokens, protocol="image-boot-v1")
        if self.project == "buildroot":
            identity["launcher_sha256"] = digest(script)
        key = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()
        receipts = state["work"] / "semantic-receipts"
        receipts.mkdir(exist_ok=True)
        path = receipts / (key + ".json")
        if path.is_file():
            receipt = json.loads(path.read_text())
            if receipt.get("passed") is True and receipt.get("identity_sha256") == key:
                return receipt
            raise AdapterBlocked("Corrupt image boot receipt")
        self._supervise_boot(state, command, tokens, 75, self.project == "uboot")
        receipt = dict(kind=self.project + "-image-boot", passed=True, identity_sha256=key,
                       identity=identity, userspace_verified=self.project == "buildroot")
        temporary = path.with_suffix(".tmp")
        temporary.write_text(json.dumps(receipt, sort_keys=True, indent=2) + "\n")
        temporary.replace(path)
        return receipt

    def libreoffice_smoke(self, state):
        """Exercise Writer, Calc and Impress and inspect rendered PDF text."""
        module_path = self.options.get("pdf_module_path")
        if module_path:
            require_local_path(module_path)
            spec = importlib.util.spec_from_file_location("pypdf", Path(module_path) / "pypdf/__init__.py")
        else:
            spec = importlib.util.find_spec("pypdf")
        if spec is None or spec.origin is None:
            raise AdapterBlocked("LibreOffice semantic verification requires the Python pypdf package")
        payload = self.artifacts(state)
        identity = dict(payload=payload, pypdf_init_sha256=digest(spec.origin), protocol="lo-pdf-smoke-v1")
        identity_sha = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()
        smoke = state["work"] / "semantic-receipts" / identity_sha
        receipt_path = smoke / "receipt.json"
        if receipt_path.is_file():
            receipt = json.loads(receipt_path.read_text())
            if receipt.get("passed") is True and receipt.get("identity_sha256") == identity_sha:
                return receipt
            raise AdapterBlocked("Corrupt LibreOffice semantic receipt")
        smoke.mkdir(parents=True, exist_ok=True)
        (smoke / "input.txt").write_text("Openmktr LibreOffice benchmark verification\n")
        (smoke / "input.csv").write_text("Name,Value\nBenchmark,42\n")
        (smoke / "input.fodp").write_text(
            '<?xml version="1.0"?><office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" '
            'xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0" '
            'xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" '
            'xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0" '
            'office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.presentation">'
            '<office:body><office:presentation><draw:page draw:name="Benchmark"><draw:frame '
            'svg:x="1cm" svg:y="1cm" svg:width="20cm" svg:height="5cm"><draw:text-box>'
            '<text:p>Openmktr Impress verification</text:p></draw:text-box></draw:frame>'
            '</draw:page></office:presentation></office:body></office:document>')
        program = str(state["build"] / "instdir/program/soffice")
        texts, outputs = {}, {}
        expected = {"writer": ["Openmktr LibreOffice benchmark verification"],
                    "calc": ["Name", "Value", "Benchmark", "42"],
                    "impress": ["Openmktr Impress verification"]}
        for kind, extension in (("writer", "txt"), ("calc", "csv"), ("impress", "fodp")):
            output = smoke / kind
            output.mkdir(exist_ok=True)
            pdf = output / "input.pdf"
            # Partial earlier attempts are not evidence of this conversion.
            if pdf.exists():
                pdf.unlink()
            self._bounded_run(state, [program, "-env:UserInstallation=" + (smoke / ("profile-" + kind)).as_uri(),
                                     "--headless", "--convert-to", "pdf", "--outdir", str(output),
                                     str(smoke / ("input." + extension))], 120)
            if not pdf.is_file():
                raise RuntimeError(f"LibreOffice {kind} did not produce a PDF")
            extracted = output / "content.txt"
            script = ("import sys;from pathlib import Path;"
                      + ("sys.path.insert(0," + repr(str(module_path)) + ");" if module_path else "")
                      + "from pypdf import PdfReader;"
                      "Path(sys.argv[2]).write_text('\\n'.join(p.extract_text() or '' for p in PdfReader(sys.argv[1]).pages))")
            self._run(state, [sys.executable, "-c", script, str(pdf), str(extracted)], "verification-pdf-text")
            content = extracted.read_text()
            if not all(fragment in content for fragment in expected[kind]):
                raise RuntimeError(f"LibreOffice {kind} PDF has incorrect content: {content!r}")
            texts[kind] = content
            outputs[kind] = {"pdf_sha256": digest(pdf), "text_sha256": digest(extracted)}
        receipt = dict(kind="libreoffice-writer-calc-impress", passed=True,
                       identity_sha256=identity_sha, texts=texts, outputs=outputs)
        temporary = receipt_path.with_suffix(".tmp")
        temporary.write_text(json.dumps(receipt, sort_keys=True, indent=2) + "\n")
        temporary.replace(receipt_path)
        return receipt

    def _common(self, state):
        source, build = state["source"], state["build"]
        if self.project == "linux":
            return ["-f", str(source / "Makefile"), "LLVM=1", "LLVM_IAS=1", "ARCH=x86",
                    f"HOSTCC={state['env']['CC']}", f"HOSTCXX={state['env']['CXX']}"]
        if self.project == "uboot":
            return ["-C", str(source), f"O={build}", "CROSS_COMPILE=" + self.options.get(
                "cross_compile", "aarch64-linux-gnu-")]
        if self.project == "buildroot":
            return ["-C", str(source), f"O={build}", *self._buildroot_common()]
        if self.project == "libreoffice":
            return ["-rs", "-f", str(source / "Makefile.gbuild"),
                    f"MAKE={self._tool(state['variant'])}", f"ALL_LANGS={state['all_langs']}"]
        if self.project == "synthetic":
            return ["-f", str(source / "Makefile"), f"SOURCE={source}"]
        return []

    def _buildroot_common(self):
        downloads = Path(self.options.get("downloads", self.root / "downloads"))
        require_local_path(downloads)
        downloads.mkdir(parents=True, exist_ok=True)
        return ["BR2_CCACHE=", "BR2_DL_DIR=" + str(downloads)]

    def _header_owners(self, state, header_paths, dependency_root=None):
        """Read compiler dependency records, failing closed for unproven owners."""
        headers = {os.path.normpath(str(path.absolute())) for path in header_paths}
        owners = {header: set() for header in headers}
        build = state["build"]

        def dependency_path(token):
            path = Path(token)
            return os.path.normpath(str(path if path.is_absolute() else (dependency_root or build) / path))

        depfiles = [*build.rglob("*.d"), *build.rglob("*.Po"), *build.rglob("*.Plo")]
        for depfile in depfiles:
            if depfile.is_symlink() or not depfile.is_file():
                continue
            try:
                text = depfile.read_text().replace("\\\n", " ")
                for line in text.splitlines():
                    target, separator, dependencies = line.partition(":")
                    if not separator:
                        continue
                    targets = [name for name in shlex.split(target) if name.endswith(".o")]
                    if not targets:
                        continue
                    inputs = {dependency_path(name) for name in shlex.split(dependencies)}
                    for header in headers & inputs:
                        for name in targets:
                            path = Path(dependency_path(name)) if depfile.suffix == ".d" else Path(
                                os.path.normpath(str(Path(name) if Path(name).is_absolute() else depfile.parent.parent / name)))
                            if path.is_relative_to(build):
                                owners[header].add(path.relative_to(build).as_posix())
            except (OSError, UnicodeError, ValueError):
                continue
        # Kbuild consumes depfiles into .cmd records and normally deletes .d.
        for command in build.rglob(".*.o.cmd"):
            if command.is_symlink() or not command.is_file():
                continue
            try:
                text = command.read_text()
                match = re.search(r"^deps_[^\n]+ := \\\n((?:[^\n]*\\\n)*[^\n]*)", text, re.M)
                if not match:
                    continue
                inputs = {dependency_path(token) for token in match.group(1).replace("\\\n", " ").split()
                          if "$" not in token and "(" not in token}
                owner = command.with_name(command.name[1:-4]).relative_to(build).as_posix()
                for header in headers & inputs:
                    owners[header].add(owner)
            except (OSError, UnicodeError, ValueError):
                continue
        declared = self.options.get("header_owners", {})
        for header in headers:
            relative = Path(header).relative_to(state["source"]).as_posix() if Path(header).is_relative_to(state["source"]) else None
            if relative in declared:
                owners[header].update(declared[relative])
        return {header: sorted(values) for header, values in owners.items()}

    def _buildroot_package(self, state):
        """The selected defconfig pins a kernel package; use its public rebuild target."""
        if not (state["build"] / ".config").is_file():
            raise AdapterBlocked("Buildroot kernel package requires generated configuration")
        configuration = (state["build"] / ".config").read_text()
        match = re.search(r'^BR2_LINUX_KERNEL_CUSTOM_VERSION_VALUE="([^"\n]+)"$', configuration, re.M)
        if not match or not re.fullmatch(r"[0-9]+(?:\.[0-9]+)+", match.group(1)):
            raise AdapterBlocked("Buildroot kernel package version is not pinned by generated configuration")
        prefix = Path("build") / ("linux-" + match.group(1))
        package = contained(state["build"], prefix)
        if not package.is_dir():
            raise AdapterBlocked("Buildroot selected kernel package sources have not been prepared")
        probes = dict(sources=["init/main.c", "kernel/fork.c"], headers=["init/do_mounts.h"],
                      objects=[(prefix / "init/main.o").as_posix(), (prefix / "kernel/fork.o").as_posix()],
                      unrelated=(prefix / "kernel/panic.o").as_posix())
        return package, probes

    def commands(self, state, variant, jobs, scenario):
        self._activate_state(state)
        if scenario not in SCENARIOS:
            raise ValueError(f"Unknown scenario: {scenario}")
        if (variant, jobs) != (state["variant"], state["jobs"]):
            raise ValueError("State variant/jobs mismatch")
        if self.project == "libreoffice" and scenario == "end-to-end":
            return self._lo_end_to_end_commands(state)
        tool = self._tool(variant)
        prefix = [tool] if variant == "baseline" else [tool, "build", "--graph_optimizations=aggressive"]
        if self.project == "libreoffice" and scenario == "recursive":
            # The configured top-level build target runs bootstrap/fetch and
            # recursively invokes Makefile.gbuild. Use that upstream wrapper
            # for both tools, rather than inventing a recursive source fixture.
            makefile = contained(state["build"], "Makefile")
            if makefile.is_symlink() or not makefile.is_file():
                raise AdapterBlocked("LibreOffice recursive build requires the configured top-level Makefile")
            return [*state.get("pending", []),
                    [*prefix, f"-j{jobs}", "-rs", "-f", str(makefile),
                     f"MAKE={tool}", f"ALL_LANGS={state['all_langs']}", "build"]]
        target = "bootstrap" if self.project == "gcc" else "build" if self.project == "libreoffice" else "all"
        if scenario == "recursive":
            if self.project == "linux":
                target = "drivers/"
            elif self.project == "uboot":
                target = "common/"
            elif self.project == "gcc":
                target = "all-target-libstdc++-v3"
            elif self.project == "buildroot":
                target = "all"
            elif self.project == "synthetic":
                target = "recursive"
            else:
                raise AdapterBlocked(f"{self.project} separate recursive target requires applicability review")
        common = self._common(state)
        if self.project == "uboot":
            # Kbuild's O= configuration creates the supported output-directory
            # forwarding Makefile. Generate Ninja there, not in the source tree.
            common = ["CROSS_COMPILE=" + self.options.get("cross_compile", "aarch64-linux-gnu-")]
        elif self.project == "buildroot":
            common = self._buildroot_common()
        rebuild = [[*prefix, f"-j{jobs}", *common, "linux-rebuild"]] if self.project == "buildroot" and state.get("package_rebuild") else []
        return [*state.get("pending", []), *rebuild, [*prefix, f"-j{jobs}", *common, target]]

    def _lo_end_to_end_commands(self, state):
        # Deliberately lazy: configure writes ALL_LANGS before it can be read.
        yield from state["pending"]
        state["pending"] = []
        self._lo_context(state)
        yield self._lo_bootstrap_command(state)
        yield from self.commands(state, state["variant"], state["jobs"], "clean")

    def transition(self, state, scenario, iteration=0):
        self._activate_state(state)
        if scenario not in SCENARIOS:
            raise ValueError(f"Unknown scenario: {scenario}")
        state.update(scenario=scenario, pending=[], expected=[], package_rebuild=False)
        source, build = state["source"], state["build"]
        mutation_root, probes = source, self.probes
        if self.project == "buildroot" and scenario in (
                "source", "header", "multi-source", "missing", "relink", "repeated", "recursive"):
            mutation_root, probes = self._buildroot_package(state)
            state["package_rebuild"] = True
            state["package_unrelated"] = probes["unrelated"]
        if scenario in ("source", "repeated", "header", "multi-source"):
            files = probes["headers"] if scenario == "header" else probes["sources"][:2 if scenario == "multi-source" else 1]
            if not files:
                raise AdapterBlocked(f"{self.project} has no verified {scenario} input probes")
            if scenario == "header":
                state["header_owner_evidence"] = self._header_owners(
                    state, [contained(mutation_root, name) for name in files],
                    mutation_root if self.project == "buildroot" else None)
                state["expected"] = sorted({owner for owners in state["header_owner_evidence"].values() for owner in owners})
            for name in files:
                path = contained(mutation_root, name)
                if not path.is_file():
                    raise AdapterBlocked(f"Mutation probe missing in pinned release: {name}")
                if self.project == "synthetic":
                    with path.open("a") as stream:
                        stream.write(f"campaign-{iteration}\n")
                else:
                    with path.open("a") as stream:
                        stream.write(f"\n/* Openmktr campaign mutation {iteration}. */\n")
                if self.project == "buildroot":
                    state.setdefault("package_mutations", {})[name] = path.read_text()
            if scenario != "header":
                state["expected"] = probes["objects"][:len(files)]
        elif scenario == "graph":
            # Alter the actual graph, not merely an unused variable or mtime.
            path = contained(build, "Makefile") if self.project == "gcc" else contained(source, self.probes["graph"])
            target = "bootstrap" if self.project == "gcc" else "build" if self.project == "libreoffice" else "all"
            witness = ".campaign-graph-witness"
            value = f"graph-{iteration + 1}\n"
            with path.open("a") as stream:
                stream.write(f'\n{target}: {witness}\n{witness}:\n\t@printf "graph-{iteration + 1}\\n" > "$@"\n')
            state["graph_witness"] = {"path": witness, "content": value}
        elif scenario == "missing":
            target = probes["objects"][0]
            contained(build, target).unlink()
            state["expected"] = [target]
        elif scenario == "relink":
            targets = [(mutation_root / "vmlinux").relative_to(build).as_posix(),
                       (mutation_root / "arch/x86/boot/bzImage").relative_to(build).as_posix()] if self.project == "buildroot" else self.probes["artifacts"]
            for target in targets:
                contained(build, target).unlink()
        elif scenario == "configuration":
            if self.project == "synthetic":
                with (source / "shared.h").open("a") as stream:
                    stream.write("configuration changed\n")
            else:
                state["pending"] = self.preparation_commands(state, changed=True)
        elif scenario in ("clean", "end-to-end"):
            self._remove(build)
            build.mkdir()
            if scenario == "clean":
                for command in self.preparation_commands(state):
                    self._run(state, command)
                if self.project == "libreoffice":
                    self._lo_bootstrap(state)
            else:
                state["pending"] = self.preparation_commands(state)
        state["expected_source"] = inventory(source)
        # Cache eviction and warmup invocations belong to the coordinator and
        # must occur after all scanning/mutation work, immediately before timing.

    def snapshot(self, state):
        self._activate_state(state)
        result = {}
        for path in state["build"].rglob("*.o"):
            if not path.is_symlink() and path.is_file():
                st = path.stat()
                result[path.relative_to(state["build"]).as_posix()] = [st.st_mtime_ns, st.st_size, digest(path)]
        return result

    def artifacts(self, state):
        self._activate_state(state)
        if self.project == "libreoffice":
            installed = state["build"] / "instdir"
            if not (installed / "program/soffice.bin").is_file():
                raise AdapterBlocked("LibreOffice installed application payload is incomplete")
            return {"instdir/" + name: "symlink:" + value["symlink"] if "symlink" in value else value["sha256"]
                    for name, value in inventory(installed).items()}
        return {name: digest(contained(state["build"], name)) for name in self.probes["artifacts"]}

    def configuration(self, state):
        """Retain raw config identities and one narrowly audited path mapping.

        Only the owned per-tool workspace prefix is canonicalised. Tool names,
        flags, feature values, timestamps and arbitrary differing text remain
        significant; unexplained differences must block paired comparisons.
        """
        self._activate_state(state)
        files = {
            "ffmpeg": ("config.h", "config_components.h", "ffbuild/config.mak"),
            "linux": (".config",), "libreoffice": ("config_host.mk", "config_host_lang.mk"),
            "gcc": ("config.status", "Makefile"), "uboot": (".config",),
            "buildroot": (".config",), "synthetic": (),
        }[self.project]
        raw, canonical = {}, {}
        prefix = str(state["work"])
        for name in files:
            path = contained(state["build"], name)
            if not path.is_file():
                raise AdapterBlocked(f"Missing generated configuration file: {name}")
            raw[name] = digest(path)
            text = path.read_text().replace(prefix, "<WORKSPACE>")
            canonical[name] = hashlib.sha256(text.encode()).hexdigest()
        if self.project == "buildroot":
            arguments = json.dumps(self._buildroot_common(), sort_keys=True)
            raw["@effective_build_arguments"] = hashlib.sha256(arguments.encode()).hexdigest()
            canonical["@effective_build_arguments"] = raw["@effective_build_arguments"]
        return {"raw_sha256": raw, "comparison": canonical,
                "normalizations": [{"from": prefix, "to": "<WORKSPACE>",
                                    "reason": "equivalent isolated source/build path prefix"}]}

    def verify(self, state, before, scenario):
        self._activate_state(state)
        expected_source = state.get("expected_source", state["configured_source"])
        current_source = inventory(state["source"])
        if current_source != expected_source:
            changed_source = sorted(name for name in expected_source.keys() | current_source.keys()
                                    if expected_source.get(name) != current_source.get(name))
            raise RuntimeError(f"Build changed release source content: {changed_source[:12]}")
        after = self.snapshot(state)
        changed = sorted(name for name in before.keys() | after.keys() if before.get(name) != after.get(name))
        if scenario in ("cold-noop", "warm-noop", "recursive") and changed:
            raise RuntimeError(f"{self.project} {scenario} rebuilt objects: {changed[:12]}")
        if any(name not in after or name not in changed for name in state.get("expected", [])):
            raise RuntimeError(f"{self.project} missed expected rebuilt object(s): {state['expected']}")
        if scenario == "header" and not changed:
            raise RuntimeError(f"{self.project} ignored changed header")
        unrelated = state.get("package_unrelated", self.probes.get("unrelated"))
        if scenario in ("source", "missing", "repeated", "multi-source") and unrelated in changed:
            raise RuntimeError(f"{self.project} rebuilt unrelated object: {unrelated}")
        products = self.artifacts(state)
        if scenario == "graph":
            witness = state["graph_witness"]
            path = state["build"] / witness["path"]
            if not path.is_file() or path.read_text() != witness["content"]:
                raise RuntimeError("Changed Make graph failed to produce its required witness")
        if self.project == "synthetic":
            expected = (state["source"] / "first.txt").read_bytes() + (state["source"] / "shared.h").read_bytes()
            expected += (state["source"] / "second.txt").read_bytes() + (state["source"] / "shared.h").read_bytes()
            if (state["build"] / "result").read_bytes() != expected:
                raise RuntimeError("Synthetic artifact contains stale input")
        semantic_checks = []
        correctness_blockers = []
        if scenario == "header" and any(not owners for owners in state.get("header_owner_evidence", {}).values()):
            correctness_blockers.append("Header dependency owners are not proven by compiler records or reviewed probes")
        if self.project == "ffmpeg":
            self._run(state, [state["build"] / "ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                              "testsrc2=size=64x64:rate=10", "-t", "0.2", "-c:v", "mpeg4", "-y", "smoke.avi"], "verification")
            self._run(state, [state["build"] / "ffmpeg", "-v", "error", "-i", "smoke.avi", "-f", "null", "-"], "verification")
            semantic_checks.append({"kind": "ffmpeg-encode-decode", "passed": True,
                                    "ffmpeg_sha256": products["ffmpeg"]})
        elif self.project == "gcc":
            bootstrap = self.gcc_bootstrap_verify(state, scenario)
            if self.artifacts(state) != products:
                raise RuntimeError("GCC stage verification changed the measured final compiler artifacts")
            semantic_checks.append(bootstrap)
            blockers = [*correctness_blockers, "clean mutated GNU oracle comparison not yet collected"]
            if bootstrap["stage_timing"] is None:
                blockers.append("GCC sampled stage timings were not collected during a complete bootstrap")
            return dict(changed_objects=changed, artifacts=products,
                        semantic_checks=semantic_checks, header_owners=state.get("header_owner_evidence"),
                        qualification_blockers=blockers)
        if self.project in ("linux", "libreoffice", "uboot", "buildroot"):
            # Build/output checks above permit diagnostics. Full qualification
            # additionally needs project semantics and a clean mutated GNU oracle.
            semantic = "boot" if self.project != "libreoffice" else "Writer/Calc/Impress"
            blockers = [f"{self.project} {semantic} verification not yet collected", *correctness_blockers,
                        "clean mutated GNU oracle comparison not yet collected"]
            if self.project == "linux":
                try:
                    semantic_checks.append(self.kernel_boot(state))
                    blockers.remove("linux boot verification not yet collected")
                except AdapterBlocked as error:
                    blockers[0] = str(error)
            elif self.project == "libreoffice":
                try:
                    semantic_checks.append(self.libreoffice_smoke(state))
                    blockers.remove("libreoffice Writer/Calc/Impress verification not yet collected")
                except AdapterBlocked as error:
                    blockers[0] = str(error)
            elif self.project in ("uboot", "buildroot"):
                try:
                    semantic_checks.append(self.image_boot(state))
                    blockers.remove(f"{self.project} boot verification not yet collected")
                except AdapterBlocked as error:
                    blockers[0] = str(error)
            return dict(changed_objects=changed, artifacts=products,
                        semantic_checks=semantic_checks, header_owners=state.get("header_owner_evidence"),
                        qualification_blockers=blockers)
        return dict(changed_objects=changed, artifacts=products, semantic_checks=semantic_checks,
                    header_owners=state.get("header_owner_evidence"),
                    qualification_blockers=[] if self.project == "synthetic" else [*correctness_blockers,
                        "clean mutated GNU oracle comparison not yet collected"])

    def kernel_boot(self, state):
        """Boot a standalone kernel to the expected missing-root-filesystem stop.

        This verifies kernel execution, not a userspace image; no root filesystem
        is part of the selected Linux defconfig workload.
        """
        qemu_name = self.options.get("qemu", "qemu-system-x86_64")
        qemu = shutil.which(qemu_name, path=state["env"]["PATH"])
        if not qemu:
            raise AdapterBlocked("linux boot verification blocked: qemu-system-x86_64 is unavailable")
        identity = dict(kernel_sha256=digest(state["build"] / "arch/x86/boot/bzImage"),
                        qemu_sha256=digest(qemu), protocol="standalone-kernel-vfs-stop-v1")
        identity_sha = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()
        receipts = state["work"] / "semantic-receipts"
        receipts.mkdir(exist_ok=True)
        receipt_path = receipts / (identity_sha + ".json")
        if receipt_path.exists():
            receipt = json.loads(receipt_path.read_text())
            if receipt.get("identity_sha256") == identity_sha and receipt.get("passed") is True:
                return receipt
            raise AdapterBlocked("Incomplete or corrupt Linux boot receipt")
        script = (
            "import os,selectors,subprocess,sys,time\n"
            "p=subprocess.Popen([sys.argv[1],'-machine','pc','-m','512','-smp','2',"
            "'-nographic','-no-reboot','-kernel',sys.argv[2],'-append',"
            "'console=ttyS0 panic=-1'],stdin=subprocess.DEVNULL,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)\n"
            "selector=selectors.DefaultSelector();selector.register(p.stdout,selectors.EVENT_READ)\n"
            "output=bytearray();passed=False;deadline=time.monotonic()+60\n"
            "try:\n"
            " while time.monotonic()<deadline:\n"
            "  events=selector.select(min(1,max(0,deadline-time.monotonic())))\n"
            "  if events:\n"
            "   chunk=os.read(p.stdout.fileno(),65536)\n"
            "   if not chunk: break\n"
            "   output.extend(chunk);text=output.decode('utf-8','replace')\n"
            "   passed='Linux version '+sys.argv[3] in text and any(x in text for x in "
            "['VFS: Unable to mount root fs','No working init found'])\n"
            "   if passed: break\n"
            "  elif p.poll() is not None: break\n"
            "finally:\n"
            " selector.close();p.terminate()\n"
            " try:\n  rest,_=p.communicate(timeout=5)\n"
            " except subprocess.TimeoutExpired:\n  p.kill();rest,_=p.communicate()\n"
            " output.extend(rest)\n"
            "sys.stdout.buffer.write(output);sys.stdout.flush()\n"
            "if not passed:\n"
            " raise SystemExit('Kernel did not reach the expected standalone VFS stop')\n")
        self._run(state, [sys.executable, "-c", script, qemu,
                          state["build"] / "arch/x86/boot/bzImage", self.release["version"]],
                  "verification-kernel-boot")
        receipt = dict(kind="linux-kernel-boot", passed=True, identity_sha256=identity_sha,
                       identity=identity, userspace_verified=False,
                       expected_stop="No root filesystem supplied; kernel reached VFS/init selection")
        temporary = receipt_path.with_suffix(".tmp")
        temporary.write_text(json.dumps(receipt, sort_keys=True, indent=2) + "\n")
        temporary.replace(receipt_path)
        return receipt

    def oracle(self, state, scenario):
        """Compare against a fresh GNU build at the exact same absolute paths.

        A receipt is reusable only for identical input content, configuration,
        environment, tools and observed products. The original whole trees are
        renamed aside and restored in finally, preserving their inodes/mtimes and
        every private cache file as one unit. A transaction marker supports safe
        recovery after cancellation; no partially built oracle is accepted.
        """
        self._activate_state(state)
        require_local_path(self.root)
        if scenario == "graph":
            witness = state["graph_witness"]
            if (state["build"] / witness["path"]).read_text() != witness["content"]:
                raise RuntimeError("Changed graph witness is missing before oracle comparison")
        current_source = inventory(state["source"])
        expected_products = self.artifacts(state)
        identity = dict(project=self.project, canonical_workpath=str(state["work"]),
                        source=current_source, products=expected_products,
                        configuration=self.configuration(state), configuration_changed=scenario == "configuration",
                        package_mutations=state.get("package_mutations", {}),
                        environment_sha256=hashlib.sha256(json.dumps(state["env"], sort_keys=True).encode()).hexdigest(),
                        baseline_tool_sha256=digest(self.config["make"]),
                        candidate_tool_sha256=digest(self.config["candidate"]))
        identity_sha = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()
        # Both variants execute at this same canonical path; equivalent evidence
        # can be reused across arms without another complete GNU rebuild.
        receipts = contained(self.root, "oracle-receipts")
        receipts.mkdir(exist_ok=True)
        receipt_path = receipts / (identity_sha + ".json")
        require_local_path(receipt_path)
        if receipt_path.exists():
            receipt = json.loads(receipt_path.read_text())
            if (receipt.get("passed") is True and receipt.get("kind") == "fresh-gnu-oracle"
                    and receipt.get("identity_sha256") == identity_sha
                    and receipt.get("artifacts") == expected_products
                    and receipt.get("configuration", {}).get("comparison") == identity["configuration"]["comparison"]):
                return receipt
            raise AdapterBlocked("Oracle receipt is incomplete or corrupt")
        work = state["work"]
        backup_source, backup_build = work / "oracle-saved-source", work / "oracle-saved-build"
        if backup_source.exists() or backup_build.exists():
            raise AdapterBlocked("Unrecovered oracle backup exists")
        marker = work / "oracle-transaction.json"
        marker.write_text(json.dumps({"project": self.project, "identity_sha256": identity_sha}) + "\n")
        oracle_state = {**state, "variant": "baseline", "owner_variant": state.get("owner_variant", state["variant"]),
                        "pending": [], "expected": [], "package_rebuild": False,
                        "expected_source": current_source}
        try:
            state["source"].rename(backup_source)
            state["build"].rename(backup_build)
            shutil.copytree(backup_source, state["source"], symlinks=True)
            state["build"].mkdir()
            # Linux's reviewed configuration change starts from the identical
            # saved configuration, then uses ordinary olddefconfig.
            if self.project in ("linux", "uboot", "buildroot") and scenario == "configuration":
                shutil.copy2(backup_build / ".config", state["build"] / ".config")
            for command in self.preparation_commands(oracle_state, changed=scenario == "configuration"):
                self._run(oracle_state, command, "oracle-preparation")
            if self.project == "libreoffice":
                self._lo_bootstrap(oracle_state, "oracle-preparation")
            if self.project == "gcc" and scenario == "graph":
                witness = state["graph_witness"]
                with (state["build"] / "Makefile").open("a") as stream:
                    # Replay the exact reviewed graph change, not stale generated
                    # files or private graph/cache state from the measured arm.
                    stream.write(f'\nbootstrap: {witness["path"]}\n{witness["path"]}:\n'
                                 f'\t@printf "{witness["content"].rstrip()}\\n" > "$@"\n')
            if self.project == "buildroot" and state.get("package_mutations"):
                tool = self._tool("baseline")
                self._run(oracle_state, [tool, f"-j{state['jobs']}", *self._buildroot_common(), "linux-patch"], "oracle-package-preparation")
                package, _ = self._buildroot_package(oracle_state)
                for name, content in state["package_mutations"].items():
                    path = contained(package, name)
                    if not path.is_file():
                        raise AdapterBlocked(f"Fresh Buildroot package mutation input is absent: {name}")
                    path.write_text(content)
            for command in self.commands(oracle_state, "baseline", state["jobs"], "clean"):
                self._run(oracle_state, command, "oracle-build")
            if inventory(state["source"]) != current_source:
                raise RuntimeError("GNU oracle modified source content")
            actual_products = self.artifacts(oracle_state)
            actual_configuration = self.configuration(oracle_state)
            if actual_configuration["comparison"] != identity["configuration"]["comparison"]:
                raise RuntimeError("Fresh GNU oracle generated a different configuration")
            if scenario == "graph":
                witness = state["graph_witness"]
                if (state["build"] / witness["path"]).read_text() != witness["content"]:
                    raise RuntimeError("Fresh GNU oracle did not execute the changed graph")
            if actual_products != expected_products:
                mismatches = sorted(name for name in expected_products if expected_products[name] != actual_products.get(name))
                raise RuntimeError(f"Fresh GNU oracle artifact mismatch: {mismatches}")
            receipt = dict(passed=True, kind="fresh-gnu-oracle", identity_sha256=identity_sha,
                           artifacts=actual_products, configuration=actual_configuration,
                           configuration_changed=scenario == "configuration")
            temporary = receipt_path.with_suffix(".tmp")
            temporary.write_text(json.dumps(receipt, sort_keys=True, indent=2) + "\n")
            temporary.replace(receipt_path)
            return receipt
        finally:
            self._recover_oracle(work)

    def _recover_oracle(self, work):
        marker = contained(work, "oracle-transaction.json")
        if not marker.exists():
            return
        transaction = json.loads(marker.read_text())
        if transaction.get("project") != self.project:
            raise AdapterBlocked("Oracle recovery project identity differs")
        for name in ("source", "build"):
            backup = contained(work, "oracle-saved-" + name)
            if backup.exists():
                if backup.is_symlink() or not backup.is_dir():
                    raise AdapterBlocked("Oracle recovery backup is not an owned regular directory")
                self._remove(work / name)
                backup.rename(work / name)
        marker.unlink()

    def steps(self, state, scenario, iteration=0):
        """Yield commands after each transition; timed repeated edits stay real.

        The caller iterates lazily, times each yielded group, and sums its own
        command records. Materialising this generator before execution would
        invalidate the repeated-incremental protocol.
        """
        if scenario != "repeated":
            self.transition(state, scenario, iteration)
            yield self.commands(state, state["variant"], state["jobs"], scenario)
            return
        for step in range(3):
            self.transition(state, "repeated", iteration * 3 + step)
            yield self.commands(state, state["variant"], state["jobs"], "repeated")

    def checkpoint(self, state):
        """Snapshot the entire valid source/build state after a verified seed."""
        self._activate_state(state)
        checkpoint = state["work"] / "checkpoint"
        if checkpoint.exists():
            raise AdapterBlocked("A workspace checkpoint is immutable")
        gcc_seed = None
        if self.project == "gcc":
            evidence = state.get("gcc_last_verification") or {}
            if not evidence:
                raise AdapterBlocked("GCC checkpoint requires complete verified bootstrap evidence")
            bootstrap = self._gcc_verified_receipt(state, evidence)
            gcc_seed = dict(verification=evidence, stage_timing=bootstrap["stage_timing"],
                            source_inventory_sha256=hashlib.sha256(json.dumps(inventory(state["source"]), sort_keys=True).encode()).hexdigest(),
                            configuration=self.configuration(state), artifacts=self.artifacts(state))
        checkpoint.mkdir()
        for name in ("source", "build"):
            shutil.copytree(state[name], checkpoint / name, symlinks=True)
        state["checkpoint"] = checkpoint
        # Hashes permit the caller to include setup identity in its journal.
        state["checkpoint_artifacts"] = self.artifacts(state)
        marker = dict(status="complete", project=self.project, release=self.release,
                      jobs=state["jobs"], owner_variant=state.get("owner_variant", state["variant"]),
                      artifacts=state["checkpoint_artifacts"])
        if self.project == "gcc":
            state["gcc_seed_bootstrap"] = gcc_seed
            marker["gcc_seed_bootstrap"] = state["gcc_seed_bootstrap"]
        temporary = checkpoint / "complete.tmp"
        temporary.write_text(json.dumps(marker, sort_keys=True, indent=2) + "\n")
        temporary.replace(checkpoint / "complete.json")
        self._save_state(state)

    def restore(self, state):
        """Restore a whole snapshot; caller must stabilise it before timing.

        copytree changes inode identity even though it retains file mtimes. Run
        one normal untimed invocation and reject object recompilation before an
        incremental measurement; cache proofs must be renewed by the tool itself.
        """
        self._activate_state(state)
        marker = self._checkpoint_marker(state)
        checkpoint = state.get("checkpoint", state["work"] / "checkpoint")
        for name in ("source", "build"):
            self._remove(state[name])
            shutil.copytree(checkpoint / name, state[name], symlinks=True)
        state.update(pending=[], expected=[], scenario="warm-noop")
        state.pop("expected_source", None)
        state.pop("graph_witness", None)
        state.pop("package_mutations", None)
        state.pop("package_unrelated", None)
        state.pop("header_owner_evidence", None)
        state["package_rebuild"] = False
        if self.project == "gcc":
            state.pop("stage_timing_receipt", None)
            state.pop("stage_observation", None)
            state.pop("gcc_last_verification", None)
            state["gcc_seed_bootstrap"] = marker.get("gcc_seed_bootstrap")

    @staticmethod
    def _synthetic_source(source):
        for name, text in (("first.txt", "first\n"), ("second.txt", "second\n"), ("shared.h", "header\n")):
            (source / name).write_text(text)
        (source / "Makefile").write_text(
            ".PHONY: all\nall: result unrelated.o\n"
            "first.o: $(SOURCE)/first.txt $(SOURCE)/shared.h\n\t@cat $^ > $@\n"
            "second.o: $(SOURCE)/second.txt $(SOURCE)/shared.h\n\t@cat $^ > $@\n"
            "unrelated.o:\n\t@printf 'unrelated\\n' > $@\n"
            "result: first.o second.o\n\t@cat $^ > $@\n"
            ".PHONY: recursive\nrecursive:\n\t@$(MAKE) -f $(SOURCE)/child.mk SOURCE=$(SOURCE) all\n")
        (source / "child.mk").write_text(
            "all: child.out\nchild.out: $(SOURCE)/first.txt\n\t@cat $< > $@\n")

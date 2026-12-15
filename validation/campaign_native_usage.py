#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Default-off, unqualified native sidecar admission for NEW matrices only.

This module neither changes the legacy Runner metrics nor accepts a memory gate.
The exact helper below was compiled once and mechanically checked in native004;
its process-tree and preexec-floor limitations remain part of every observation.
"""
import hashlib
import json
import math
import os
from pathlib import Path
import re
import signal
import socket
import stat
import sys

SOURCE_SHA256 = "08d026ca9289cbe1fdc18e2375d0c7dc4fa4e2dc78d0521a8d83141b9baa5d7b"
ELF_SHA256 = "000add89812a1305714c1716e4d39e5fcb010b407a07b2b7ef0b72fd38ca6dcf"
LIBC_SHA256 = "3b36d705590fde647efe92504439c75add43890b20ff9d6bad30ad12fbf12c19"
IMAGE_ID = "sha256:edf0704b690ad09b25bf7951a83faa7a961d5e9bfdfa2110f4b77371d0a4ac57"
ABI_CANONICAL = "/usr/lib/libc.so"
ABI_ALIASES = {"/lib/ld-musl-x86_64.so.1", "/lib/libc.so",
               "/usr/lib/ld-musl-x86_64.so.1", ABI_CANONICAL}
MAX_RECEIPT_BYTES = 8 * 1024 * 1024
USAGE_KEYS = {"user_seconds", "system_seconds", "maxrss_kib"}
RECEIPT_KEYS = {
    "schema", "prototype", "qualification_accepted", "supervisor_pid", "target_pid",
    "process_group", "session", "raw_wait_status", "exec_errno", "exit_code",
    "term_signal", "core_dumped", "inner_wall_seconds", "inner_clock",
    "inner_wait4_target", "supervisor_self_before_fork", "supervisor_self_after_wait",
    "supervisor_resident_before_fork_kib", "argv_bytes", "environment_bytes",
    "cwd_bytes", "byte_encoding", "descendants_complete", "require_outer_runner_completion",
    "rss_scope", "wall_scope", "exec_errno_scope", "status"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def hashed(data):
    return hashlib.sha256(data).hexdigest()


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, "duplicate JSON field: " + key)
        result[key] = value
    return result


def strict_json(data):
    def bad_constant(value):
        raise ValueError("nonfinite JSON constant: " + value)
    return json.loads(data, object_pairs_hook=unique_object, parse_constant=bad_constant)


def keys(value, expected, label):
    require(type(value) is dict and set(value) == expected, "wrong fields: " + label)


def scalar(value, label, integer=False, positive=False):
    require(type(value) in ((int,) if integer else (int, float)), "wrong scalar: " + label)
    try:
        finite = math.isfinite(value)
    except OverflowError:
        finite = False
    require(finite and (value > 0 if positive else value >= 0), "invalid scalar: " + label)


def file_binding(value, local_path):
    keys(value, {"path", "sha256"}, "file binding")
    path = Path(value["path"])
    require(path.is_absolute(), "binding path must be absolute")
    local_path(path)
    require(path.is_file(), "binding is not a regular file")
    with path.open("rb") as stream:
        require(hashlib.file_digest(stream, "sha256").hexdigest() == value["sha256"],
                "bound file hash changed: " + str(path))
    return str(path.resolve())


def abi_mount_provenance(inspected, mountinfo):
    """Only this pinned image's installed libc, never user/workload storage."""
    require(inspected["Image"] == IMAGE_ID and inspected["Driver"] == "overlayfs",
            "installed ABI requires the reviewed image/root driver")

    def shadows_abi(point):
        require(type(point) is str and point.startswith("/") and os.path.normpath(point) == point,
                "noncanonical mount destination")
        return (point in ("/", "/lib", "/usr", "/usr/lib")
                or point.startswith(("/lib/", "/usr/lib/")))

    require(type(inspected["Mounts"]) is list, "missing saved physical mount map")
    for mount in inspected["Mounts"]:
        require(not shadows_abi(mount["Destination"]), "saved mount shadows installed ABI")
    root = []
    for line in mountinfo.splitlines():
        left, separator, right = line.partition(" - ")
        fields, filesystem = left.split(), right.split()
        require(separator and len(fields) >= 6 and len(filesystem) >= 3,
                "malformed live mount table")
        point = re.sub(r"\\([0-7]{3})", lambda match: chr(int(match[1], 8)), fields[4])
        if point == "/":
            require(fields[3] == "/" and filesystem[:2] == ["overlay", "overlay"],
                    "live installed ABI root is not the pinned overlay layout")
            root.append({"mount_id": fields[0], "device": fields[2], "root": fields[3],
                         "mountpoint": point, "filesystem": filesystem[0], "source": filesystem[1]})
        else:
            require(not shadows_abi(point), "live mount shadows installed ABI")
    require(len(root) == 1, "missing/stacked installed ABI root mount")
    return {"image_id": IMAGE_ID, "driver": inspected["Driver"], "live_root": root[0],
            "live_mountinfo_sha256": hashed(mountinfo.encode()),
            "saved_mount_map_sha256": hashed(canonical(inspected["Mounts"]))}


def installed_abi_binding(value):
    """Bounded resolution confined to the reviewed alias/canonical path set.

    Caller must check saved/live mount provenance BEFORE any metadata or read.
    Unknown symlink destinations are rejected before following them, including
    destinations on a NAS. There is deliberately no generic allow-overlay flag.
    """
    keys(value, {"path", "sha256"}, "installed ABI binding")
    require(value["path"] in ("/lib/ld-musl-x86_64.so.1", "/lib/libc.so")
            and value["sha256"] == LIBC_SHA256, "unreviewed installed ABI alias/hash")
    pending = list(Path(value["path"]).parts[1:])
    current, links = Path("/"), []
    while pending:
        current /= pending.pop(0)
        metadata = os.lstat(current)
        if stat.S_ISLNK(metadata.st_mode):
            link = os.readlink(current)
            redirected = os.path.normpath(os.path.join(str(current.parent), link, *pending))
            require(redirected in ABI_ALIASES and len(links) < 8,
                    "installed ABI symlink escapes reviewed aliases or cycles")
            links.append({"path": str(current), "link": link, "redirected": redirected})
            current, pending = Path("/"), list(Path(redirected).parts[1:])
        elif pending:
            require(stat.S_ISDIR(metadata.st_mode), "ABI prefix is not a directory")
    require(str(current) == ABI_CANONICAL and stat.S_ISREG(metadata.st_mode),
            "installed ABI does not resolve to the reviewed regular libc")
    fd = os.open(current, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as stream:
        require(stat.S_ISREG(os.fstat(stream.fileno()).st_mode), "ABI changed to nonregular file")
        require(hashlib.file_digest(stream, "sha256").hexdigest() == LIBC_SHA256,
                "installed ABI content hash differs")
    return {"canonical": str(current), "links": links, "sha256": LIBC_SHA256}


def private_receipt(path):
    # NONBLOCK prevents FIFO hangs; NOFOLLOW rejects a substituted symlink.
    parent = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        folder = os.fstat(parent)
        require(stat.S_IMODE(folder.st_mode) == 0o700 and folder.st_uid == os.geteuid(),
                "sidecar directory is not owner-private700")
        fd = os.open(path.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
    finally:
        os.close(parent)
    with os.fdopen(fd, "rb") as stream:
        before = os.fstat(stream.fileno())
        require(stat.S_ISREG(before.st_mode) and stat.S_IMODE(before.st_mode) == 0o600
                and before.st_uid == os.geteuid() and before.st_nlink == 1,
                "receipt must be exclusive owner-private0600 regular file")
        require(before.st_size <= MAX_RECEIPT_BYTES, "oversized sidecar")
        data = stream.read(MAX_RECEIPT_BYTES + 1)
        after = os.fstat(stream.fileno())
        require(len(data) <= MAX_RECEIPT_BYTES and
                (before.st_ino, before.st_size, before.st_mtime_ns, before.st_ctime_ns) ==
                (after.st_ino, after.st_size, after.st_mtime_ns, after.st_ctime_ns),
                "receipt changed during validation")
    return data


def byte_text(value):
    require(type(value) is str, "receipt byte string has wrong type")
    data = value.encode("latin1")
    require(b"\0" not in data, "embedded NUL in receipt byte string")
    return data


def byte_vector(value):
    require(type(value) is list, "receipt byte vector has wrong type")
    return [byte_text(item) for item in value]


class NativeUsage:
    def __init__(self, binding, local_path):
        # Copy through canonical JSON so a caller cannot mutate the binding.
        self.binding = strict_json(canonical(binding))
        self.local_path = local_path
        b = self.binding
        keys(b, {"schema", "prototype_only", "new_matrix_id", "image_id", "runtime_inspect",
                 "helper", "source", "abi", "targets"}, "native usage binding")
        require(type(b["schema"]) is int and b["schema"] == 1 and b["prototype_only"] is True,
                "only schema1 prototype mode is supported")
        require(type(b["new_matrix_id"]) is str and b["new_matrix_id"].strip(),
                "explicit NEW matrix identity required")
        require(b["image_id"] == IMAGE_ID, "only the reviewed native004 image is admitted")
        keys(b["abi"], {"interpreter", "libc", "needed"}, "ABI")
        require(b["abi"]["interpreter"]["path"] == "/lib/ld-musl-x86_64.so.1"
                and b["abi"]["libc"]["path"] == "/lib/libc.so"
                and b["abi"]["needed"] == ["libc.so"], "unsupported helper ABI")
        require(b["helper"]["sha256"] == ELF_SHA256 and b["source"]["sha256"] == SOURCE_SHA256
                and b["abi"]["interpreter"]["sha256"] == LIBC_SHA256
                and b["abi"]["libc"]["sha256"] == LIBC_SHA256,
                "only the reviewed native004 source/ELF/ABI is admitted")
        keys(b["targets"], {"baseline", "candidate"}, "matched comparison targets")
        require(b["targets"]["baseline"]["path"] != b["targets"]["candidate"]["path"],
                "use unambiguous frozen target aliases for both arms")
        self.binding_sha256 = hashed(canonical(b))
        self.verify()

    def verify(self):
        require(sys.platform == "linux" and hasattr(os, "wait4") and hasattr(os, "O_NOFOLLOW"),
                "native prototype requires Linux/musl POSIX runtime")
        require(signal.getsignal(signal.SIGCHLD) == signal.SIG_DFL, "SIGCHLD must be waitable")
        b = self.binding
        resolved = {}
        # Data artifacts retain the unchanged strict native-volume guard.
        # Inspect must pass that guard/hash before any installed ABI access.
        for name, value in (("runtime_inspect", b["runtime_inspect"]),
                            ("helper", b["helper"]), ("source", b["source"]),
                            ("baseline", b["targets"]["baseline"]),
                            ("candidate", b["targets"]["candidate"])):
            resolved[name] = file_binding(value, self.local_path)
        inspected = strict_json(Path(b["runtime_inspect"]["path"]).read_bytes())
        require(type(inspected) is list and len(inspected) == 1
                and inspected[0]["Image"] == b["image_id"]
                and inspected[0]["Config"]["Hostname"] == socket.gethostname(),
                "runtime image/hostname attestation differs")
        provenance = abi_mount_provenance(inspected[0], Path("/proc/self/mountinfo").read_text())
        resolved["interpreter"] = installed_abi_binding(b["abi"]["interpreter"])
        resolved["libc"] = installed_abi_binding(b["abi"]["libc"])
        resolved["installed_abi_provenance"] = provenance
        return resolved

    def prepare(self, argv, cwd, environment, root, run_id):
        before = self.verify()
        require(type(argv) in (list, tuple) and argv and
                all(type(value) is str and "\0" not in value for value in argv),
                "explicit string argv required; decode bytes with os.fsdecode first")
        require(Path(argv[0]).is_absolute(), "absolute executable required; no shell/PATH lookup")
        matches = [role for role, value in self.binding["targets"].items()
                   if value["path"] == argv[0]]
        require(len(matches) == 1, "target is not an unambiguous frozen comparison arm")
        require(all(type(k) is str and type(v) is str and k and "=" not in k
                    and "\0" not in k + v for k, v in environment.items()),
                "environment must be complete string key/value entries")
        self.local_path(cwd)
        self.local_path(root)
        require(Path(cwd).is_absolute() and Path(cwd).is_dir(), "absolute existing cwd required")
        parent = Path(root).resolve() / "native-usage"
        try:
            parent.mkdir(mode=0o700)
        except FileExistsError:
            pass
        info = parent.lstat()
        require(stat.S_ISDIR(info.st_mode) and stat.S_IMODE(info.st_mode) == 0o700
                and info.st_uid == os.geteuid(), "native evidence directory must be owner-private700")
        folder = parent / run_id
        folder.mkdir(mode=0o700)  # No reuse or replacement of prior attempts.
        return Invocation(self, list(argv), str(cwd), environment, folder,
                          matches[0], before)


class Invocation:
    def __init__(self, owner, argv, cwd, environment, folder, arm, before):
        self.owner, self.argv, self.cwd = owner, argv, os.path.realpath(cwd)
        self.environment, self.before = dict(environment), before
        self.receipt = folder / "inner.json"
        self.launch_command = [owner.binding["helper"]["path"], "--receipt", str(self.receipt),
                               "--", *argv]
        self.expected_argv = [os.fsencode(value) for value in argv]
        self.expected_environment = sorted(os.fsencode(k) + b"=" + os.fsencode(v)
                                           for k, v in environment.items())
        self.start_record = {
            "mode": "native004-prototype-opt-in", "new_matrix_id": owner.binding["new_matrix_id"],
            "comparison_binding_sha256": owner.binding_sha256, "arm": arm,
            "frozen_binding": owner.binding, "resolved_paths_before": before,
            "sidecar": str(self.receipt), "requested_argv_bytes_sha256": hashed(
                b"\0".join(self.expected_argv) + b"\0"),
            "requested_environment_bytes_sha256": hashed(
                b"\0".join(self.expected_environment) + b"\0"),
            "requested_cwd_bytes_sha256": hashed(os.fsencode(cwd)),
            "effective_cwd_bytes_sha256": hashed(os.fsencode(self.cwd)),
            "validated_alternate_view": False, "resource_metric_qualified": False,
            "performance_qualified": False,
            "target_parent_scope": "frozen-source fork provenance; not independent post-exit proc proof",
            "cpu_scope": "nested alternate target/waited-descendant CPU; never add to outer CPU",
            "rss_scope": "raw target wait4 with small native preexec floor; no subtraction or aggregate tree claim",
            "wall_scope": "inner fork-through-wait4; outer TOTAL invocation wall remains authoritative",
            "admission_scope": "hashing and private-directory setup precede original outer timer",
            "process_tree_scope": "outer group guard required; escaped descendants unproved",
            "pass_fds_supported": False}

    def finish(self, outer):
        result = dict(self.start_record)
        errors, inner = [], None
        try:
            require(self.owner.verify() == self.before, "binding resolution changed during command")
            data = private_receipt(self.receipt)
            result["sidecar_sha256"] = hashed(data)
            inner = strict_json(data)
            keys(inner, RECEIPT_KEYS, "complete native004 receipt")
            require(type(inner["schema"]) is int and inner["schema"] == 1
                    and inner["prototype"] is True and inner["qualification_accepted"] is False
                    and inner["require_outer_runner_completion"] is True
                    and inner["descendants_complete"] is None, "sidecar protocol/scope differs")
            for name in ("supervisor_pid", "target_pid", "process_group", "session"):
                scalar(inner[name], name, integer=True, positive=True)
            require(inner["supervisor_pid"] == outer["launch_pid"]
                    == inner["process_group"] == inner["session"]
                    and inner["target_pid"] not in (inner["supervisor_pid"], outer["launch_parent_pid"])
                    and outer["launch_parent_pid"] == os.getpid(), "PID/session/parent binding differs")
            raw = inner["raw_wait_status"]
            scalar(raw, "raw wait status", integer=True)
            require(raw <= 65535, "raw wait status out of range")
            exited = os.WEXITSTATUS(raw) if os.WIFEXITED(raw) else None
            signaled = os.WTERMSIG(raw) if os.WIFSIGNALED(raw) else None
            core = bool(os.WCOREDUMP(raw)) if signaled is not None else False
            require((exited is not None and raw == exited << 8) or
                    (signaled is not None and raw == (signaled | (128 if core else 0))),
                    "unsupported/noncanonical wait status")
            require((inner["exit_code"] is None or type(inner["exit_code"]) is int)
                    and (inner["term_signal"] is None or type(inner["term_signal"]) is int)
                    and type(inner["core_dumped"]) is bool
                    and (inner["exit_code"], inner["term_signal"], inner["core_dumped"]) ==
                    (exited, signaled, core), "decoded status differs")
            require(type(outer["status"]) is int and os.waitstatus_to_exitcode(raw) == outer["status"],
                    "target status differs from actual outer status")
            scalar(inner["exec_errno"], "exec errno", integer=True)
            status = ("exec-failed" if inner["exec_errno"] else "target-signaled"
                      if signaled is not None else "target-exited-zero" if exited == 0 else "target-failed")
            require(inner["status"] == status and (not inner["exec_errno"] or exited == 127),
                    "exec/status classification differs")
            require(type(outer["launch_raw_wait_status"]) is int and
                    os.waitstatus_to_exitcode(outer["launch_raw_wait_status"]) == outer["status"],
                    "outer raw wait status differs")
            require(inner["inner_clock"] == outer["elapsed_clock"] == "CLOCK_MONOTONIC_RAW",
                    "raw elapsed clocks required")
            scalar(inner["inner_wall_seconds"], "inner wall")
            scalar(inner["supervisor_resident_before_fork_kib"], "preexec resident", integer=True)
            for view in ("inner_wait4_target", "supervisor_self_before_fork", "supervisor_self_after_wait"):
                keys(inner[view], USAGE_KEYS, view)
                for key, value in inner[view].items():
                    scalar(value, view + "." + key, integer=key == "maxrss_kib")
            for key in ("seconds", "user_seconds", "system_seconds", "peak_individual_rss_kib"):
                scalar(outer[key], "outer." + key, integer=key.endswith("rss_kib"))
            require(inner["inner_wall_seconds"] <= outer["seconds"], "inner interval exceeds outer total")
            require(byte_vector(inner["argv_bytes"]) == self.expected_argv
                    and sorted(byte_vector(inner["environment_bytes"])) == self.expected_environment
                    and byte_text(inner["cwd_bytes"]) == os.fsencode(self.cwd),
                    "target argv/environment/cwd byte binding differs")
            require(inner["byte_encoding"] == "JSON U+0001..U+00ff map to original bytes"
                    and type(inner["rss_scope"]) is str and type(inner["wall_scope"]) is str
                    and type(inner["exec_errno_scope"]) is str, "byte/scope metadata differs")
            # Even a complete, correct sidecar cannot rescue a failed outer run.
            require(outer["outcome"] == "completed" and outer["status"] == 0
                    and outer["incomplete"] is False and not outer.get("unfinished_descendant_pids")
                    and not outer["contaminated"] and inner["exec_errno"] == 0
                    and inner["status"] == "target-exited-zero", "outer/target not valid for alternate view")
        except (OSError, ValueError, TypeError, KeyError, OverflowError, RecursionError) as error:
            errors.append(str(error))
        result["validation_errors"] = errors
        result["validated_alternate_view"] = not errors
        # Invalid diagnostics remain in the private original sidecar, never a
        # superficially complete application resource observation in the journal.
        if not errors:
            result["inner_usage"] = {name: inner[name] for name in (
                "supervisor_pid", "target_pid", "inner_wall_seconds", "inner_clock",
                "inner_wait4_target", "supervisor_self_before_fork", "supervisor_self_after_wait",
                "supervisor_resident_before_fork_kib")}
        return result

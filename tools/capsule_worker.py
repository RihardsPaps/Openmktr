#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Explicit fixed-workspace immutable-capsule worker client (prototype).

Normal conversion must acquire compatible capsule advice before startup.
Requests always evaluate current Makefiles and recheck mutable authorities.
No input is read from the request's stdin. Close terminates the worker.
Opt in via lifecycle_diagnostics for actual update and reconcile receipts.
"""
import math
import os
from pathlib import Path
import struct
import subprocess
import time


def fields(values):
    return b"".join(part for value in values for part in (struct.pack("<Q", len(value)), value))


def decode(data):
    result = []
    offset = 0
    while offset < len(data):
        if len(data) - offset < 8:
            raise ValueError("short worker field header")
        count, = struct.unpack_from("<Q", data, offset)
        offset += 8
        if count > len(data) - offset:
            raise ValueError("short worker field")
        result.append(data[offset:offset + count])
        offset += count
    return result


_STATUS_FIELDS = {"Uid", "Gid", "Groups", "CapInh", "CapPrm", "CapEff",
                  "CapBnd", "CapAmb", "NoNewPrivs", "Seccomp", "Seccomp_filters",
                  "Cpus_allowed_list", "Mems_allowed_list"}
_NAMESPACES = ["mnt", "user", "net", "pid", "pid_for_children", "uts", "cgroup",
               "ipc", "time", "time_for_children"]


def _fixed_environment(environment):
    names = {"ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS", "MSAN_OPTIONS",
             "TSAN_OPTIONS", "LLVM_PROFILE_FILE", "MUSL_LOCPATH", "LOCPATH",
             "GCONV_PATH"}
    return tuple(sorted((key, value) for key, value in environment.items()
                        if key in names or key.startswith(("LD_", "DYLD_", "MALLOC_"))))


def _caller_profile():
    # Umask is carried separately and applied fresh in the request child.
    status = Path("/proc/self/status").read_text().splitlines()
    selected = [line for line in status if line.partition(":")[0] in _STATUS_FIELDS]
    namespaces = []
    for name in _NAMESPACES:
        try:
            namespaces.append(os.readlink("/proc/self/ns/" + name))
        except FileNotFoundError:
            namespaces.append("missing")
    return (tuple(selected), Path("/proc/self/limits").read_bytes(),
            os.getpriority(os.PRIO_PROCESS, 0), os.sched_getscheduler(0),
            tuple(namespaces))


def _umask():
    for line in Path("/proc/self/status").read_text().splitlines():
        if line.startswith("Umask:"):
            return int(line.partition(":")[2].strip(), 8)
    raise RuntimeError("capsule worker requires a readable Linux process umask")


def _identity(metadata):
    return (metadata.st_dev, metadata.st_ino, metadata.st_mode, metadata.st_size,
            metadata.st_mtime_ns, metadata.st_ctime_ns)


def _lifecycle(raw, result, *, parent, sequence, reconcile):
    values = decode(raw)
    if len(values) != 19 or values[0] != b"capsule-worker-lifecycle-v1":
        raise RuntimeError("invalid capsule lifecycle response")

    def number(value):
        if value and (not value.isdigit() or len(value) > 20 or
                      str(int(value)).encode() != value):
            raise RuntimeError("invalid capsule lifecycle ordinal, PID or count")
        return int(value) if value else None

    request, producer = map(number, values[1:3])
    related, child, converter, status = map(number, values[4:8])
    operation = "reconcile" if reconcile else "update"
    refused = result["admission"] == "refused-before-conversion"
    if (request != sequence or producer != parent or producer <= 0 or
            values[3] != operation.encode() or
            (related is not None and (not reconcile or not 0 < related < request)) or
            (child is None) != (reconcile or refused) or
            (child is None) != (status is None) or
            (child is not None and (child <= 0 or child == parent or status != result["returncode"])) or
            (converter is not None and converter != child)):
        raise RuntimeError("inconsistent capsule lifecycle request or converter")

    publication = values[8].decode("ascii")
    directory, identity = os.fsdecode(values[9]), values[10].decode("ascii")
    stage, unit = (value.decode("ascii") for value in values[11:13])
    count = number(values[13])
    if ((publication == "not-run") != (child is None) or
            publication not in {"not-run", "unobserved", "not-attempted", "failed", "activated"} or
            (publication in {"not-attempted", "failed", "activated"} and converter is None) or
            bool(directory) != bool(identity) or
            (directory and result["published_generation"] not in ("", directory)) or
            stage not in {"not-run", "unobserved", "inapplicable", "not-staged", "staged"} or
            (child is None and stage != "not-run") or
            unit not in {"", "typed-dirty-pages", "legacy-staged-roots"} or
            bool(unit) != (count is not None) or
            (unit and (stage != "staged" or count != result["delta_roots"])) or
            (unit == "typed-dirty-pages" and result["admission"] not in {"adopted", "unchanged"})):
        raise RuntimeError("inconsistent capsule lifecycle publication or delta")

    names = ("implicit_reconcile_seconds", "monitor_begin_seconds",
             "converter_wait_seconds", "parent_followup_seconds", "reconcile_seconds")
    seconds = {name: float(value) for name, value in zip(names, values[14:]) if value}
    if (any(not math.isfinite(value) or value < 0 for value in seconds.values()) or
            any((name in seconds) != (child is not None) for name in names[2:4]) or
            ("reconcile_seconds" in seconds and not reconcile) or
            (reconcile and not refused and "reconcile_seconds" not in seconds)):
        raise RuntimeError("inconsistent capsule lifecycle durations")
    return dict(schema="capsule-worker-lifecycle-v1", operation=operation, request_id=request,
                parent_pid=producer, related_update=related, child_pid=child,
                useful_converter_pid=converter, child_exit=status, publication=publication,
                selected_generation=directory or None, manifest_identity=identity or None,
                base_generation=result["base_generation"],
                adopted_generation=result["adopted_generation"],
                delta_stage=stage, delta_unit=unit or None, delta_count=count, phases=seconds)


class CapsuleWorker:
    def __init__(self, binary, directory, advice=".kati_capsules",
                 monitor_root=None, *, allow_ordinary=False, lifecycle_diagnostics=False):
        start = time.monotonic()
        self.caller_profile = _caller_profile()
        self.loader_environment = _fixed_environment(os.environ)
        self.diagnostics = b""
        self.shutdown_seconds = None
        self.binary = str(Path(binary).resolve())
        self.directory = str(Path(directory).resolve())
        self.advice = advice
        self.monitor_root = monitor_root
        self.allow_ordinary = allow_ordinary
        self.lifecycle_diagnostics = lifecycle_diagnostics
        self.lifecycle_sequence = 0
        owner = os.stat(self.directory)
        self.workspace_identity = (owner.st_dev, owner.st_ino)
        self.binary_identity = _identity(os.stat(self.binary))
        self.resident_generation = "0"
        supervisor_env = dict(os.environ)
        supervisor_env.pop("OMKTR_WORKER_MONITOR_ROOT", None)
        if monitor_root is not None:
            supervisor_env["OMKTR_WORKER_MONITOR_ROOT"] = os.fspath(monitor_root)
        self.process = subprocess.Popen(
            [self.binary, "--internal-capsule-worker-auto" if allow_ordinary
             else "--internal-capsule-worker",
             str(Path(self.directory) / advice)], cwd=self.directory,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            env=supervisor_env)
        try:
            ready = decode(self._read())
        except BaseException as error:
            self.close()
            raise RuntimeError("capsule worker startup failed: " +
                               self.diagnostics.decode(errors="replace")) from error
        if not ((not allow_ordinary and len(ready) == 3 and
                 ready[0] == b"capsule-worker-ready-v3") or
                (allow_ordinary and len(ready) == 4 and
                 ready[0] == b"capsule-worker-ready-v4" and ready[3] in
                 (b"typed-resident", b"legacy-resident", b"ordinary-missing-seed",
                  b"ordinary-unverified-seed", b"ordinary-checked-envelope-no-supported-set"))):
            self.close()
            raise RuntimeError("invalid worker startup")
        self.readiness = ready[3].decode("ascii") if allow_ordinary else "legacy-protocol"
        self.delta_mode = self.readiness.startswith("ordinary-")
        self.startup_seconds = time.monotonic() - start
        self.acquisition_seconds = float(ready[1])
        self.worker_profile = ready[2]

    def _read(self):
        def exact(count):
            data = self.process.stdout.read(count)
            if len(data) != count:
                raise RuntimeError("capsule worker closed its response stream")
            return data
        size, = struct.unpack(">I", exact(4))
        if size > 65 * 1024 * 1024:
            raise RuntimeError("oversized capsule worker response")
        return exact(size)

    def request(self, arguments, env=None, *, _acquire=False, update=False,
                base_generation=None, _reconcile=False,
                execution_status="unknown"):
        start = time.monotonic()
        environment = os.environ if env is None else env
        if _caller_profile() != self.caller_profile:
            raise RuntimeError("caller process profile changed; restart capsule worker")
        if _fixed_environment(environment) != self.loader_environment:
            raise RuntimeError("loader/runtime options changed; restart capsule worker")
        try:
            owner = os.stat(self.directory, follow_symlinks=False)
            stable = ((owner.st_dev, owner.st_ino) == self.workspace_identity and
                      str(Path(self.directory).resolve()) == self.directory and
                      _identity(os.stat(self.binary, follow_symlinks=False)) ==
                      self.binary_identity)
        except OSError:
            stable = False
        if not stable:
            raise RuntimeError("capsule workspace/executable changed; restart")
        if sum(bool(option) for option in (_acquire, update, _reconcile)) > 1:
            raise ValueError("worker request modes are mutually exclusive")
        ordinary = getattr(self, "readiness", "").startswith("ordinary-")
        versioned = update or _reconcile
        if ordinary and not versioned:
            raise ValueError("ordinary worker requires update/reconcile requests")
        if execution_status not in {"succeeded", "failed", "interrupted", "unknown"}:
            raise ValueError("invalid execution status")
        base = self.resident_generation if base_generation is None else str(base_generation)
        if (versioned or _acquire) and base != self.resident_generation:
            raise ValueError("stale capsule resident generation")
        diagnostic = versioned and getattr(self, "lifecycle_diagnostics", False)
        if versioned:
            operation = b"reconcile" if _reconcile else b"update"
            schema = b"capsule-worker-" + operation + (b"-v2" if diagnostic else b"-v1")
        else:
            schema = b"capsule-worker-acquire-v1" if _acquire else b"capsule-worker-request-v2"
        request_fields = [
            schema,
            os.fsencode(self.directory),
            fields([os.fsencode(arg) for arg in arguments]),
            fields([os.fsencode(key + "=" + value)
                    for key, value in environment.items()]),
            self.worker_profile, str(_umask()).encode()]
        if versioned:
            request_fields.append(base.encode("ascii"))
        if _reconcile:
            request_fields.append(execution_status.encode("ascii"))
        payload = fields(request_fields)
        self.process.stdin.write(struct.pack(">I", len(payload)) + payload)
        self.process.stdin.flush()
        response = decode(self._read())
        if diagnostic:
            schemas = {19: b"capsule-worker-response-v4"}
        elif versioned:
            schemas = {17: b"capsule-worker-response-v2", 18: b"capsule-worker-response-v3"}
        else:
            schemas = {8: b"capsule-worker-response-v1"}
        if not response or schemas.get(len(response)) != response[0]:
            raise RuntimeError("invalid worker response")
        result = {"returncode": int(response[1]),
                "worker_seconds": float(response[2]),
                "user_seconds": float(response[3]),
                "system_seconds": float(response[4]),
                "maxrss_kib": int(response[5]),
                "stdout": response[6], "stderr": response[7],
                "wall_seconds": time.monotonic() - start}
        if versioned:
            response_base = response[8].decode("ascii")
            adopted = response[10].decode("ascii")
            admission = response[11].decode("ascii")
            allowed = {"refused-before-conversion"}
            if _reconcile:
                allowed.add("ordinary-reconciled" if ordinary else "reconciled-unchecked")
            else:
                allowed.update(("not-staged", "refused"))
                allowed.update(("ordinary",) if ordinary else ("adopted", "unchanged"))
            expected = str(int(base) + 1) if admission in {"adopted", "ordinary"} else base
            if response_base != base or admission not in allowed or adopted != expected:
                raise RuntimeError("invalid capsule update admission")
            result.update(base_generation=response_base,
                          published_generation=os.fsdecode(response[9]),
                          adopted_generation=adopted, admission=admission,
                          delta_bytes=int(response[12]),
                          delta_roots=int(response[13]),
                          delta_values=int(response[14]),
                          delta_atoms=int(response[15]),
                          delta_tuples=int(response[16]),
                          admission_detail=(response[17].decode("ascii")
                                            if len(response) >= 18 else ""))
            if diagnostic:
                sequence = self.lifecycle_sequence + 1
                result["lifecycle"] = _lifecycle(
                    response[18], result, parent=self.process.pid,
                    sequence=sequence, reconcile=_reconcile)
                if (_reconcile and admission != "refused-before-conversion" and
                        result["admission_detail"] != execution_status):
                    raise RuntimeError("worker changed the caller's execution report")
                self.lifecycle_sequence = sequence
            self.resident_generation = adopted
            # Refresh can reconcile a verified publication without replaying
            # Main, even when the converter exited unsuccessfully afterward.
            completed_publication = (admission == "refused" and
                                     bool(result["published_generation"]) and
                                     result["admission_detail"].partition(":")[0] ==
                                     "conversion-exit-after-publication")
            if (update and len(response) >= 18 and
                    admission != "refused-before-conversion" and
                    (result["returncode"] == 0 or completed_publication)):
                self.delta_mode = True
        return result

    def close(self):
        if self.shutdown_seconds is not None:
            return
        start = time.monotonic()
        # communicate closes the request pipe and drains both response streams.
        try:
            _, self.diagnostics = self.process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.terminate()
            try:
                _, self.diagnostics = self.process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                _, self.diagnostics = self.process.communicate(timeout=5)
        self.shutdown_seconds = time.monotonic() - start

    def refresh(self, arguments, env=None, base_generation=None,
                execution_status="unknown"):
        """Reconcile an adopted delta or use the legacy replacement worker.

        Delta reconciliation expires external facts without running Main;
        the next request validates them ordinarily. Execution status is only a
        report, never a reusable success receipt. Legacy workers retain the
        explicit acquisition and checked replacement policy.
        """
        if self.delta_mode:
            result = self.request(arguments, env=env, _reconcile=True,
                                  base_generation=base_generation,
                                  execution_status=execution_status)
            if result["admission"] not in {"reconciled-unchecked", "ordinary-reconciled"}:
                raise RuntimeError("capsule reconciliation was refused")
            result.update(ordinary_validation_required=True,
                          execution_status=execution_status)
            return result
        start = time.monotonic()
        if not arguments or arguments[0] != "--emit-ninja=." or any(
                arg.startswith("-C") or arg == "-" for arg in arguments):
            raise ValueError("refresh requires fixed-workspace Ninja conversion")
        # A normal external process sees the last graph-only publication, not
        # this parent's leased seed. Acquire in a checked fresh session fork so
        # unchanged owned records remain available, then replace the parent.
        acquired = self.request(arguments, env=env, _acquire=True,
                                base_generation=base_generation, execution_status=execution_status)
        if acquired["returncode"]:
            raise RuntimeError("capsule refresh generation failed: " +
                               acquired["stderr"].decode(errors="replace"))
        replacement = CapsuleWorker(self.binary, self.directory, self.advice,
                                    self.monitor_root, allow_ordinary=self.allow_ordinary,
                                    lifecycle_diagnostics=self.lifecycle_diagnostics)
        if (replacement.workspace_identity != self.workspace_identity or
                replacement.binary_identity != self.binary_identity):
            replacement.close()
            raise RuntimeError("capsule refresh workspace/executable changed; restart")
        self.close()
        shutdown = self.shutdown_seconds
        diagnostics = self.diagnostics
        retired_status = self.process.returncode
        self.__dict__.update(replacement.__dict__)
        if retired_status:
            raise RuntimeError("retired capsule worker failed: " +
                               diagnostics.decode(errors="replace"))
        return {"wall_seconds": time.monotonic() - start,
                "generation_seconds": acquired["wall_seconds"], "startup_seconds": self.startup_seconds,
                "generation_user_seconds": acquired["user_seconds"],
                "generation_system_seconds": acquired["system_seconds"],
                "generation_maxrss_kib": acquired["maxrss_kib"],
                "old_shutdown_seconds": shutdown,
                "stdout": acquired["stdout"], "stderr": acquired["stderr"],
                "retired_diagnostics": diagnostics}

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

# Explicit harness adapter: the published directory is a transaction receipt,
# whereas the reconciliation base is the parent's resident revision.
W05_RESPONSE_SCHEMA = "w05-update-v1"


class W05Worker:
    def __init__(self, binary, directory, advice=".kati_capsules",
                 monitor_root=None, *, lifecycle_diagnostics=False,
                 measure_lifecycle=False):
        self.worker = CapsuleWorker(binary, directory, advice, monitor_root,
                                    allow_ordinary=True,
                                    lifecycle_diagnostics=lifecycle_diagnostics)
        self.publication = None
        self.revision = None
        self.lifecycle = None
        if measure_lifecycle:
            # Client intervals are disjoint calls. Startup includes acquisition;
            # server phases nested within calls must not be added to them.
            self.lifecycle = dict(
                scope="capsule-worker-client-partial-v1", complete_cost=False,
                readiness=self.worker.readiness,
                startup_seconds=self.worker.startup_seconds,
                request_seconds=0.0, reconcile_seconds=0.0,
                shutdown_seconds=None, requests=0, reconciliations=0,
                failed_requests=0, failed_reconciliations=0,
                partitioned_requests=0, unpartitioned_requests=0,
                partitioned_request_seconds=0.0, converter_wait_seconds=0.0,
                parent_followup_seconds=0.0, other_request_seconds=0.0)

    def __getattr__(self, name):
        return getattr(self.worker, name)

    @staticmethod
    def _adapt(result):
        result["cache_admission"] = result["admission"]
        # These nested measurements overlap wall_seconds; missing phases stay
        # absent, not silently reported as zero.
        result["costs"] = {key: result[key] for key in
                           ("worker_seconds", "user_seconds", "system_seconds")
                           if key in result}
        return result

    def _record_request_partition(self, result, elapsed):
        # Native wait and follow-up are sequential subintervals of the
        # enclosing client call. All other time stays in one remainder; do not
        # add converter-internal timings to the inclusive wait interval.
        trace = result.get("lifecycle")
        phases = trace.get("phases", {}) if trace else {}
        wait = phases.get("converter_wait_seconds")
        followup = phases.get("parent_followup_seconds")
        if (not trace or trace.get("child_pid") is None or wait is None or
                followup is None or not math.isfinite(elapsed) or
                not math.isfinite(wait) or not math.isfinite(followup) or
                wait < 0 or followup < 0 or wait + followup > elapsed):
            self.lifecycle["unpartitioned_requests"] += 1
            return
        self.lifecycle["partitioned_requests"] += 1
        self.lifecycle["partitioned_request_seconds"] += elapsed
        self.lifecycle["converter_wait_seconds"] += wait
        self.lifecycle["parent_followup_seconds"] += followup
        self.lifecycle["other_request_seconds"] += elapsed - wait - followup

    def request(self, arguments, env=None):
        start = time.monotonic() if self.lifecycle is not None else 0.0
        result = None
        try:
            result = self.worker.request(arguments, env=env, update=True)
        finally:
            if self.lifecycle is not None:
                elapsed = time.monotonic() - start
                self.lifecycle["requests"] += 1
                self.lifecycle["failed_requests"] += result is None or bool(result["returncode"])
                self.lifecycle["request_seconds"] += elapsed
                self._record_request_partition(result or {}, elapsed)
        readiness = getattr(self.worker, "readiness", "")
        ordinary = isinstance(readiness, str) and readiness.startswith("ordinary-")
        if (result["published_generation"] or
                not ordinary):
            self.publication = result["published_generation"]
        self.revision = result["adopted_generation"]
        return self._adapt(result)

    def refresh(self, arguments, env=None, base_generation=None,
                execution_status="unknown"):
        if (self.revision is None or not self.publication or
                base_generation != self.publication):
            raise ValueError("refresh does not match the last publication receipt")
        start = time.monotonic() if self.lifecycle is not None else 0.0
        result = None
        try:
            result = self.worker.refresh(arguments, env=env,
                                         base_generation=self.revision,
                                         execution_status=execution_status)
        finally:
            if self.lifecycle is not None:
                self.lifecycle["reconciliations"] += 1
                self.lifecycle["failed_reconciliations"] += result is None or bool(result["returncode"])
                self.lifecycle["reconcile_seconds"] += time.monotonic() - start
        return self._adapt(result)

    def close(self):
        try:
            return self.worker.close()
        finally:
            if self.lifecycle is not None:
                self.lifecycle["shutdown_seconds"] = self.worker.shutdown_seconds

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

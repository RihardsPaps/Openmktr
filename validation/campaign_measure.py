#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Evidence accounting for the local Aggressive performance campaign.

No GNU tools are required. Confidence bounds concern the population median of
independent paired ratios, not every invocation or simultaneous per-cell bounds.
"""

import hashlib
import json
import math
import os
from pathlib import Path
import select
import re
import signal
import stat
import statistics
import subprocess
import tempfile
import time
import uuid

try:
    import fcntl
except ImportError:  # Reports/statistics can also be inspected on Windows.
    fcntl = None


def digest(path):
    with Path(path).open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def elapsed_clock():
    """Use the unslewed Linux clock; retain fallback identity in each record."""
    if hasattr(time, 'CLOCK_MONOTONIC_RAW'):
        return time.clock_gettime(time.CLOCK_MONOTONIC_RAW)
    return time.perf_counter()


def atomic_json(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    data = json.dumps(obj, indent=2, sort_keys=True, allow_nan=False) + "\n"
    descriptor, temporary = tempfile.mkstemp(prefix=path.name + ".", dir=path.parent)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, path)
        if os.name == "posix":
            descriptor = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(descriptor)
            finally:
                os.close(descriptor)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def append_jsonl(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    data = json.dumps(obj, sort_keys=True, allow_nan=False) + "\n"
    with path.open("a", encoding="utf-8") as output:
        if fcntl:
            fcntl.flock(output, fcntl.LOCK_EX)
        output.write(data)
        output.flush()
        os.fsync(output.fileno())


def _positive(value):
    return (isinstance(value, (int, float)) and not isinstance(value, bool)
            and math.isfinite(value) and value > 0)


def median_ratio_interval(ratios):
    """Conservative two-sided >=95% exact binomial/order-statistic interval.

    At seven pairs the finite interval is [minimum, maximum] (98.4375%
    coverage). Small samples are deliberately not granted bootstrap precision.
    Ties make coverage conservative. Fewer than seven pairs never qualify.
    """
    values = list(ratios)
    if any(not _positive(value) for value in values):
        raise ValueError("ratios must be finite positive numbers")
    values.sort()
    count = len(values)
    lower = upper = coverage = None
    rank = 0
    tail = 0
    for index in range(1, count // 2 + 1):
        tail += math.comb(count, index - 1)
        if 40 * tail <= 2 ** count:  # Each tail <= .025, without rounding.
            rank = index
            coverage = 1 - 2 * tail / 2 ** count
        else:
            break
    if rank:
        lower, upper = values[rank - 1], values[count - rank]
    return {"pairs": count, "median_ratio": statistics.median(values) if count else None,
            "ratio_lower_95": lower, "ratio_upper_95": upper,
            "confidence_coverage": coverage,
            "interval_method": "exact-binomial-median-order-statistic",
            "parity_passed": count >= 7 and upper is not None and upper <= 1,
            "supported_superiority": count >= 7 and upper is not None and upper < 1}


def paired_summary(rows, expected_cells, samples, warmups=None):
    """Fail closed on missing cells, duplicate arms and invalid evidence.

    Sample IDs need not start at zero (warmups may share the global sequence),
    but both arms must have the same IDs and exactly the frozen sample count.
    """
    expected = [tuple(cell) for cell in expected_cells]
    errors = []
    if not isinstance(samples, int) or isinstance(samples, bool) or samples < 7:
        errors.append("qualification requires a frozen count of at least seven pairs")
    if not expected or len(set(expected)) != len(expected):
        errors.append("expected cells must be nonempty and unique")
    groups = {key: {} for key in expected}
    warm_groups = {key: {} for key in expected}
    cell_errors = {key: [] for key in expected}
    if warmups is not None and (type(warmups) is not int or warmups < 0):
        errors.append("warmup count must be a nonnegative integer")
    for row in rows:
        key = tuple(row.get(name) for name in ("project", "jobs", "scenario"))
        if key not in groups:
            errors.append("unexpected cell: " + repr(key))
            continue
        problems = cell_errors[key]
        if row.get("warmup") is True:
            sample, variant = row.get("sample"), row.get("variant")
            if (type(sample) is not int or sample < 0
                    or variant not in ("baseline", "candidate")):
                problems.append("invalid warmup sample ID or variant")
                continue
            pair = warm_groups[key].setdefault(sample, {})
            if variant in pair:
                problems.append(f"duplicate warmup arm: sample {sample}, {variant}")
            pair[variant] = row
            if (type(row.get("status")) is not int or row["status"] != 0
                    or row.get("verified") is not True or not _positive(row.get("seconds"))
                    or row.get("incomplete") or row.get("cancelled")
                    or row.get("contaminated") or row.get("excluded_reason")):
                problems.append("failed or incomplete warmup")
            continue
        if row.get("warmup") is not False:
            problems.append("missing/invalid warmup marker")
            continue
        sample, variant = row.get("sample"), row.get("variant")
        if (not isinstance(sample, int) or isinstance(sample, bool) or sample < 0
                or variant not in ("baseline", "candidate")):
            problems.append("invalid sample ID or variant")
            continue
        pair = groups[key].setdefault(sample, {})
        if variant in pair:
            problems.append(f"duplicate arm: sample {sample}, {variant}")
            continue
        pair[variant] = row
        if (type(row.get("status")) is not int or row["status"] != 0
                or row.get("verified") is not True or not _positive(row.get("seconds"))
                or row.get("contaminated") or row.get("excluded_reason")
                or row.get("incomplete") or row.get("cancelled")):
            problems.append(f"invalid evidence: sample {sample}, {variant}")
    cells = []
    for key in expected:
        pairs, problems = groups[key], cell_errors[key]
        warm = warm_groups[key]
        if any(set(pair) != {"baseline", "candidate"} for pair in warm.values()):
            problems.append("unpaired warmup")
        if type(warmups) is int and warmups >= 0:
            if set(warm) != set(range(warmups)):
                problems.append("warmup IDs do not match the frozen cohort")
            if type(samples) is int and set(pairs) != set(range(warmups, warmups + samples)):
                problems.append("measured IDs do not match the frozen cohort")
        if len(pairs) != samples:
            problems.append(f"expected {samples} pairs, found {len(pairs)}")
        complete = [pair for pair in pairs.values() if set(pair) == {"baseline", "candidate"}]
        if len(complete) != len(pairs):
            problems.append("unpaired measurement")
        valid = [pair for pair in complete if all(
            type(row.get("status")) is int and row["status"] == 0
            and row.get("verified") is True and _positive(row.get("seconds"))
            for row in pair.values())]
        ratios = []
        for pair in valid:
            ratio = pair["candidate"]["seconds"] / pair["baseline"]["seconds"]
            if not _positive(ratio):
                problems.append("paired ratio overflow/underflow")
            else:
                ratios.append(ratio)
        result = median_ratio_interval(ratios)
        result.update(zip(("project", "jobs", "scenario"), key))
        result.update(errors=problems, paired_ratios=ratios,
                      baseline_median_seconds=statistics.median(
                          pair["baseline"]["seconds"] for pair in valid) if valid else None,
                      candidate_median_seconds=statistics.median(
                          pair["candidate"]["seconds"] for pair in valid) if valid else None)
        if problems or errors:
            result.update(parity_passed=False, supported_superiority=False)
        cells.append(result)
    return {"cells": cells, "errors": errors,
            "qualification_passed": not errors and bool(cells)
            and all(cell["parity_passed"] for cell in cells)}


def audit_command_journal(path):
    """Reject interrupted attempts even if a later retry produced sample rows.

    A durable start without one matching successful completion is incomplete
    evidence. A new cohort must retain and explain that attempt separately.
    """
    errors, starts, completed = [], {}, {}
    try:
        text = Path(path).read_text(encoding="utf-8")
        if not text or not text.endswith("\n"):
            errors.append("missing or truncated command journal")
        rows = [json.loads(line) for line in text.splitlines()]
    except (OSError, ValueError) as error:
        return {"valid": False, "errors": [str(error)], "started": 0, "completed": 0}
    for row in rows:
        if not isinstance(row, dict) or not isinstance(row.get("id"), str) or not row["id"]:
            errors.append("invalid command record identity")
            continue
        run_id, event = row["id"], row.get("event")
        if event == "start":
            if run_id in starts:
                errors.append("duplicate command start: " + run_id)
            starts[run_id] = row
        elif event == "complete":
            if run_id in completed:
                errors.append("duplicate command completion: " + run_id)
            completed[run_id] = row
            if run_id not in starts:
                errors.append("completion without preceding start: " + run_id)
            elif any(row.get(key) != starts[run_id].get(key)
                     for key in ("command", "cwd", "category", "log")):
                errors.append("changed command identity: " + run_id)
            if (row.get("outcome") != "completed" or type(row.get("status")) is not int
                    or row["status"] != 0 or row.get("incomplete") is not False
                    or not _positive(row.get("seconds"))):
                errors.append("failed/incomplete command: " + run_id)
        else:
            errors.append("unknown command event: " + str(event))
    if set(starts) != set(completed):
        errors.append("unmatched command starts/completions")
    return {"valid": not errors, "errors": errors,
            "started": len(starts), "completed": len(completed)}


class MeasurementLock:
    """One host-wide advisory lane: shared development or exclusive timing.

    All campaign processes must use the same physical backing file. The /tmp
    default coordinates only one host namespace. Containers must instead mount
    the shared control volume and pass e.g. /control/measurement.lock. Hold the
    shared lock for preparation/builds too, not merely measured commands.
    """

    def __init__(self, exclusive=False, path="/tmp/openmktr-performance-campaign.lock",
                 blocking=True):
        self.path = Path(path)
        self.exclusive = exclusive
        self.blocking = blocking
        self.file = None

    def __enter__(self):
        if fcntl is None:
            raise RuntimeError("campaign workload locks require POSIX flock")
        self.file = self.path.open("a+")
        flags = fcntl.LOCK_EX if self.exclusive else fcntl.LOCK_SH
        try:
            fcntl.flock(self.file, flags | (0 if self.blocking else fcntl.LOCK_NB))
        except BaseException:
            self.file.close()
            self.file = None
            raise
        return self

    def __exit__(self, *unused):
        fcntl.flock(self.file, fcntl.LOCK_UN)
        self.file.close()
        self.file = None


def evict_linux_caches():
    """Evict guest page/inode/dentry caches; never claim host-storage coldness."""
    if not hasattr(os, "sync"):
        raise RuntimeError("Linux cache eviction is unavailable")
    os.sync()
    try:
        Path("/proc/sys/vm/drop_caches").write_text("3\n", encoding="ascii")
    except OSError as error:
        raise RuntimeError("Linux cache eviction failed; cold scenario is unmeasured") from error


def preflight(root=None):
    """Read available Linux telemetry without load generation or cache changes."""
    paths = {"memory": "/proc/meminfo", "load": "/proc/loadavg",
             "mountinfo": "/proc/self/mountinfo", "swap": "/proc/swaps",
             "cpu_pressure": "/proc/pressure/cpu", "memory_pressure": "/proc/pressure/memory",
             "io_pressure": "/proc/pressure/io", "cpu_max": "/sys/fs/cgroup/cpu.max",
             "memory_max": "/sys/fs/cgroup/memory.max"}
    report = {"logical_cpus": os.cpu_count(), "affinity": sorted(os.sched_getaffinity(0))
              if hasattr(os, "sched_getaffinity") else None,
              "telemetry": {}, "unavailable": {}}
    for name, path in paths.items():
        try:
            report["telemetry"][name] = Path(path).read_text()
        except OSError as error:
            report["unavailable"][name] = str(error)
    if root is not None:
        root = Path(root).resolve()
        stat = os.statvfs(root)
        report.update(root=str(root), free_bytes=stat.f_bavail * stat.f_frsize)
    report["thermal_paths"] = [str(path) for path in Path("/sys/class/thermal").glob("thermal_zone*")]
    report["frequency_policy_paths"] = [str(path) for path in Path("/sys/devices/system/cpu/cpufreq").glob("policy*")]
    return report


def local_filesystem(path, mountinfo=None):
    """Classify a Linux path using mount metadata, without opening that path.

    This first check deliberately does not follow symlinks or stat remote
    paths. Workload owners must also keep their created directories free of
    symlink redirection. Unknown filesystem types fail closed.
    """
    absolute = os.path.abspath(os.fspath(path))
    try:
        table = Path("/proc/self/mountinfo").read_text() if mountinfo is None else mountinfo
        mounts = []
        for line in table.splitlines():
            fields, separator, filesystem = line.partition(" - ")
            if not separator or len(fields.split()) < 6 or not filesystem.split():
                raise ValueError("malformed Linux mount table")
            mount = re.sub(r"\\([0-7]{3})", lambda match: chr(int(match[1], 8)), fields.split()[4])
            if absolute == mount or absolute.startswith(mount.rstrip("/") + "/"):
                mounts.append((mount, filesystem.split()[0]))
        if not mounts:
            raise ValueError("no matching filesystem mount")
        mount, kind = max(mounts, key=lambda item: len(item[0]))
        if len({kind for point, kind in mounts if point == mount}) != 1:
            raise ValueError("ambiguous stacked filesystem mount")
        allowed = kind in {"ext2", "ext3", "ext4", "xfs", "btrfs", "f2fs", "tmpfs", "ramfs", "zfs"}
        return {"path": absolute, "mountpoint": mount, "filesystem": kind, "local": allowed,
                "reason": None if allowed else "filesystem is remote, shared-host, overlay or unrecognised"}
    except (OSError, ValueError) as error:
        return {"path": absolute, "mountpoint": None, "filesystem": None,
                "local": False, "reason": str(error)}


def require_local_path(path):
    """Reject remote mounts and symlink redirection before following paths.

    Missing owned descendants are permitted. Container overlay ancestors may
    be traversed to a native mounted volume, but the workload path itself must
    classify as native local storage. This check is not a substitute for owning
    the workspace against concurrent path replacement by another process.
    """
    path = Path(path)
    if not path.is_absolute() or ".." in path.parts:
        raise ValueError("campaign storage path must be absolute without '..'")
    storage = local_filesystem(path)
    if not storage["local"]:
        raise ValueError("campaign requires native local storage: " + repr(storage))
    current = Path(path.anchor)
    for part in path.parts[1:]:
        current /= part
        ancestor_storage = local_filesystem(current)
        if not ancestor_storage["local"] and ancestor_storage["filesystem"] != "overlay":
            raise ValueError("campaign storage traverses nonlocal filesystem: " + str(current))
        try:
            metadata = current.lstat()
        except FileNotFoundError:
            break
        if stat.S_ISLNK(metadata.st_mode):
            raise ValueError("campaign storage cannot traverse a symlink: " + str(current))
    return storage


def resource_ledger(journals):
    """Cumulative orchestrated command costs, including failures and partial runs.

    Summed command wall time may overlap when development jobs run in parallel;
    elapsed span is reported separately. Work outside Runner is not measured.
    """
    starts, completions, errors = {}, {}, []
    for journal in journals:
        try:
            text = Path(journal).read_text(encoding="utf-8")
        except OSError as error:
            errors.append(str(error))
            continue
        for number, line in enumerate(text.splitlines(), 1):
            try:
                row = json.loads(line)
                run_id = row["id"]
                if not isinstance(run_id, str) or not run_id:
                    raise ValueError("missing command ID")
                bucket = starts if row["event"] == "start" else completions if row["event"] == "complete" else None
                if bucket is None or run_id in bucket:
                    raise ValueError("unknown event or duplicate command ID")
                bucket[run_id] = row
            except (ValueError, KeyError, TypeError) as error:
                errors.append(f"{journal}:{number}: {error}")
    categories = {}
    boundaries = []
    for run_id, row in starts.items():
        category = row.get("category", "unknown")
        if not isinstance(category, str):
            category = "unknown"
            errors.append("invalid command category: " + run_id)
        cell = categories.setdefault(category, dict(started=0, completed=0, unsuccessful=0,
            command_wall_seconds=0, user_seconds=0, system_seconds=0, missing_cpu_records=0,
            peak_individual_rss_kib=None, cgroup_memory_peak_bytes=None))
        cell["started"] += 1
        if type(row.get("started_unix_ns")) is int:
            boundaries.append(row["started_unix_ns"] / 1e9)
        done = completions.get(run_id)
        if done is None:
            cell["unsuccessful"] += 1
            continue
        cell["completed"] += 1
        cell["unsuccessful"] += done.get("outcome") != "completed" or done.get("incomplete") is not False
        if _positive(done.get("seconds")):
            cell["command_wall_seconds"] += done["seconds"]
            if type(row.get("started_unix_ns")) is int:
                boundaries.append(row["started_unix_ns"] / 1e9 + done["seconds"])
        missing_cpu = False
        for name in ("user_seconds", "system_seconds"):
            value = done.get(name)
            if isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value) and value >= 0:
                cell[name] += value
            else:
                missing_cpu = True
        cell["missing_cpu_records"] += missing_cpu
        for name in ("peak_individual_rss_kib", "cgroup_memory_peak_bytes"):
            if _positive(done.get(name)):
                cell[name] = max(cell[name] or 0, done[name])
    orphaned = set(completions) - set(starts)
    if orphaned:
        errors.append("command completions have no starts: " + repr(sorted(orphaned)))
    return {"categories": categories, "started_commands": len(starts),
            "completed_commands": len(completions), "incomplete_commands": len(set(starts) - set(completions)),
            "elapsed_span_seconds": max(boundaries) - min(boundaries) if boundaries else None,
            "errors": errors,
            "accounting_scope": "Runner commands only; summed wall times can overlap"}


def resource_snapshot():
    """Guest telemetry only; pressure does not itself prove external load."""
    result = {"swap_pages_in": None, "swap_pages_out": None, "pressure": {}}
    try:
        counters = dict(line.split() for line in Path("/proc/vmstat").read_text().splitlines())
        result.update(swap_pages_in=int(counters["pswpin"]), swap_pages_out=int(counters["pswpout"]))
    except (OSError, KeyError, ValueError):
        pass
    for name in ("cpu", "memory", "io"):
        try:
            result["pressure"][name] = Path("/proc/pressure", name).read_text().strip()
        except OSError:
            result["pressure"][name] = None
    try:
        result["loadavg"] = Path("/proc/loadavg").read_text().strip()
    except OSError:
        result["loadavg"] = None
    return result


def _live_group_members(group):
    """Linux fallback for residual jobs when cgroup delegation is unavailable."""
    live = []
    for path in Path("/proc").glob("[0-9]*/stat"):
        try:
            fields = path.read_text().rsplit(") ", 1)[1].split()
            if int(fields[2]) == group and fields[0] != "Z":
                live.append(int(path.parent.name))
        except (OSError, IndexError, ValueError):
            continue
    return live


class CommandFailed(RuntimeError):
    def __init__(self, record):
        self.record = record
        super().__init__(f"{record['outcome']}: {record['command']}; log: {record['log']}")


class Runner:
    """Durable command evidence; diagnostic timeouts never apply implicitly.

    wait4 CPU includes descendants whose usage their parents have collected.
    Peak RSS is the peak individual process, never aggregate tree memory.
    cgroup memory includes charged page cache and is separately labelled.
    """

    def __init__(self, root, env=None, diagnostic_timeout=None, cgroup_root=None,
                 native_usage=None):
        if diagnostic_timeout is not None and not _positive(diagnostic_timeout):
            raise ValueError("explicit diagnostic timeout must be finite and positive")
        self.root = Path(root)
        self.root.mkdir(parents=True, exist_ok=True)
        (self.root / "logs").mkdir(exist_ok=True)
        self.env = dict(os.environ if env is None else env)
        self.diagnostic_timeout = diagnostic_timeout
        self.cgroup_root = Path(cgroup_root) if cgroup_root else None
        self.journal = self.root / "commands.jsonl"
        self.native_usage = None
        if native_usage is not None:
            # Explicit prototype only. Load the sibling validator, never a
            # similarly named module elsewhere on the caller's import path.
            import importlib.util
            spec = importlib.util.spec_from_file_location(
                "campaign_native_usage", Path(__file__).with_name("campaign_native_usage.py"))
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            self.native_usage = module.NativeUsage(native_usage, require_local_path)

    def __call__(self, argv, cwd, env=None, category="development"):
        """Run with the complete supplied environment, or the runner's base.

        Replacement is essential: a caller that removes MAKEFLAGS or private
        jobserver channels must not inherit them again from the runner's base.
        """
        if not hasattr(os, "wait4"):
            raise RuntimeError("campaign workload measurements require POSIX wait4")
        run_id = uuid.uuid4().hex
        record = {"id": run_id, "command": list(map(str, argv)), "cwd": str(cwd),
                  "category": category, "log": str(self.root / "logs" / (run_id + ".log")),
                  "started_unix_ns": time.time_ns(), "event": "start"}
        invocation = None
        if self.native_usage is not None:
            native_started = elapsed_clock()
            invocation = self.native_usage.prepare(
                argv, cwd, dict(self.env if env is None else env), self.root, run_id)
            record.update(command=invocation.launch_command,
                          requested_command=list(argv), native_usage=invocation.start_record)
            record["native_usage"]["admission_seconds"] = elapsed_clock() - native_started
        append_jsonl(self.journal, record)
        cgroup = None
        record.update(cgroup_memory_peak_bytes=None,
                      cgroup_unavailable_reason="no writable delegated cgroup root configured")
        if self.cgroup_root:
            try:
                cgroup = self.cgroup_root / ("omktr-" + run_id)
                cgroup.mkdir()
                record["cgroup_unavailable_reason"] = None
            except OSError as error:
                record["cgroup_unavailable_reason"] = str(error)
                cgroup = None
        def join_cgroup():
            if cgroup:
                (cgroup / "cgroup.procs").write_text(str(os.getpid()), encoding="ascii")
        before_resources = resource_snapshot()
        record['elapsed_clock'] = ('CLOCK_MONOTONIC_RAW' if hasattr(time, 'CLOCK_MONOTONIC_RAW')
                                   else 'perf_counter')
        started = elapsed_clock()
        child = usage = interrupted = None
        deadline_fd = None
        status = None
        outcome = "launch-failed"
        try:
            environment = (invocation.environment if invocation else
                           dict(self.env if env is None else env))
            with open(record["log"], "wb") as output:
                child = subprocess.Popen(record["command"], cwd=cwd, env=environment,
                                         stdout=output, stderr=subprocess.STDOUT,
                                         start_new_session=True,
                                         preexec_fn=join_cgroup if cgroup else None)
                if invocation:
                    record.update(launch_pid=child.pid, launch_parent_pid=os.getpid())
                timeout = self.diagnostic_timeout
                record['diagnostic_timeout_seconds'] = timeout
                record['wait_method'] = 'blocking-wait4'
                if timeout is None:
                    _, status, usage = os.wait4(child.pid, 0)
                else:
                    # Readiness wakes on exit; periodic wait4 polling rounds
                    # short commands up to the polling interval and biases
                    # paired diagnostic comparisons. Never use it for timing.
                    if not hasattr(os, 'pidfd_open'):
                        raise RuntimeError('precise diagnostic deadlines require Linux pidfd_open')
                    deadline_fd = os.pidfd_open(child.pid)
                    record['wait_method'] = 'pidfd-readiness-and-blocking-wait4'
                    remaining = max(0, timeout - (elapsed_clock() - started))
                    ready, _, _ = select.select([deadline_fd], [], [], remaining)
                    if not ready:
                        raise subprocess.TimeoutExpired(record["command"], timeout)
                    _, status, usage = os.wait4(child.pid, 0)
                child.returncode = os.waitstatus_to_exitcode(status)
                outcome = "completed" if child.returncode == 0 else "failed"
        except BaseException as error:
            record["error"] = str(error)
            interrupted = error if isinstance(error, (KeyboardInterrupt, SystemExit)) else None
            outcome = ("interrupted" if interrupted else "timed-out"
                       if isinstance(error, subprocess.TimeoutExpired) else "launch-failed")
            if child is not None and child.returncode is None:
                # Kill the whole session's process group even if its leader exits.
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                _, status, usage = os.wait4(child.pid, 0)
                child.returncode = os.waitstatus_to_exitcode(status)
        finally:
            if deadline_fd is not None:
                os.close(deadline_fd)
            # Stop the command timer before telemetry, scanning or cgroup cleanup.
            elapsed = elapsed_clock() - started
            after_resources = resource_snapshot()
            swap_deltas = {key: after_resources[key] - before_resources[key]
                           for key in ("swap_pages_in", "swap_pages_out")
                           if before_resources[key] is not None and after_resources[key] is not None}
            record.update(event="complete", outcome=outcome,
                          status=child.returncode if child else None,
                          seconds=elapsed,
                          user_seconds=usage.ru_utime if usage else None,
                          system_seconds=usage.ru_stime if usage else None,
                          peak_individual_rss_kib=usage.ru_maxrss if usage else None,
                          incomplete=outcome != "completed",
                          resources_before=before_resources, resources_after=after_resources,
                          guest_swap_page_deltas=swap_deltas,
                          contaminated=any(value > 0 for value in swap_deltas.values()),
                          contamination_reasons=["guest-swap-activity"] if any(
                              value > 0 for value in swap_deltas.values()) else [])
            if child:
                live = _live_group_members(child.pid)
                if live:
                    record.update(incomplete=True, unfinished_descendant_pids=live)
                    if record["outcome"] == "completed":
                        record["outcome"] = "unfinished-descendants"
                    try:
                        os.killpg(child.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
            if cgroup:
                try:
                    peak = cgroup / "memory.peak"
                    if peak.exists():
                        record["cgroup_memory_peak_bytes"] = int(peak.read_text())
                    else:
                        record["cgroup_unavailable_reason"] = "memory controller not delegated"
                    cpu = cgroup / "cpu.stat"
                    if cpu.exists():
                        record["cgroup_cpu_stat"] = cpu.read_text()
                    if (cgroup / "cgroup.procs").read_text().strip():
                        record["incomplete"] = True
                        if record["outcome"] == "completed":
                            record["outcome"] = "unfinished-descendants"
                        (cgroup / "cgroup.kill").write_text("1")
                    cgroup.rmdir()
                except OSError as error:
                    record["cgroup_cleanup_error"] = str(error)
            if invocation:
                record["launch_raw_wait_status"] = status
                record["native_usage"] = invocation.finish(record)
                record["native_usage"]["resource_mode_envelope_seconds"] = elapsed_clock() - native_started
                record["native_usage"]["envelope_scope"] = (
                    "admission through validation; includes outer telemetry, excludes Runner constructor "
                    "binding verification and final journal append; not a qualification timing")
                if (not record["native_usage"]["validated_alternate_view"]
                        and record["outcome"] == "completed"):
                    record.update(outcome="resource-evidence-invalid", incomplete=True)
            append_jsonl(self.journal, record)
        if interrupted:
            raise interrupted
        if record["outcome"] != "completed":
            raise CommandFailed(record)
        return record

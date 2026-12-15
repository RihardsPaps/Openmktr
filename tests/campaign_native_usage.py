#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Unrun development fixtures for the opt-in native resource prototype.

These are synthetic sidecar/outer-record adversarial fixtures, not observations
or replacements for the independently reviewed actual native004 evidence.
No helper, compiler, project or subprocess is executed by this file.
"""
import copy
from contextlib import contextmanager
import importlib.util
import json
import math
import os
from pathlib import Path
import socket
import stat
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

spec = importlib.util.spec_from_file_location(
    "campaign_native_usage", Path(__file__).resolve().parents[1] /
    "validation/campaign_native_usage.py")
native = importlib.util.module_from_spec(spec)
spec.loader.exec_module(native)


def setUpModule():
    global no_subprocess
    no_subprocess = mock.patch("subprocess.Popen", side_effect=AssertionError(
        "pure admission fixtures must not launch any target/helper"))
    no_subprocess.start()


def tearDownModule():
    no_subprocess.stop()


def fixture_inner(invocation):
    usage = {"user_seconds": 0.001, "system_seconds": 0.001, "maxrss_kib": 584}
    return dict(
        schema=1, prototype=True, qualification_accepted=False,
        supervisor_pid=1000001, target_pid=1000002, process_group=1000001, session=1000001,
        raw_wait_status=0, exec_errno=0, exit_code=0, term_signal=None, core_dumped=False,
        inner_wall_seconds=0.01, inner_clock="CLOCK_MONOTONIC_RAW",
        inner_wait4_target=copy.deepcopy(usage),
        supervisor_self_before_fork=copy.deepcopy(usage),
        supervisor_self_after_wait=copy.deepcopy(usage),
        supervisor_resident_before_fork_kib=776,
        argv_bytes=[v.decode("latin1") for v in invocation.expected_argv],
        environment_bytes=[v.decode("latin1") for v in invocation.expected_environment],
        cwd_bytes=os.fsencode(invocation.cwd).decode("latin1"),
        byte_encoding="JSON U+0001..U+00ff map to original bytes",
        descendants_complete=None, require_outer_runner_completion=True,
        rss_scope="raw wait4", wall_scope="fork through wait4",
        exec_errno_scope="reported execve failure only", status="target-exited-zero")


class SidecarAdmission(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        folder = Path(self.temporary.name) / "private"
        folder.mkdir(mode=0o700)
        self.owner = SimpleNamespace(
            binding={"new_matrix_id": "synthetic-fixture-only", "helper": {"path": "/frozen/helper"}},
            binding_sha256="fixture-not-campaign-evidence", verify=lambda: {})
        self.invocation = native.Invocation(
            self.owner, ["/frozen/baseline", os.fsdecode(b"byte-\xff")], self.temporary.name,
            {"ONLY": os.fsdecode(b"value-\xfe")}, folder, "baseline", {})
        self.inner = fixture_inner(self.invocation)
        self.outer = dict(launch_pid=1000001, launch_parent_pid=os.getpid(),
                          launch_raw_wait_status=0, status=0, outcome="completed", incomplete=False,
                          contaminated=False, elapsed_clock="CLOCK_MONOTONIC_RAW", seconds=0.1,
                          user_seconds=0.01, system_seconds=0.01, peak_individual_rss_kib=160000)

    def write(self, inner=None):
        self.invocation.receipt.write_text(json.dumps(self.inner if inner is None else inner))
        self.invocation.receipt.chmod(0o600)

    def rejected(self):
        result = self.invocation.finish(self.outer)
        self.assertFalse(result["validated_alternate_view"])
        self.assertTrue(result["validation_errors"])
        self.assertNotIn("inner_usage", result)

    def test_valid_fixture_keeps_raw_outer_and_distinct_views(self):
        self.write()
        original = copy.deepcopy(self.outer)
        result = self.invocation.finish(self.outer)
        self.assertTrue(result["validated_alternate_view"])
        self.assertEqual(result["inner_usage"]["inner_wait4_target"]["maxrss_kib"], 584)
        self.assertEqual(self.outer, original)
        self.assertFalse(result["resource_metric_qualified"])
        self.assertFalse(result["performance_qualified"])
        self.assertEqual(self.invocation.launch_command[4:], self.invocation.argv)

    def test_complete_zero_sidecar_never_rescues_outer_failure(self):
        self.write()
        for changes in (dict(outcome="timed-out", incomplete=True, status=-9),
                        dict(outcome="unfinished-descendants", incomplete=True,
                             unfinished_descendant_pids=[1000003]),
                        dict(outcome="interrupted", incomplete=True),
                        dict(contaminated=True)):
            with self.subTest(changes=changes):
                original = copy.deepcopy(self.outer)
                self.outer.update(changes)
                self.rejected()
                self.outer = original

    def test_missing_started_unknown_duplicate_and_malformed_receipts(self):
        self.rejected()
        values = [b'{"schema":1,"status":"started"}', b'{"schema":1,"schema":1}',
                  b'{', b'NaN', json.dumps({**self.inner, "unreviewed": True}).encode()]
        for value in values:
            with self.subTest(value=value):
                self.invocation.receipt.write_bytes(value)
                self.invocation.receipt.chmod(0o600)
                self.rejected()

    def test_scalar_and_status_corruption_is_not_silently_zero_filled(self):
        for field, value in (("inner_wall_seconds", math.nan), ("inner_wall_seconds", math.inf),
                             ("inner_wall_seconds", -1), ("supervisor_pid", True),
                             ("target_pid", 1000001), ("process_group", 3),
                             ("raw_wait_status", 256), ("raw_wait_status", 65535),
                             ("exit_code", False), ("term_signal", 15), ("core_dumped", 1),
                             ("exec_errno", 2), ("qualification_accepted", True),
                             ("descendants_complete", True), ("inner_clock", "wall")):
            with self.subTest(field=field, value=value):
                self.write({**self.inner, field: value})
                self.rejected()
        for bad in (None, True, -1, math.inf, "584"):
            inner = copy.deepcopy(self.inner)
            inner["inner_wait4_target"]["maxrss_kib"] = bad
            self.write(inner)
            self.rejected()

    def test_deeply_nested_json_remains_a_recorded_validation_failure(self):
        self.invocation.receipt.write_bytes(b"[" * 2000 + b"0" + b"]" * 2000)
        self.invocation.receipt.chmod(0o600)
        self.rejected()

    def test_binding_and_target_bytes_must_match(self):
        for field, value in (("argv_bytes", ["/different"]),
                             ("environment_bytes", ["ONLY=different"]),
                             ("cwd_bytes", "/different"), ("byte_encoding", "UTF8")):
            with self.subTest(field=field):
                self.write({**self.inner, field: value})
                self.rejected()
        self.write()
        self.owner.verify = lambda: {"replaced": "/different"}
        self.rejected()

    def test_private_file_rules_reject_mode_symlink_and_fifo_without_reading_them(self):
        self.write()
        self.invocation.receipt.chmod(0o644)
        self.rejected()
        other = self.invocation.receipt.with_name("other.json")
        self.invocation.receipt.rename(other)
        other.chmod(0o600)
        self.invocation.receipt.symlink_to(other)
        self.rejected()
        self.invocation.receipt.unlink()
        os.mkfifo(self.invocation.receipt, 0o600)
        self.rejected()

    def test_no_pass_fds_or_implicit_shell_entrypoint(self):
        # The public callable accepts only argv/cwd/env/category. No new descriptor
        # or shell mechanism may accidentally be added by this opt-in feature.
        measure_spec = importlib.util.spec_from_file_location(
            "campaign_measure", Path(__file__).resolve().parents[1] / "validation/campaign_measure.py")
        measure = importlib.util.module_from_spec(measure_spec)
        measure_spec.loader.exec_module(measure)
        runner = measure.Runner(Path(self.temporary.name) / "runner")
        for option in ({"pass_fds": (3,)}, {"shell": True}):
            with self.subTest(option=option), self.assertRaises(TypeError):
                runner(["/never-executed"], self.temporary.name, **option)


class FrozenBindingAdmission(unittest.TestCase):
    def binding(self):
        file = lambda path, sha: dict(path=path, sha256=sha)
        return dict(schema=1, prototype_only=True, new_matrix_id="new-fixture",
                    image_id=native.IMAGE_ID,
                    runtime_inspect=file("/never-read-inspect", "0" * 64),
                    helper=file("/never-read-helper", native.ELF_SHA256),
                    source=file("/never-read-source", native.SOURCE_SHA256),
                    abi=dict(interpreter=file("/lib/ld-musl-x86_64.so.1", native.LIBC_SHA256),
                             libc=file("/lib/libc.so", native.LIBC_SHA256), needed=["libc.so"]),
                    targets=dict(baseline=file("/never-read-baseline", "0" * 64),
                                 candidate=file("/never-read-candidate", "1" * 64)))

    def test_unreviewed_helper_unknown_fields_and_old_matrix_omission_refused_before_io(self):
        for mutation in (lambda b: b.update(unreviewed=True),
                         lambda b: b.update(new_matrix_id=""),
                         lambda b: b["helper"].update(sha256="0" * 64),
                         lambda b: b["source"].update(sha256="0" * 64),
                         lambda b: b["abi"].update(needed=["libc.so", "unknown.so"]),
                         lambda b: b["targets"]["candidate"].update(path="/never-read-baseline")):
            binding = self.binding()
            mutation(binding)
            with self.subTest(binding=binding), self.assertRaises(ValueError):
                native.NativeUsage(binding, lambda unused: self.fail("admission should precede IO"))

    @contextmanager
    def classified_runtime(self, *, live_extra="", saved_extra=None, image=None,
                           libc_hash=None, lib_link="usr/lib", reject_data=None, root_kind="overlay"):
        """Mock OS artifacts, not constructor/policy/classification branches.

        Real file_binding has separate strict-data tests; this fixture substitutes
        its byte-hash IO and exercises the full constructor, image/mount policy,
        and installed ABI resolver/hash route. No installed file is actually read.
        """
        with tempfile.TemporaryDirectory() as temporary:
            binding = self.binding()
            inspected = [{"Image": image or native.IMAGE_ID, "Driver": "overlayfs",
                          "Config": {"Hostname": socket.gethostname()},
                          "Mounts": [{"Destination": "/native", "Type": "volume", "Driver": "local"}]}]
            if saved_extra:
                inspected[0]["Mounts"].append(saved_extra)
            inspect_path = Path(temporary) / "inspect.json"
            inspect_path.write_text(json.dumps(inspected))
            binding["runtime_inspect"]["path"] = str(inspect_path)
            libc_fixture = Path(temporary) / "synthetic-libc"
            libc_fixture.write_bytes(b"pure fixture, not executable libc")
            table = ("1 0 0:1 / / rw - " + root_kind + " " + root_kind + " rw\n"
                     "2 1 0:2 / /native rw - ext4 /dev/fixture rw\n" + live_extra)
            original_text, original_open = Path.read_text, os.open
            original_lstat = os.lstat
            calls = []

            def strict_data(path):
                text = str(path)
                self.assertFalse(text.startswith(("/lib/", "/usr/lib/")),
                                 "installed ABI was incorrectly routed to data-local guard")
                calls.append(text)
                if text == reject_data:
                    raise ValueError("synthetic strict data/NAS rejection")

            def data_binding(value, guard):
                guard(value["path"])
                return value["path"]

            def metadata(path, *args, **kwargs):
                text = str(path)
                if text in ("/lib", "/usr/lib/ld-musl-x86_64.so.1"):
                    return SimpleNamespace(st_mode=stat.S_IFLNK | 0o777)
                if text in ("/usr", "/usr/lib"):
                    return SimpleNamespace(st_mode=stat.S_IFDIR | 0o755)
                if text == native.ABI_CANONICAL:
                    return SimpleNamespace(st_mode=stat.S_IFREG | 0o755)
                return original_lstat(path, *args, **kwargs)

            def readlink(path):
                return lib_link if str(path) == "/lib" else "libc.so"

            def opened(path, flags, *args, **kwargs):
                self.assertEqual(str(path), native.ABI_CANONICAL)
                return original_open(libc_fixture, flags, *args, **kwargs)

            def read_text(path, *args, **kwargs):
                return table if str(path) == "/proc/self/mountinfo" else original_text(path, *args, **kwargs)

            with mock.patch.object(native, "file_binding", side_effect=data_binding), \
                    mock.patch.object(native.Path, "read_text", read_text), \
                    mock.patch.object(native.os, "lstat", side_effect=metadata), \
                    mock.patch.object(native.os, "readlink", side_effect=readlink), \
                    mock.patch.object(native.os, "open", side_effect=opened) as abi_open, \
                    mock.patch.object(native.hashlib, "file_digest", return_value=SimpleNamespace(
                        hexdigest=lambda: libc_hash or native.LIBC_SHA256)):
                yield binding, strict_data, calls, abi_open

    def test_positive_constructor_classifies_installed_abi_separately_from_data(self):
        with self.classified_runtime() as (binding, guard, calls, opened):
            admitted = native.NativeUsage(binding, guard)
            self.assertEqual(admitted.binding["image_id"], native.IMAGE_ID)
            self.assertEqual(calls, [binding[k]["path"] for k in
                                    ("runtime_inspect", "helper", "source")] +
                             [binding["targets"][k]["path"] for k in ("baseline", "candidate")])
            self.assertEqual(opened.call_count, 2)

    def test_mount_overrides_remote_roots_and_escape_links_fail_before_abi_reads(self):
        for options in (
                dict(live_extra="3 1 0:3 / /usr/lib rw - nfs nas:/lib rw\n"),
                dict(live_extra="3 1 0:3 / /usr/lib/libc.so rw - ext4 /dev/bind rw\n"),
                dict(root_kind="nfs"),
                dict(live_extra="malformed\n"),
                dict(live_extra="3 0 0:3 / / rw - overlay overlay rw\n"),
                dict(saved_extra={"Destination": "/lib", "Type": "bind", "Source": "/nas"}),
                dict(lib_link="/remote/nas"),
                dict(image="sha256:" + "0" * 64),
                dict(reject_data="/never-read-helper")):
            with self.subTest(options=options), self.classified_runtime(**options) as values:
                binding, guard, calls, opened = values
                with self.assertRaises(ValueError):
                    native.NativeUsage(binding, guard)
                self.assertEqual(opened.call_count, 0)

    def test_wrong_installed_abi_hash_or_alias_is_never_admitted(self):
        with self.classified_runtime(libc_hash="0" * 64) as (binding, guard, calls, opened):
            with self.assertRaises(ValueError):
                native.NativeUsage(binding, guard)
            self.assertEqual(opened.call_count, 1)
        binding = self.binding()
        binding["abi"]["libc"]["path"] = "/arbitrary/libc.so"
        with self.assertRaises(ValueError):
            native.NativeUsage(binding, lambda unused: self.fail("wrong alias must fail before data IO"))

    def test_real_data_binding_keeps_local_overlay_and_symlink_refusal(self):
        # Invoke actual file_binding, not the constructor IO substitute. A strict
        # data guard must fire before is_file/open/resolve on a remote/overlay path.
        for path in ("/nas/forbidden", "/overlay/project", "/native/symlink-target"):
            with self.subTest(path=path), mock.patch.object(native.Path, "is_file") as touched:
                def reject(unused):
                    raise ValueError("strict native data guard rejected fixture")
                with self.assertRaises(ValueError):
                    native.file_binding(dict(path=path, sha256="0" * 64), reject)
                touched.assert_not_called()


if __name__ == "__main__":
    unittest.main()

# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Exercise the explicit monitor's bounded v1 protocol on a disposable tree."""
import os
import signal
import ctypes
import errno
import json
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest

from capsule_mount_probe import libc as mount_libc, mount

BINARY = Path(os.environ.get("OMKTR_BINARY", "omktr")).resolve()


def fields(*values):
    result = b""
    for value in values:
        value = str(value).encode()
        result += struct.pack("<Q", len(value)) + value
    return result


def unpack(payload):
    result = []
    while payload:
        if len(payload) < 8:
            raise ValueError("short field")
        size = struct.unpack("<Q", payload[:8])[0]
        payload = payload[8:]
        if size > len(payload):
            raise ValueError("short value")
        result.append(payload[:size].decode())
        payload = payload[size:]
    return result


class MonitorProtocol(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.environ.get("OMKTR_MONITOR_PRIVILEGED"):
            libc = ctypes.CDLL(None, use_errno=True)
            if libc.unshare(0x00020000):
                raise unittest.SkipTest("cannot unshare mount namespace")
            if libc.mount(None, b"/", None, 16384 | (1 << 18), None):
                raise unittest.SkipTest("cannot make mount namespace private")

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(dir="/dev/shm")
        self.root = Path(self.temp.name)
        log_dir = os.environ.get("OMKTR_MONITOR_TEST_LOG_DIR")
        self.log = (Path(log_dir) / (self.id().split(".")[-1] + ".log")
                    if log_dir else self.root / "daemon.log")
        self.log.unlink(missing_ok=True)
        self.env = dict(os.environ, OMKTR_MONITOR_TEST_LOG_PATH=str(self.log))
        self.started = 0
        self.run_monitor("start")

    def tearDown(self):
        self.run_monitor("stop", check=False)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            text = self.log.read_text() if self.log.exists() else ""
            if text.count("monitor-diagnostics: clean shutdown") >= self.started:
                break
            time.sleep(.01)
        self.assertEqual(text.count("monitor-diagnostics: clean shutdown"),
                         self.started)
        self.assertNotIn("ERROR: AddressSanitizer", text)
        self.assertNotIn("runtime error:", text)
        self.temp.cleanup()

    def run_monitor(self, action, check=True):
        result = subprocess.run([str(BINARY), "--monitor", action], cwd=self.root,
                                check=check, capture_output=True, text=True,
                                env=self.env)
        if action == "start" and result.returncode == 0:
            self.started += 1
        if action == "stop" and check:
            endpoint = self.root / ".openmktr/monitor.sock"
            deadline = time.monotonic() + 5
            while endpoint.exists() and time.monotonic() < deadline:
                time.sleep(.01)
            self.assertFalse(endpoint.exists(), "monitor socket still exists after stop")
        return result

    def request(self, payload):
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(5)
            sock.connect(str(self.root / ".openmktr/monitor.sock"))
            sock.sendall(struct.pack("=I", len(payload)) + payload)
            def read(size):
                data = b""
                while len(data) < size:
                    part = sock.recv(size - len(data))
                    if not part:
                        raise ValueError("short frame")
                    data += part
                return data
            return read(struct.unpack("=I", read(4))[0])

    def operation(self, *args):
        return self.request(b"capsule-v1:" + fields(*args))

    def subscribe(self):
        response = unpack(self.operation("capsule-subscribe-v1", 1, self.root))
        self.assertEqual(response[0], "capsule-lease-v1")
        self.assertEqual(response[2], "capsule-batch-v1")
        self.assertIn("unverified", response[7])
        return response[1], response[3:6]

    def test_barrier_observes_prior_write_and_rename(self):
        lease, cursor = self.subscribe()
        (self.root / "before").write_text("value")
        (self.root / "before").rename(self.root / "after")
        result = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertEqual(result[0], "capsule-batch-v1")
        self.assertIn("unverified", result[5])
        self.assertIn("before", result)
        self.assertIn("after", result)
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")
        self.assertEqual(self.operation("capsule-release-v1", lease), b"fallback")

    def test_negative_read_before_coverage_is_rechecked_after_creation(self):
        self.run_monitor("stop")
        for target in ("a", "b"):
            (self.root / f"{target}.c").write_text("c")
        (self.root / "Makefile").write_text(
            ".SUFFIXES:\n.PHONY: all\nall: a.o b.o\n"
            "%.o: %.x\n\t@printf x > $@\n"
            "%.o: %.c\n\t@printf c > $@\n")

        def run(command):
            result = subprocess.run(command, cwd=self.root, env=self.env,
                                    capture_output=True, timeout=120)
            self.assertEqual(result.returncode, 0, result)

        def generate(label):
            stats = self.root / (label + ".jsonl")
            run([str(BINARY), "--emit-ninja=.", "--no-cache", "-r", "-j1", "--internal-graph-capsules=reuse",
                 "--internal-capsule-engine=arena", "--internal-capsule-validation=journal",
                 f"--stats-json={stats}", "all"])
            run(["ninja", "-j1", "all"])
            return json.loads(stats.read_text())["counters"]

        candidate = self.root / "a.x"
        self.assertFalse(candidate.exists())
        self.assertFalse((self.root / ".openmktr/monitor.sock").exists())
        for label in ("cold", "output-kinds", "pre-coverage"):
            warm = generate(label)
        self.assertEqual((self.root / "a.o").read_text(), "c")
        self.assertGreater(warm.get("capsule.query.store_accepted_components", 0), 0, warm)
        self.assertGreater(warm.get("capsule.journal.monitor_unavailable", 0), 0, warm)
        self.assertEqual(warm.get("capsule.journal.intervals", 0), 0, warm)

        self.run_monitor("start")
        lease, cursor = self.subscribe()
        before = unpack(self.operation("capsule-coverage-v1", lease, 1, 0, "a.x"))
        self.assertEqual(before[-1], "missing or inaccessible path requires scan")
        candidate.write_text("x")
        after = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertIn("a.x", after)
        self.assertEqual(after[5], "mount and process context coverage unverified")
        self.check_ordinary_barriers(lease, after[1:4], "a.x")
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")

        current = generate("covered-creation")
        self.assertEqual((self.root / "a.o").read_text(), "x")
        self.assertEqual((self.root / "b.o").read_text(), "c")
        for counter in ("capsule.query.store_refused_components",
                        "capsule.journal.intervals",
                        "capsule.journal.fallback_ordinary",
                        "capsule.journal.ordinary_reads"):
            self.assertGreater(current.get(counter, 0), 0, current)
        (self.root / "a.o").unlink()
        run([str(BINARY), "--internal-graph-capsules=off", "-r", "-j1", "all"])
        self.assertEqual((self.root / "a.o").read_text(), "x")
        print("pre-coverage negative: c -> x, ordinary Ninja and direct exit=0",
              flush=True)

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_CLIENT"),
                         "native client helper not built")
    def test_native_client_api(self):
        subprocess.run([os.environ["OMKTR_MONITOR_CLIENT"], str(self.root)],
                       cwd=self.root, env=self.env, check=True,
                       capture_output=True, text=True)

    def test_malformed_and_restart_cursor_refused(self):
        lease, cursor = self.subscribe()
        self.assertEqual(self.operation("capsule-changes-v1", lease, cursor[0],
                                        "18446744073709551616", 0, 1), b"fallback")
        self.run_monitor("stop")
        self.run_monitor("start")
        self.assertEqual(self.operation("capsule-changes-v1", lease, *cursor, 1),
                         b"fallback")

    def test_multiple_explicit_roots(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as other:
            result = unpack(self.operation("capsule-subscribe-v1", 2, self.root, other))
            self.assertEqual(result[0], "capsule-lease-v1")
            lease, cursor = result[1], result[3:6]
            (Path(other) / "external").write_text("value")
            batch = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.assertIn("external", batch)
            index = batch.index("external")
            self.assertEqual(batch[index - 1], "1")
            self.assertEqual(self.operation("capsule-release-v1", lease), b"released")

    def test_other_roots_are_refused(self):
        self.assertEqual(self.operation("capsule-subscribe-v1", 1, "/"), b"fallback")

    def test_path_class_validation(self):
        self.assertEqual(self.operation("capsule-subscribe-v2", 1, self.root,
                                        1, "unknown"), b"fallback")
        result = unpack(self.operation("capsule-subscribe-v2", 1, self.root,
                                       1, "content"))
        self.assertEqual(result[0], "capsule-lease-v1")
        self.assertIn("strong validation", result[7])

    def test_nested_creation_is_observed(self):
        lease, cursor = self.subscribe()
        (self.root / "new").mkdir()
        (self.root / "new" / "nested").mkdir()
        (self.root / "new" / "nested" / "file").write_text("x")
        result = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertIn("new", result)
        self.assertTrue(any("unverified" in value or "coverage lost" in value
                            for value in result))

    def test_directory_move_invalidates_coverage(self):
        (self.root / "old").mkdir()
        lease, cursor = self.subscribe()
        (self.root / "old").rename(self.root / "new")
        result = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertIn("watch coverage lost", result)

    def test_tiny_journal_reports_gap(self):
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_JOURNAL_LIMIT"] = "1"
        self.run_monitor("start")
        lease, cursor = self.subscribe()
        for i in range(5):
            (self.root / str(i)).write_text("x")
        result = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertIn("journal gap", result)

    def test_barrier_rejects_final_drain_loss_and_deadline(self):
        for hook in ("OMKTR_MONITOR_TEST_FINAL_LOSS",
                     "OMKTR_MONITOR_TEST_DRAIN_DEADLINE"):
            with self.subTest(hook=hook):
                self.run_monitor("stop")
                self.env[hook] = "1"
                self.run_monitor("start")
                lease, cursor = self.subscribe()
                self.assertEqual(self.operation("capsule-changes-v1", lease,
                                                *cursor, 1), b"fallback")
                batch = unpack(self.operation("capsule-changes-v1", lease,
                                              *cursor, 0))
                self.assertIn("watch coverage lost", batch)
                self.assertGreater(int(batch[4]), 1)
                del self.env[hook]

    def test_failed_crawl_cannot_be_retried_as_covered(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as other:
            self.run_monitor("stop")
            self.env["OMKTR_MONITOR_TEST_FAIL_CRAWL"] = other
            self.run_monitor("start")
            for _ in range(2):
                self.assertEqual(self.operation("capsule-subscribe-v1", 1, other),
                                 b"fallback")
            lease, _ = self.subscribe()
            self.assertEqual(self.operation("capsule-release-v1", lease),
                             b"released")

    def test_subscription_crawl_deadline_recovers(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            self.run_monitor("stop")
            self.env["OMKTR_MONITOR_TEST_CRAWL_DEADLINE"] = outside
            self.run_monitor("start")
            self.assertEqual(self.operation("capsule-subscribe-v1", 1, outside),
                             b"fallback")
            lease, _ = self.subscribe()
            self.assertEqual(self.operation("capsule-release-v1", lease),
                             b"released")

    def test_coverage_component_deadline_refuses_and_recovers(self):
        (self.root / "deep/a/b").mkdir(parents=True)
        (self.root / "deep/a/b/file").write_text("value")
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_COVERAGE_DEADLINE"] = str(self.root / "deep/a")
        self.run_monitor("start")
        lease, _ = self.subscribe()
        started = time.monotonic()
        arguments = ["capsule-coverage-v1", lease, 1024]
        for _ in range(1024):
            arguments.extend([0, "deep/a/b/file"])
        self.assertEqual(self.operation(*arguments), b"fallback")
        self.assertLess(time.monotonic() - started, 5)
        self.assertIn("validation fallback required", self.run_monitor("status").stdout)
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")
        lease, _ = self.subscribe()
        # The injection is one-shot: release/reset/reacquire must restore
        # ordinary transport without granting strict coverage authority.
        answer = unpack(self.operation("capsule-coverage-v1", lease, 1, 0,
                                       "deep/a/b/file"))
        self.assertEqual(answer, ["capsule-coverage-v1", "1",
                                  "mount and process context coverage unverified"])
        self.assertEqual(self.operation("capsule-coverage-v1", lease, 1025), b"fallback")
        self.assertEqual(unpack(self.operation("capsule-coverage-v1", lease, 1, 0,
                                               "../escape")),
                         ["capsule-coverage-v1", "1", "invalid relative path"])
        self.assertEqual(self.operation("capsule-coverage-v1", lease, 1, 0),
                         b"fallback")
        answer = unpack(self.operation("capsule-coverage-v1", lease, 1, 0,
                                       "deep/a/b/file"))
        self.assertEqual(answer[-1], "mount and process context coverage unverified")
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")
        started = time.monotonic()
        self.run_monitor("stop")
        self.assertLess(time.monotonic() - started, 5)

    def test_identity_deadlines_cover_subscribe_and_changes(self):
        (self.root / "deep/a/b").mkdir(parents=True)
        self.run_monitor("stop")
        for phase in ("subscribe-before", "subscribe-after", "changes-before",
                      "changes-after"):
            with self.subTest(phase=phase):
                self.env["OMKTR_MONITOR_TEST_IDENTITY_DEADLINE"] = phase
                self.run_monitor("start")
                if phase.startswith("subscribe"):
                    started = time.monotonic()
                    self.assertEqual(self.operation("capsule-subscribe-v1", 1,
                                                    self.root / "deep/a/b"),
                                     b"fallback")
                    self.assertLess(time.monotonic() - started, 5)
                    self.assertIn("validation fallback required",
                                  self.run_monitor("status").stdout)
                else:
                    lease, cursor = self.subscribe()
                    started = time.monotonic()
                    self.assertEqual(self.operation("capsule-changes-v1", lease,
                                                    *cursor, 1), b"fallback")
                    self.assertLess(time.monotonic() - started, 5)
                    self.assertIn("validation fallback required",
                                  self.run_monitor("status").stdout)
                    self.assertEqual(self.operation("capsule-release-v1", lease),
                                     b"released")
                lease, cursor = self.subscribe()
                batch = unpack(self.operation("capsule-changes-v1", lease,
                                              *cursor, 1))
                self.assertIn("unverified", batch[5])
                self.assertEqual(self.operation("capsule-release-v1", lease),
                                 b"released")
                started = time.monotonic()
                self.run_monitor("stop")
                self.assertLess(time.monotonic() - started, 5)
                del self.env["OMKTR_MONITOR_TEST_IDENTITY_DEADLINE"]

    def test_watch_budget_failure_resets_partial_registry(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            (Path(outside) / "nested").mkdir()
            self.run_monitor("stop")
            self.env["OMKTR_MONITOR_TEST_WATCH_LIMIT"] = "2048"
            self.run_monitor("start")
            lease, cursor = self.subscribe()
            self.assertEqual(self.operation("capsule-subscribe-v1", 1, outside),
                             b"fallback")
            self.assertEqual(self.operation("capsule-changes-v1", lease,
                                            *cursor, 0), b"fallback")
            replacement, _ = self.subscribe()
            self.assertEqual(self.operation("capsule-release-v1", replacement),
                             b"released")

    def test_repeated_subscribe_release(self):
        for _ in range(70):
            lease, _ = self.subscribe()
            self.assertEqual(self.operation("capsule-release-v1", lease),
                             b"released")

    def test_release_resets_other_leases_and_reclaims_external_roots(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as other:
            first = unpack(self.operation("capsule-subscribe-v1", 1, other))
            other_lease, cursor = first[1], first[3:6]
            lease, _ = self.subscribe()
            self.assertEqual(self.operation("capsule-release-v1", lease),
                             b"released")
            self.assertEqual(self.operation("capsule-changes-v1", other_lease,
                                            *cursor, 1), b"fallback")
            self.assertEqual(self.operation("capsule-release-v1", other_lease),
                             b"released")
            again = unpack(self.operation("capsule-subscribe-v1", 1, other))
            self.assertEqual(again[0], "capsule-lease-v1")
            self.assertNotEqual(again[3], cursor[0])

    def test_release_invalidates_legacy_checkpoint(self):
        (self.root / "input").write_text("value")
        response = unpack(self.request(fields("input")))
        self.assertEqual(response[0], "snapshot2")
        checkpoint = response[1]
        self.assertEqual(self.request(("checkpoint:" + checkpoint).encode()),
                         b"stable")
        lease, _ = self.subscribe()
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")
        self.assertEqual(self.request(("checkpoint:" + checkpoint).encode()),
                         b"fallback")

    def test_releases_reclaim_many_different_roots(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            for i in range(70):
                root = Path(outside) / str(i)
                root.mkdir()
                response = unpack(self.operation("capsule-subscribe-v1", 1, root))
                self.assertEqual(response[0], "capsule-lease-v1")
                self.assertEqual(self.operation("capsule-release-v1", response[1]),
                                 b"released")

    def test_requester_cwd_change_forces_fallback(self):
        lease, cursor = self.subscribe()
        old = os.getcwd()
        try:
            os.chdir(self.root)
            result = unpack(self.operation("capsule-changes-v1", lease,
                                           *cursor, 0))
        finally:
            os.chdir(old)
        self.assertIn("requester context changed", result)

    def test_skipped_git_subtree_is_never_certified(self):
        self.run_monitor("stop")
        hidden = self.root / ".git"
        hidden.mkdir()
        self.run_monitor("start")
        lease, cursor = self.subscribe()
        (hidden / "config").write_text("change")
        result = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertIn("unverified", result[5])
        self.assertNotIn(".git/config", result)

    def test_path_eligibility_reasons_and_explicit_git_root(self):
        hidden = self.root / ".git"
        hidden.mkdir()
        (hidden / "config").write_text("value")
        (self.root / "file").write_text("value")
        os.link(self.root / "file", self.root / "hardlink")
        (self.root / "link").symlink_to(self.root / "file")
        lease, _ = self.subscribe()
        response = unpack(self.operation("capsule-coverage-v1", lease, 5,
                                         0, ".git/config", 0, "missing", 0,
                                         "link", 0, "hardlink", 0, "file"))
        self.assertEqual(response, ["capsule-coverage-v1", "5",
                                    "excluded subtree requires scan",
                                    "missing or inaccessible path requires scan",
                                    "symlink resolution requires scan",
                                    "hardlink alias requires scan",
                                    "hardlink alias requires scan"])
        explicit = unpack(self.operation("capsule-subscribe-v1", 1, hidden))
        self.assertEqual(explicit[0], "capsule-lease-v1")
        git_coverage = unpack(self.operation("capsule-coverage-v1", explicit[1],
                                             1, 0, "config"))
        self.assertIn("unverified", git_coverage[2])
        self.assertEqual(self.operation("capsule-coverage-v1", lease, 1, 0,
                                        "../outside"),
                         fields("capsule-coverage-v1", 1,
                                "invalid relative path"))
        self.assertEqual(self.operation("capsule-subscribe-v1", 1, "/"),
                         b"fallback")
        self.assertEqual(self.operation("capsule-subscribe-v1", 1, "/tmp"),
                         b"fallback")

    def test_crawl_event_is_drained_before_barrier_returns(self):
        incoming = self.root / "incoming"
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_CRAWL_EVENT"] = str(incoming)
        self.run_monitor("start")
        lease, cursor = self.subscribe()
        incoming.mkdir()
        batch = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertIn("incoming/monitor-crawl-witness", batch)
        self.assertTrue(batch[5])

    def test_removed_watch_queued_event_forces_reset(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            self.run_monitor("stop")
            self.env["OMKTR_MONITOR_TEST_REMOVED_WATCH"] = outside
            self.run_monitor("start")
            lease, cursor = self.subscribe()
            self.assertEqual(self.operation("capsule-subscribe-v1", 1, outside),
                             b"fallback")
            self.assertEqual(self.operation("capsule-changes-v1", lease,
                                            *cursor, 0), b"fallback")
            replacement, _ = self.subscribe()
            self.assertEqual(self.operation("capsule-release-v1", replacement),
                             b"released")

    def test_populated_move_is_watched_before_next_barrier(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            incoming = Path(outside) / "incoming"
            (incoming / "nested").mkdir(parents=True)
            (incoming / "nested" / "file").write_text("before")
            lease, cursor = self.subscribe()
            incoming.rename(self.root / "incoming")
            first = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.assertIn("incoming", first)
            cursor = first[1:4]
            (self.root / "incoming" / "nested" / "file").write_text("after")
            second = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.assertIn("incoming/nested/file", second)
            self.assertTrue(second[5])

    def test_symlink_retarget_and_hardlink_alias_stay_fallback(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            outside = Path(outside)
            (self.root / "file").write_text("before")
            os.link(self.root / "file", outside / "alias")
            (self.root / "link").symlink_to(self.root / "file")
            lease, cursor = self.subscribe()
            (outside / "alias").write_text("after")
            (self.root / "link").unlink()
            (self.root / "link").symlink_to(outside / "alias")
            batch = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.assertIn("link", batch)
            self.assertTrue(batch[5])

    def test_root_replacement_falls_back(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as parent:
            root = Path(parent) / "root"
            root.mkdir()
            response = unpack(self.operation("capsule-subscribe-v1", 1, root))
            lease, cursor = response[1], response[3:6]
            root.rename(Path(parent) / "old")
            root.mkdir()
            batch = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.assertTrue(batch[5])

    def test_real_ancestor_mode_change_refuses_old_root_identity(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            ancestor = Path(outside)
            root = ancestor / "root"
            root.mkdir()
            initial = unpack(self.operation("capsule-subscribe-v1", 1, root))
            lease, cursor = initial[1], initial[3:6]
            root_inode = root.stat().st_ino
            ancestor.chmod(0o750)
            self.assertEqual(ancestor.stat().st_mode & 0o777, 0o750)
            self.assertEqual(root.stat().st_ino, root_inode)
            for _ in range(2):
                batch = unpack(self.operation("capsule-changes-v1", lease,
                                              *cursor, 1))
                self.assertEqual(batch[5], "root resolution changed")
                self.assertEqual(self.operation("capsule-coverage-v1", lease,
                                                1, 0, ""), b"fallback")
            self.assertEqual(self.operation("capsule-release-v1", lease), b"released")

    def test_real_requester_cwd_change_refuses_old_process_context(self):
        directory = self.root / "requester"
        directory.mkdir()
        lease, cursor = self.subscribe()
        original = os.open(".", os.O_RDONLY)
        try:
            os.chdir(directory)
            self.assertEqual(Path.cwd(), directory)
            for _ in range(2):
                batch = unpack(self.operation("capsule-changes-v1", lease,
                                              *cursor, 1))
                self.assertEqual(batch[5], "requester context changed")
        finally:
            os.fchdir(original)
            os.close(original)
        batch = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertEqual(batch[5], "mount and process context coverage unverified")
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")

    def test_unsupported_filesystem_and_disconnect(self):
        self.assertEqual(self.operation("capsule-subscribe-v1", 1, "/proc"),
                         b"fallback")
        self.run_monitor("stop")
        with self.assertRaises(OSError):
            self.operation("capsule-subscribe-v1", 1, self.root)

    def test_missing_and_symlink_roots_are_refused(self):
        self.assertEqual(self.operation("capsule-subscribe-v1", 1,
                                        self.root / "missing"), b"fallback")
        (self.root / "real").mkdir()
        (self.root / "alias").symlink_to(self.root / "real")
        self.assertEqual(self.operation("capsule-subscribe-v1", 1,
                                        self.root / "alias"), b"fallback")

    def test_timeout_hook_refuses_subscription(self):
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_BARRIER_TIMEOUT"] = "1"
        self.run_monitor("start")
        self.assertEqual(self.operation("capsule-subscribe-v1", 1, self.root),
                         b"fallback")

    def test_event_service_budget_preserves_status_and_stop(self):
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_SERVICE_DEADLINE"] = "1"
        self.run_monitor("start")
        ready, done = threading.Event(), threading.Event()
        def write_events():
            for index in range(10000):
                if done.is_set():
                    break
                (self.root / "busy").write_text(str(index))
                ready.set()
        worker = threading.Thread(target=write_events)
        worker.start()
        try:
            self.assertTrue(ready.wait(2))
            start = time.monotonic()
            status = self.run_monitor("status")
            self.assertIn("validation fallback required", status.stdout)
            self.run_monitor("stop")
            self.assertLess(time.monotonic() - start, 5)
        finally:
            done.set()
            worker.join()

    def test_inner_drain_deadlines_preserve_service_and_reacquire(self):
        self.run_monitor("stop")
        for point in ("event", "alias"):
            with self.subTest(point=point):
                self.env["OMKTR_MONITOR_TEST_DRAIN_INNER_DEADLINE"] = point
                self.run_monitor("start")
                lease, cursor = self.subscribe()
                status = self.run_monitor("status").stdout
                pid = int(status.split("pid=")[1].split()[0])
                # Queue multiple kernel events before the server can drain them,
                # so the event witness fires within one actual read buffer.
                os.kill(pid, signal.SIGSTOP)
                try:
                    for index in range(24):
                        (self.root / f"inner-{point}-{index}").write_text("x")
                finally:
                    os.kill(pid, signal.SIGCONT)
                started = time.monotonic()
                self.assertIn("validation fallback required",
                              self.run_monitor("status").stdout)
                self.assertLess(time.monotonic() - started, 5)
                batch = self.operation("capsule-changes-v1", lease, *cursor, 1)
                self.assertTrue(batch == b"fallback" or
                                "watch coverage lost" in unpack(batch))
                self.assertEqual(self.operation("capsule-release-v1", lease),
                                 b"released")
                replacement, _ = self.subscribe()
                self.assertEqual(self.operation("capsule-release-v1", replacement),
                                 b"released")
                self.run_monitor("stop")
                del self.env["OMKTR_MONITOR_TEST_DRAIN_INNER_DEADLINE"]

    def test_expired_reset_defers_mutation_and_recovers(self):
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_RESET_DEADLINE"] = "1"
        self.run_monitor("start")
        lease, _ = self.subscribe()
        self.assertEqual(self.operation("capsule-release-v1", lease), b"fallback")
        self.assertIn("validation fallback required", self.run_monitor("status").stdout)
        replacement, _ = self.subscribe()
        self.assertEqual(self.operation("capsule-release-v1", replacement), b"released")
        self.run_monitor("stop")

    def test_empty_coverage_deadline_refuses_and_recovers(self):
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_EMPTY_COVERAGE_DEADLINE"] = "1"
        self.run_monitor("start")
        lease, _ = self.subscribe()
        self.assertEqual(self.operation("capsule-coverage-v1", lease, 0), b"fallback")
        self.assertIn("validation fallback required", self.run_monitor("status").stdout)
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")
        replacement, _ = self.subscribe()
        self.assertEqual(unpack(self.operation("capsule-coverage-v1", replacement, 0)),
                         ["capsule-coverage-v1", "0"])
        self.assertEqual(self.operation("capsule-release-v1", replacement), b"released")
        self.run_monitor("stop")

    def test_mount_event_advances_generation_once(self):
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_MOUNT_EVENT"] = "1"
        self.run_monitor("start")
        lease, cursor = self.subscribe()
        first = unpack(self.operation("capsule-changes-v1", lease, *cursor, 0))
        second = unpack(self.operation("capsule-changes-v1", lease, *cursor, 0))
        self.assertEqual(first[5], "mount epoch changed")
        self.assertGreater(int(first[4]), 1)
        self.assertEqual(first[4], second[4])

    def check_ordinary_barriers(self, lease, cursor, path):
        for _ in range(2):
            batch = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.assertEqual(batch[5], "mount and process context coverage unverified")
            coverage = unpack(self.operation("capsule-coverage-v1", lease, 1,
                                             0, path))
            self.assertEqual(coverage[-1], batch[5])
            cursor = batch[1:4]

    def test_closed_mount_observer_invalidates_lease_and_stays_ordinary(self):
        self.run_monitor("stop")
        self.env["OMKTR_MONITOR_TEST_MOUNT_LOSS"] = "1"
        self.run_monitor("start")
        (self.root / "file").write_text("source")
        lease, cursor = self.subscribe()
        first = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        second = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertEqual(first[5], "coverage generation changed")
        self.assertEqual(second[5], first[5])
        self.assertEqual(first[3], cursor[2])
        self.assertGreater(int(first[4]), 1)
        self.assertEqual(first[4], second[4])
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")
        replacement, new_cursor = self.subscribe()
        self.check_ordinary_barriers(replacement, new_cursor, "file")
        self.assertEqual(self.operation("capsule-release-v1", replacement), b"released")

    def test_descriptor_identity_conflict_resets_instance(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            self.run_monitor("stop")
            self.env["OMKTR_MONITOR_TEST_WD_CONFLICT"] = outside
            self.run_monitor("start")
            lease, cursor = self.subscribe()
            self.assertEqual(self.operation("capsule-subscribe-v1", 1, outside),
                             b"fallback")
            self.assertEqual(self.operation("capsule-changes-v1", lease,
                                            *cursor, 0), b"fallback")
            replacement, _ = self.subscribe()
            self.assertEqual(self.operation("capsule-release-v1", replacement),
                             b"released")

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_PRIVILEGED"),
                         "requires disposable privileged mount namespace")
    def test_different_requester_mount_namespace(self):
        lease, cursor = self.subscribe()
        read_fd, write_fd = os.pipe()
        pid = os.fork()
        if pid == 0:
            os.close(read_fd)
            try:
                libc = ctypes.CDLL(None, use_errno=True)
                if libc.unshare(0x00020000):
                    os.write(write_fd, b"unshare failed")
                else:
                    response = self.operation("capsule-changes-v1", lease,
                                              *cursor, 0)
                    os.write(write_fd, response)
            finally:
                os._exit(0)
        os.close(write_fd)
        response = os.read(read_fd, 65536)
        os.close(read_fd)
        os.waitpid(pid, 0)
        self.assertIn("requester namespace changed", unpack(response))

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_PRIVILEGED"),
                         "requires disposable privileged mount namespace")
    def test_real_requester_root_change_refuses_old_process_context(self):
        read_fd, write_fd = os.pipe()
        pid = os.fork()
        if pid == 0:
            os.close(read_fd)
            try:
                os.chdir(self.root)
                before = os.stat(".")
                lease, cursor = self.subscribe()
                try:
                    os.chroot(self.root)
                except PermissionError as error:
                    os.write(write_fd, f"unsupported:{error}".encode())
                else:
                    current = os.stat("/")
                    self.assertEqual((current.st_dev, current.st_ino),
                                     (before.st_dev, before.st_ino))
                    self.assertEqual(os.stat(".").st_ino, before.st_ino)
                    self.root = Path("/")
                    for _ in range(2):
                        batch = unpack(self.operation("capsule-changes-v1", lease,
                                                      *cursor, 1))
                        self.assertEqual(batch[5], "requester context changed")
                    os.write(write_fd, b"chroot exit=0; requester context changed")
            except Exception as error:
                os.write(write_fd, f"failure:{error!r}".encode())
                os._exit(1)
            os._exit(0)
        os.close(write_fd)
        with os.fdopen(read_fd, "rb") as result:
            receipt = result.read().decode()
        _, status = os.waitpid(pid, 0)
        self.assertEqual(os.waitstatus_to_exitcode(status), 0, receipt)
        if receipt.startswith("unsupported:"):
            self.skipTest(receipt.removeprefix("unsupported:"))
        self.assertEqual(receipt, "chroot exit=0; requester context changed")
        print(receipt, flush=True)

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_PRIVILEGED"),
                         "requires disposable privileged mount namespace")
    def test_transient_mount_invalidates_observer_epoch(self):
        target = self.root / "mountpoint"
        target.mkdir()
        lease, cursor = self.subscribe()
        libc = ctypes.CDLL(None, use_errno=True)
        path = os.fsencode(target)
        if libc.mount(b"tmpfs", path, b"tmpfs", 0, None):
            self.fail(f"mount failed: {ctypes.get_errno()}")
        try:
            if libc.umount2(path, 2):
                self.fail(f"umount failed: {ctypes.get_errno()}")
        finally:
            libc.umount2(path, 2)
        batch = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
        self.assertIn("mount epoch changed", batch)

    def mount_checked(self, operation, source, target, kind, flags):
        try:
            mount(source, target, kind, flags)
        except OSError as error:
            if error.errno in (errno.EPERM, errno.EACCES, errno.ENOSYS,
                               errno.EOPNOTSUPP, errno.EINVAL):
                self.skipTest(f"{operation} unavailable: {error}")
            raise
        print(f"{operation} syscall exit=0", flush=True)

    def check_mount_operation_barriers(self, operation, lease, prior, path):
        results = [unpack(self.operation("capsule-changes-v1", lease,
                                        *prior[1:4], 1)) for _ in range(2)]
        for batch in results:
            self.assertTrue(batch[5], batch)
        self.assertEqual(results[0][3:6], results[1][3:6])
        epoch = int(results[0][3])
        if epoch != int(prior[3]):
            self.assertGreater(epoch, int(prior[3]))
            self.assertGreater(int(results[0][4]), int(prior[4]))
            self.assertEqual(results[0][5], "mount epoch changed")
        else:
            self.assertEqual(results[0][5], "mount and process context coverage unverified")
        print(f"{operation} epoch {prior[3]} -> {epoch}, "
              f"old lease: {results[0][5]}", flush=True)
        self.assertEqual(self.operation("capsule-release-v1", lease), b"released")
        replacement, cursor = self.subscribe()
        self.check_ordinary_barriers(replacement, cursor, path)
        self.assertEqual(self.operation("capsule-release-v1", replacement), b"released")

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_PRIVILEGED"),
                         "requires disposable privileged mount namespace")
    def test_real_read_only_remount_and_ordinary_barriers(self):
        target = self.root / "volume"
        target.mkdir()
        self.mount_checked("remount setup tmpfs", "tmpfs", target, "tmpfs", 0)
        try:
            sentinel = target / "sentinel"
            sentinel.write_text("on mount")
            lease, cursor = self.subscribe()
            prior = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.mount_checked("read-only remount", None, target, None, 32 | 1)
            self.assertEqual(sentinel.read_text(), "on mount")
            with self.assertRaises(OSError) as attempt:
                (target / "write").write_text("must fail")
            self.assertEqual(attempt.exception.errno, errno.EROFS)
            self.check_mount_operation_barriers("read-only remount", lease,
                                                prior, "volume/sentinel")
        finally:
            self.assertEqual(mount_libc.umount2(os.fsencode(target), 2), 0)

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_PRIVILEGED"),
                         "requires disposable privileged mount namespace")
    def test_real_mount_move_and_ordinary_barriers(self):
        source, target = self.root / "source-mount", self.root / "target-mount"
        source.mkdir()
        target.mkdir()
        self.mount_checked("move setup tmpfs", "tmpfs", source, "tmpfs", 0)
        mounted = source
        try:
            (source / "sentinel").write_text("moved contents")
            before = source.stat()
            lease, cursor = self.subscribe()
            prior = unpack(self.operation("capsule-changes-v1", lease, *cursor, 1))
            self.mount_checked("mount move", source, target, None, 8192)
            mounted = target
            after = target.stat()
            self.assertEqual((before.st_dev, before.st_ino), (after.st_dev,
                                                             after.st_ino))
            self.assertFalse((source / "sentinel").exists())
            self.assertEqual((target / "sentinel").read_text(), "moved contents")
            self.check_mount_operation_barriers("mount move", lease, prior,
                                                "target-mount/sentinel")
        finally:
            self.assertEqual(mount_libc.umount2(os.fsencode(mounted), 2), 0)

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_PRIVILEGED"),
                         "requires disposable privileged mount namespace")
    def test_bind_alias_watch_masks_and_paths(self):
        source = self.root / "source"
        source.mkdir()
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            target = Path(outside) / "alias"
            target.mkdir()
            libc = ctypes.CDLL(None, use_errno=True)
            if libc.mount(os.fsencode(source), os.fsencode(target), None,
                          4096, None):
                self.fail(f"bind mount failed: {ctypes.get_errno()}")
            try:
                self.run_monitor("stop")
                self.env["OMKTR_MONITOR_TEST_MASK_WITNESS"] = str(target)
                self.run_monitor("start")
                initial = unpack(self.operation("capsule-subscribe-v1", 2,
                                                source, target))
                self.assertEqual(initial[0], "capsule-lease-v1")
                lease, cursor = initial[1], initial[3:6]
                source.chmod(0o700)
                (source / "file").write_text("data")
                batch = unpack(self.operation("capsule-changes-v1", lease,
                                              *cursor, 1))
                changes = [batch[i:i + 4] for i in range(7, len(batch), 4)]
                aliases = {(entry[0], entry[1]) for entry in changes}
                self.assertIn(("0", "file"), aliases)
                self.assertIn(("1", "file"), aliases)
                for index in ("0", "1"):
                    self.assertTrue(any(entry[0] == index and entry[1] == "file"
                                        and int(entry[2]) & 0x100
                                        for entry in changes))
                    self.assertTrue(any(entry[0] == index and entry[1] == ""
                                        and int(entry[2]) & 0x4
                                        for entry in changes))
                self.assertTrue(batch[5])
                self.assertEqual(self.operation("capsule-release-v1", lease),
                                 b"released")
            finally:
                libc.umount2(os.fsencode(target), 2)

    @unittest.skipUnless(os.environ.get("OMKTR_MONITOR_PRIVILEGED"),
                         "requires disposable privileged mount namespace")
    def test_propagation_change_never_certifies(self):
        with tempfile.TemporaryDirectory(dir="/dev/shm") as outside:
            source, target = Path(outside) / "src", Path(outside) / "dst"
            source.mkdir()
            target.mkdir()
            libc = ctypes.CDLL(None, use_errno=True)
            if libc.mount(os.fsencode(source), os.fsencode(target), None,
                          4096, None):
                self.fail(f"bind mount failed: {ctypes.get_errno()}")
            try:
                initial = unpack(self.operation("capsule-subscribe-v1", 1, target))
                lease, cursor = initial[1], initial[3:6]
                for flags, expected_shared in ((1 << 20, True), (1 << 18, False)):
                    if libc.mount(None, os.fsencode(target), None, flags, None):
                        self.fail(f"propagation change failed: {ctypes.get_errno()}")
                    matches = [line for line in Path("/proc/self/mountinfo")
                               .read_text().splitlines()
                               if line.split()[4] == str(target)]
                    self.assertEqual(" shared:" in matches[-1], expected_shared)
                    batch = unpack(self.operation("capsule-changes-v1", lease,
                                                  *cursor, 1))
                    self.assertTrue(batch[5])
                self.assertEqual(self.operation("capsule-release-v1", lease),
                                 b"released")
            finally:
                libc.umount2(os.fsencode(target), 2)


if __name__ == "__main__":
    unittest.main()

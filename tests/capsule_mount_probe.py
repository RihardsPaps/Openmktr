# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Probe mount notifications in a disposable, unshared mount namespace.

Run only in a disposable local container with a private mount namespace.
Exit 77 means namespace or mount privileges were unavailable. Notifications
observed here do not establish coverage for other kernels or operations.
"""
import ctypes
import errno
import os
import platform
from pathlib import Path
import select
import tempfile

libc = ctypes.CDLL(None, use_errno=True)
libc.unshare.argtypes = [ctypes.c_int]
libc.mount.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                       ctypes.c_ulong, ctypes.c_void_p]
libc.umount2.argtypes = [ctypes.c_char_p, ctypes.c_int]


def mount(source, target, kind, flags):
    def b(value):
        return None if value is None else os.fsencode(value)
    if libc.mount(b(source), b(target), b(kind), flags, None):
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error))


def main():
    print("kernel", platform.uname())
    print("uid", os.geteuid())
    for line in Path("/proc/self/status").read_text().splitlines():
        if line.startswith(("CapEff:", "Seccomp:")):
            print(line)
    if libc.unshare(0x00020000):  # CLONE_NEWNS
        error = ctypes.get_errno()
        print(f"unshare mount namespace: {errno.errorcode.get(error, error)}")
        return 77
    print("mount namespace", os.readlink("/proc/self/ns/mnt"))
    # Ensure changes cannot propagate outside this disposable namespace.
    try:
        mount(None, "/", None, 16384 | (1 << 18))  # MS_REC | MS_PRIVATE
    except OSError as error:
        print(f"make namespace private: {error}")
        return 77
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source, dest, moved = root / "source", root / "dest", root / "moved"
        source.mkdir()
        dest.mkdir()
        moved.mkdir()
        fd = os.open("/proc/self/mounts", os.O_RDONLY | os.O_CLOEXEC)
        observer = select.poll()
        observer.register(fd, select.POLLPRI)
        print("baseline", observer.poll(0))
        mounted = []
        try:
            operations = [
                ("mount tmpfs", lambda: mount("tmpfs", source, "tmpfs", 0)),
                ("bind mount", lambda: mount(source, dest, None, 4096)),
                ("bind remount", lambda: mount(None, dest, None, 4096 | 32)),
                ("shared propagation", lambda: mount(None, dest, None, 1 << 20)),
                ("private propagation", lambda: mount(None, dest, None, 1 << 18)),
            ]
            for name, operation in operations:
                operation()
                if name == "mount tmpfs":
                    mounted.append(source)
                if name == "bind mount":
                    mounted.append(dest)
                events = observer.poll(1000)
                print(name, events)
                print("immediate repoll", observer.poll(0))
                if name.endswith("propagation"):
                    matches = [line for line in Path("/proc/self/mountinfo")
                               .read_text().splitlines()
                               if line.split()[4] == str(dest)]
                    shared = bool(matches and " shared:" in matches[-1])
                    print("mountinfo shared", shared)
                    print("mountinfo", matches[-1] if matches else "missing")
                    if shared != (name == "shared propagation"):
                        raise RuntimeError("propagation state did not change")
            if libc.umount2(os.fsencode(dest), 2):
                raise OSError(ctypes.get_errno(), "umount2 dest")
            mounted.remove(dest)
            observer.poll(1000)  # Acknowledge the unmount before the transient.
            mount(source, dest, None, 4096)
            if libc.umount2(os.fsencode(dest), 2):
                raise OSError(ctypes.get_errno(), "transient umount2 dest")
            print("transient bind and unmount", observer.poll(1000))
            print("immediate repoll", observer.poll(0))
            mount(source, dest, None, 4096)
            mounted.append(dest)
            observer.poll(1000)
            mount(dest, moved, None, 8192)  # MS_MOVE
            mounted.remove(dest)
            mounted.append(moved)
            print("move mount", observer.poll(1000))
            print("immediate repoll", observer.poll(0))
            if libc.umount2(os.fsencode(moved), 2):
                raise OSError(ctypes.get_errno(), "umount2 moved")
            mounted.remove(moved)
            observer.poll(1000)
            for part in ("lower", "upper", "work"):
                (source / part).mkdir()
            options = os.fsencode(
                f"lowerdir={source / 'lower'},upperdir={source / 'upper'},"
                f"workdir={source / 'work'}")
            if libc.mount(b"overlay", os.fsencode(dest), b"overlay", 0,
                          ctypes.c_char_p(options)):
                error = ctypes.get_errno()
                print("overlay unavailable", errno.errorcode.get(error, error))
            else:
                mounted.append(dest)
                print("overlay mounted", any(
                    line.split()[4] == str(dest) and " - overlay " in line
                    for line in Path("/proc/self/mountinfo").read_text().splitlines()))
                if libc.umount2(os.fsencode(dest), 2):
                    raise OSError(ctypes.get_errno(), "umount2 overlay")
                mounted.remove(dest)
                print("transient overlay and unmount", observer.poll(1000))
                print("immediate repoll", observer.poll(0))
            for path in reversed(mounted):
                if libc.umount2(os.fsencode(path), 2):  # MNT_DETACH
                    raise OSError(ctypes.get_errno(), "umount2")
                print("unmount", path.name, observer.poll(1000))
            mounted.clear()
        except OSError as error:
            print("mount operation unavailable:", error)
            return 77
        finally:
            for path in reversed(mounted):
                libc.umount2(os.fsencode(path), 2)
            os.close(fd)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
